/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TC_H
#define UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TC_H

#include "ubsocket_alloc_static_fixed_size_gc.h"
#include "ubsocket_alloc_static_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace allocator {

class StaticFixedThreadCache {
public:
    StaticFixedThreadCache() noexcept = default;
    explicit StaticFixedThreadCache(const StaticFixedGlobalCachePtr gc) noexcept : gc_(gc) {}

    ~StaticFixedThreadCache()
    {
        FreeAllToGC();
        gc_ = nullptr;
    }

    /**
     * @brief Rebind this thread cache to the given global cache
     *
     * @param pool    [in] the cache to be bound to
     */
    void Rebind(const StaticFixedGlobalCachePtr &gc) noexcept;

    /**
     * @brief Allocate one buffer from thread cache, if there are no enough buffer, allocate from global cache
     *
     * @param address      [out] allocated buffer address
     * @return true if allocated
     */
    bool Allocate(uintptr_t &address) noexcept;

    /**
     * @brief Free one buffer to thread cache, if there are enough buffer in thread cache then free to global cache
     *
     * @param address      [in] the address of buffer to be freed
     */
    void Free(uintptr_t address) noexcept;

private:
    StaticFixedMiniBlock *AllocateBatchFromGC(uint16_t requestCount, uint16_t &allocatedCount) const noexcept;
    void FreeAllToGC() noexcept;
    void FreeToGC() noexcept;
    void DropAll() noexcept;
    void UnInit() noexcept;

private:
    uint16_t free_count_ = 0;                 /* how many mini blocks in aligned list */
    uint16_t reserved1[3]{};                  /* reserved */
    StaticFixedMiniBlock *head_ = nullptr;    /* head of mini blocks */
    StaticFixedMiniBlock *tail_ = nullptr;    /* tail of mini blocks */
    Ref<StaticFixedGlobalCache> gc_{nullptr}; /* point to global cache */
    uint64_t reserved2[4]{};                  /* reserved */
};

/* The thread cache keeps the mini blocks returned by the global cache in a singly linked list
 * (linked by StaticFixedMiniBlock::next and null terminated). It refills one batch from the global
 * cache when the list runs empty, and returns one batch once the cached blocks reach the threshold.
 */
constexpr uint16_t STATIC_ALLOC_TC_FREE_THRESHOLD = STATIC_ALLOC_GC_BATCH_SIZE * 2;

ALWAYS_INLINE void StaticFixedThreadCache::Rebind(const StaticFixedGlobalCachePtr &gc) noexcept
{
    /* step1: check if the same */
    if (LIKELY(gc_.Get() == gc.Get())) {
        return;
    }

    /* step2: if not the same, means gc_ is un-inited and all memory should be release already, just drop */
    DropAll();

    /* step3: replace the old gc */
    gc_ = gc;
}

ALWAYS_INLINE StaticFixedMiniBlock *StaticFixedThreadCache::AllocateBatchFromGC(uint16_t requestCount,
                                                                                uint16_t &allocatedCount) const noexcept
{
    StaticFixedMiniBlock *blocks = nullptr;
    allocatedCount = 0;

    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_ERR("Thread cache is not bound to a global cache");
        return nullptr;
    }

    (void)requestCount; /* the global cache always hands out one batch */
    /* partialSatisfy=true: the only implemented path, takes one batch (or the whole unaligned chain) */
    allocatedCount = static_cast<uint16_t>(gc_->AlignedBatchAllocate(true, blocks));
    return blocks;
}

ALWAYS_INLINE void StaticFixedThreadCache::FreeAllToGC() noexcept
{
    /* this function will be executed when thread is exiting */
    /* step1: check if there is any block */
    if (head_ == nullptr) {
        return;
    }

    /* step2: check gc is nullptr */
    if (UNLIKELY(gc_ == nullptr)) {
        DropAll();
        return;
    }

    /* step3: if the gc is already un-init by other thread, just drop all */
    if (!gc_->Inited()) {
        DropAll();
        return;
    }

    /* step4: free to gc */
    head_->next_n = tail_;
    gc_->AlignedBatchFree(head_, free_count_);

    /* step5: drop all */
    DropAll();
}

ALWAYS_INLINE void StaticFixedThreadCache::DropAll() noexcept
{
    /* the mini blocks belong to the global cache, just drop the cached references */
    head_ = nullptr;
    tail_ = nullptr;
    free_count_ = 0;
}

ALWAYS_INLINE bool StaticFixedThreadCache::Allocate(uintptr_t &address) noexcept
{
    /* step1: pop one from the cached list */
    if (LIKELY(head_ != nullptr)) {
        address = reinterpret_cast<uintptr_t>(head_);
        head_ = head_->next;
        --free_count_;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        return true;
    }

    /* step2: allocate one batch from the global cache */
    uint16_t allocated_count = 0;
    StaticFixedMiniBlock *blocks = AllocateBatchFromGC(STATIC_ALLOC_GC_BATCH_SIZE, allocated_count);
    if (UNLIKELY(blocks == nullptr || allocated_count == 0)) {
        UBS_VLOG_ERR("Failed to allocate mini blocks from global cache, request=%u allocated=%u",
                     STATIC_ALLOC_GC_BATCH_SIZE, allocated_count);
        return false;
    }

    /* step3: set tail to the last one, the delivered chain may be several linked chains
     * (unaligned fallback), so walk to the real tail instead of trusting next_n */
    tail_ = blocks;
    while (tail_->next != nullptr) {
        tail_ = tail_->next;
    }

    /* step4: return the first one, the chain from the global cache is null terminated, keep the rest */
    address = reinterpret_cast<uintptr_t>(blocks);
    head_ = blocks->next;
    free_count_ = static_cast<uint16_t>(allocated_count - 1);

    return true;
}

ALWAYS_INLINE void StaticFixedThreadCache::Free(uintptr_t address) noexcept
{
    if (UNLIKELY(address == 0)) {
        return;
    }

    /* step1: insert one before the head of the cached list */
    auto *block = reinterpret_cast<StaticFixedMiniBlock *>(address);
    block->next = head_;
    if (head_ == nullptr) {
        tail_ = block;
    }
    head_ = block;
    ++free_count_;

    /* step2: return a batch to the global cache when the cache grows too large */
    FreeToGC();
}

ALWAYS_INLINE void StaticFixedThreadCache::FreeToGC() noexcept
{
    /* step1: return one batch only when the cache reaches the threshold */
    if (free_count_ < STATIC_ALLOC_TC_FREE_THRESHOLD || gc_ == nullptr) {
        UBS_VLOG_DEBUG("Un-reachable path, free_count_(%d) is not equal batch size or gc is null", free_count_);
        return;
    }

    /* step2: walk one batch off the head of the cached list, only STATIC_ALLOC_GC_BATCH_SIZE
     * blocks are returned to the global cache and the rest stay cached */
    StaticFixedMiniBlock *batch_tail = head_;
    for (uint16_t i = 1; i < STATIC_ALLOC_GC_BATCH_SIZE; ++i) {
        batch_tail = batch_tail->next;
    }

    /* step3: split the batch from the rest of the list, next_n marks the batch tail */
    StaticFixedMiniBlock *batch_head = head_;
    StaticFixedMiniBlock *rest = batch_tail->next;
    batch_tail->next = nullptr;
    batch_head->next_n = batch_tail;

    /* step4: update the remaining cache state, the blocks beyond one batch stay cached */
    head_ = rest;
    if (head_ == nullptr) {
        tail_ = nullptr;
    }
    free_count_ = static_cast<uint16_t>(free_count_ - STATIC_ALLOC_GC_BATCH_SIZE);

    /* step5: free one batch to the global cache */
    gc_->AlignedBatchFree(batch_head, STATIC_ALLOC_GC_BATCH_SIZE);
}

} // namespace allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TC_H

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_SIZE_TC_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_SIZE_TC_H

#include <cstdint>

#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Each thread owns a loose list and a list of full batches. A batch head's next_n_m points to its tail. */
class FixedThreadCache2 {
public:
    explicit FixedThreadCache2(FixedGlobalCache *pool = nullptr) noexcept : gc_(pool)
    {
        UpdateBatchSize();
        if (pool != nullptr) {
            GetDfxTcRegistry().DfxBind(this);
            pool->DfxNoteTcBind();
        }
    }

    ~FixedThreadCache2()
    {
        UnInit();
    }

    void Rebind(FixedGlobalCache *pool) noexcept;

    /* Refill from the global cache in whole batches. */
    bool Allocate(uintptr_t &address) noexcept;

    /* Return a full batch to the global cache once more than one batch is cached. */
    void Free(uintptr_t address) noexcept;

    bool BatchAllocate(uint16_t batchSize, uintptr_t *&address) noexcept;

    /* Return a linked batch for the zero-copy path. */
    bool BatchAllocate(uint16_t batchSize, FixedMiniBlock *&block) noexcept;

    void UnInit() noexcept;

    void DfxFillSnapshot(uint32_t &unaligned, uint32_t &alignedMinis, int64_t &borrowed,
                         FixedGlobalCache *&owner) const noexcept
    {
        owner = gc_.Get();
        unaligned = unaligned_free_count_;
        alignedMinis = n_m_aligned_free_count_;
        borrowed = dfx_borrowed_;
    }

private:
    void UpdateBatchSize() noexcept;
    FixedMiniBlock *AllocateFromGC(uint32_t requestSize, uint32_t &allocatedCount) noexcept;
    void FreeAllToGC() noexcept;
    void FreeToGC() noexcept;
    void DropAll() noexcept;

    void TryFreeToNMAligned() noexcept;

    /* batch allocate function for linked list */
    bool BatchAllocFromUnAligned(uint32_t &remaining_count, FixedMiniBlock *&head, FixedMiniBlock *&tail) noexcept;
    bool BatchAllocFromNMAligned(uint32_t &remaining_count, FixedMiniBlock *&head, FixedMiniBlock *&tail) noexcept;

    uint32_t AlignDown(uint32_t size) const noexcept;

private:
    /* Thread-owned chains and counts. */
    uint32_t batch_size_ = DEFAULT_BATCH_SIZE;         /* how many mini blocks per batch */
    uint32_t unaligned_free_count_ = 0;                /* how many mini blocks in unaligned list */
    uint32_t n_m_aligned_free_count_ = 0;              /* how many mini blocks in n*m aligned list */
    FixedMiniBlock *unaligned_head_ = nullptr;         /* head of unaligned list */
    FixedMiniBlock *unaligned_tail_ = nullptr;         /* tail of unaligned list */
    FixedMiniBlock *n_m_aligned_head_ = nullptr;       /* head of n*m aligned list */
    FixedMiniBlock *n_m_aligned_tail_ = nullptr;       /* tail of n*m aligned list */
    Ref<FixedGlobalCache> gc_{nullptr};                /* point to global cache */
    int64_t dfx_borrowed_ = 0;                         /* signed net borrowed from GC at batch-transfer points */
};

ALWAYS_INLINE uint32_t FixedThreadCache2::AlignDown(uint32_t size) const noexcept
{
    return static_cast<uint32_t>(size & static_cast<uint32_t>(~(batch_size_ - 1)));
}

ALWAYS_INLINE bool FixedThreadCache2::Allocate(uintptr_t &address) noexcept
{
    if (unaligned_head_ != nullptr) {
        address = reinterpret_cast<uintptr_t>(unaligned_head_);
        unaligned_head_ = unaligned_head_->next;
        unaligned_free_count_ = unaligned_free_count_ - 1;
        unaligned_tail_ = (unaligned_free_count_ == 0) ? nullptr : unaligned_tail_;
        return true;
    }

    if (n_m_aligned_head_ != nullptr) {
        address = reinterpret_cast<uintptr_t>(n_m_aligned_head_);
        unaligned_head_ = n_m_aligned_head_->next;
        unaligned_tail_ = n_m_aligned_head_->next_n_m;
        unaligned_free_count_ = static_cast<uint32_t>(unaligned_free_count_ + (batch_size_ - 1));

        n_m_aligned_head_ = unaligned_tail_->next;
        n_m_aligned_free_count_ = n_m_aligned_free_count_ - batch_size_;
        n_m_aligned_tail_ = (n_m_aligned_free_count_ == 0) ? nullptr : n_m_aligned_tail_;

        unaligned_tail_->next = nullptr;
        return true;
    }

    /* Refill from the global cache and return any short result. */
    uint32_t allocated_count = 0;
    FixedMiniBlock *mini_block_from_gc = AllocateFromGC(batch_size_, allocated_count);
    if (UNLIKELY(mini_block_from_gc == nullptr || allocated_count < batch_size_)) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to allocate one batch with batch size(%u) from global cache, "
                     "ret allocated_count is %u",
                     batch_size_, allocated_count);
        if (mini_block_from_gc != nullptr) {
            gc_->BatchFree(mini_block_from_gc, allocated_count);
        }
        return false;
    }

    address = reinterpret_cast<uintptr_t>(mini_block_from_gc);
    unaligned_head_ = mini_block_from_gc->next;
    unaligned_tail_ = mini_block_from_gc->next_n_m;
    unaligned_free_count_ = static_cast<uint32_t>(unaligned_free_count_ + (batch_size_ - 1));

    unaligned_tail_->next = nullptr;
    return true;
}

ALWAYS_INLINE void FixedThreadCache2::Free(uintptr_t address) noexcept
{
    if (UNLIKELY(address == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] TC Free rejected: address is 0");
        return;
    }

    auto *mini = reinterpret_cast<FixedMiniBlock *>(address);
    mini->next = unaligned_head_;
    mini->next_n_m = nullptr;
    unaligned_head_ = mini;
    unaligned_tail_ = (unaligned_free_count_ == 0) ? mini : unaligned_tail_;
    ++unaligned_free_count_;

    TryFreeToNMAligned();
}

ALWAYS_INLINE void FixedThreadCache2::TryFreeToNMAligned() noexcept
{
    if (unaligned_free_count_ == batch_size_) {
        unaligned_head_->next_n_m = unaligned_tail_;
        unaligned_tail_->next = n_m_aligned_head_;

        n_m_aligned_head_ = unaligned_head_;
        n_m_aligned_tail_ = (n_m_aligned_free_count_ == 0) ? unaligned_tail_ : n_m_aligned_tail_;
        n_m_aligned_free_count_ = n_m_aligned_free_count_ + batch_size_;

        unaligned_head_ = nullptr;
        unaligned_tail_ = nullptr;
        unaligned_free_count_ = 0;
    }

    FreeToGC();
}

ALWAYS_INLINE void FixedThreadCache2::FreeToGC() noexcept
{
    /* Keep at most one full batch locally; anything beyond it goes back to the global cache. */
    if (n_m_aligned_free_count_ <= batch_size_ || n_m_aligned_head_ == nullptr) {
        return;
    }

    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_ERR("[IOBUF_POOL] Thread cache is not bound to a global cache");
        return;
    }

    FixedMiniBlock *group = n_m_aligned_head_;
    n_m_aligned_head_ = group->next_n_m->next;
    n_m_aligned_free_count_ = n_m_aligned_free_count_ - batch_size_;
    n_m_aligned_tail_ = (n_m_aligned_free_count_ == 0) ? nullptr : n_m_aligned_tail_;
    group->next_n_m->next = nullptr;
    dfx_borrowed_ -= batch_size_;
    gc_->BatchFree(group, batch_size_);
}

ALWAYS_INLINE bool FixedThreadCache2::BatchAllocate(uint16_t batchSize, uintptr_t *&address) noexcept
{
    if (UNLIKELY(batchSize == 0 || address == nullptr)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] TC BatchAllocate rejected: batchSize=%u address=%p", batchSize,
                       static_cast<void *>(address));
        return false;
    }

    FixedMiniBlock *head_block = nullptr;
    if (UNLIKELY(!BatchAllocate(batchSize, head_block))) {
        return false;
    }

    for (uint32_t i = 0; i < batchSize; ++i) {
        address[i] = reinterpret_cast<uintptr_t>(head_block);
        head_block = head_block->next;
    }
    return true;
}

ALWAYS_INLINE bool FixedThreadCache2::BatchAllocate(uint16_t batchSize, FixedMiniBlock *&block) noexcept
{
    if (UNLIKELY(batchSize == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] TC BatchAllocate rejected: batchSize is 0");
        return false;
    }

    block = nullptr;
    FixedMiniBlock *tail = nullptr;

    /* Fill the tail of the request from the loose list first. */
    const uint32_t aligned_count = AlignDown(batchSize);
    uint32_t un_aligned_count = batchSize - aligned_count;
    if (BatchAllocFromUnAligned(un_aligned_count, block, tail) && aligned_count == 0) {
        return true;
    }

    uint32_t remaining_count = aligned_count + un_aligned_count;
    if (remaining_count > n_m_aligned_free_count_) {
        uint32_t allocated_count = 0;
        const uint32_t need = remaining_count - n_m_aligned_free_count_;
        FixedMiniBlock *tmp_block_from_gc = AllocateFromGC(need, allocated_count);
        if (UNLIKELY(tmp_block_from_gc == nullptr || allocated_count < need)) {
            UBS_VLOG_ERR("[IOBUF_POOL] Failed to allocate batches with batch size(%u) from global cache, "
                         "ret allocated_count is %u",
                         batch_size_, allocated_count);
            if (tmp_block_from_gc != nullptr) {
                gc_->BatchFree(tmp_block_from_gc, allocated_count);
            }
            /* Restore the loose nodes already detached before the refill failed. */
            if (block != nullptr) {
                tail->next = unaligned_head_;
                unaligned_head_ = block;
                if (unaligned_tail_ == nullptr) {
                    unaligned_tail_ = tail;
                }
                unaligned_free_count_ += batchSize - remaining_count;
            }
            block = nullptr;
            return false;
        }
        tmp_block_from_gc->tail->next = n_m_aligned_head_;
        n_m_aligned_head_ = tmp_block_from_gc;
        if (n_m_aligned_free_count_ == 0) {
            n_m_aligned_tail_ = tmp_block_from_gc->tail;
        }
        n_m_aligned_free_count_ += allocated_count;
    }

    return BatchAllocFromNMAligned(remaining_count, block, tail);
}

ALWAYS_INLINE bool FixedThreadCache2::BatchAllocFromUnAligned(uint32_t &remaining_count, FixedMiniBlock *&head,
                                                              FixedMiniBlock *&tail) noexcept
{
    if (remaining_count == 0) {
        return true;
    }
    if (unaligned_free_count_ == 0) {
        return false;
    }

    const uint32_t take = std::min(unaligned_free_count_, remaining_count);
    FixedMiniBlock *iter = unaligned_head_;
    for (uint32_t i = 1; i < take; ++i) {
        iter = iter->next;
    }

    if (head == nullptr) {
        head = unaligned_head_;
    } else {
        tail->next = unaligned_head_;
    }
    tail = iter;

    unaligned_head_ = iter->next;
    unaligned_free_count_ = unaligned_free_count_ - take;
    unaligned_tail_ = (unaligned_free_count_ == 0) ? nullptr : unaligned_tail_;
    tail->next = nullptr;

    remaining_count = remaining_count - take;
    return remaining_count == 0;
}

ALWAYS_INLINE bool FixedThreadCache2::BatchAllocFromNMAligned(uint32_t &remaining_count, FixedMiniBlock *&head,
                                                              FixedMiniBlock *&tail) noexcept
{
    if (n_m_aligned_free_count_ == 0) {
        return false;
    }

    /* Use next_n_m to walk full batches. */
    const uint32_t align_down_count = AlignDown(remaining_count);

    if (align_down_count >= n_m_aligned_free_count_) {
        if (head == nullptr) {
            head = n_m_aligned_head_;
        } else {
            tail->next = n_m_aligned_head_;
        }
        tail = n_m_aligned_tail_;

        n_m_aligned_head_ = nullptr;
        n_m_aligned_tail_ = nullptr;
        remaining_count = remaining_count - n_m_aligned_free_count_;
        n_m_aligned_free_count_ = 0;
    } else if (align_down_count > 0) {
        const uint32_t take = align_down_count;
        const uint32_t groups = take / batch_size_;
        FixedMiniBlock *iter = n_m_aligned_head_;
        for (uint32_t g = 1; g < groups; ++g) {
            iter = iter->next_n_m->next;
        }

        if (head == nullptr) {
            head = n_m_aligned_head_;
        } else {
            tail->next = n_m_aligned_head_;
        }
        tail = iter->next_n_m;

        n_m_aligned_head_ = iter->next_n_m->next;
        n_m_aligned_free_count_ = n_m_aligned_free_count_ - take;
        n_m_aligned_tail_ = (n_m_aligned_free_count_ == 0) ? nullptr : n_m_aligned_tail_;

        remaining_count = remaining_count - take;
    }

    if (remaining_count == 0) {
        tail->next = nullptr;
        return true;
    }
    if (n_m_aligned_head_ == nullptr) {
        return false;
    }

    /* Split the last batch and keep its unused nodes in the now-empty loose list. */
    unaligned_tail_ = n_m_aligned_head_->next_n_m;
    FixedMiniBlock *iter = n_m_aligned_head_;
    for (uint32_t i = 1; i < remaining_count; ++i) {
        iter = iter->next;
    }

    if (head == nullptr) {
        head = n_m_aligned_head_;
    } else {
        tail->next = n_m_aligned_head_;
    }
    tail = iter;

    unaligned_head_ = iter->next;
    unaligned_free_count_ = batch_size_ - remaining_count;

    n_m_aligned_head_ = unaligned_tail_->next;
    n_m_aligned_free_count_ = n_m_aligned_free_count_ - batch_size_;
    n_m_aligned_tail_ = (n_m_aligned_free_count_ == 0) ? nullptr : n_m_aligned_tail_;
    tail->next = nullptr;
    remaining_count = 0;
    return true;
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_SIZE_TC_H

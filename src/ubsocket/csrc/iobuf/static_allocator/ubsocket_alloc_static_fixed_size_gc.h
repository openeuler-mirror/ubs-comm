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
#ifndef UBS_COMM_UBSOCKET_ALLOC_STATIC_SIZE_GC_H
#define UBS_COMM_UBSOCKET_ALLOC_STATIC_SIZE_GC_H

#include <atomic>

#include "ubsocket_alloc_static_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace allocator {

class StaticFixedGlobalCache : public Referable {
public:
    StaticFixedGlobalCache() noexcept = default;
    ~StaticFixedGlobalCache() noexcept override = default;

    Result Init(const StaticFixedAllocOptions &options) noexcept;

    bool Inited() noexcept
    {
        return inited_;
    }

    /* Aggregate free count across both GC lists. Blocks cached in thread caches are NOT
     * included. Mutations run under the list spinlocks; the atomic only serves lock-free
     * readers, so relaxed ordering is sufficient. In aligned mode allocation only serves
     * whole batches, so a free count below one batch can satisfy no request: report 0. */
    uint32_t FreeBlockCount() const noexcept
    {
        const uint32_t free_blocks = free_blocks_.load(std::memory_order_relaxed);
        if (aligned_allocation_ && free_blocks < STATIC_ALLOC_GC_BATCH_SIZE) {
            return 0;
        }
        return free_blocks;
    }

    /**
     * @brief Release the reserved pool space and reset the global cache
     *
     * All mini blocks belong to the reserved pool, so they are released together with it. It is
     * safe to call it when the cache is not initialized.
     */
    void UnInit() noexcept;

    /**
     * @brief Allocate one batch of mini blocks
     *
     * @param partialSatisfy [in] a partial batch is allowed when there are not enough free blocks
     * @param blocks         [out] allocated mini block chain, null terminated
     *
     * @return Allocated mini block count
     */
    uint32_t AlignedBatchAllocate(bool partialSatisfy, StaticFixedMiniBlock *&blocks);

    /**
     * @brief Free mini blocks to global cache in batch
     *
     * @param block        [in] head of linked mini blocks
     * @param freeSize     [in] count of mini blocks
     */
    void AlignedBatchFree(StaticFixedMiniBlock *block, uint16_t freeSize) noexcept;

    uint32_t UnalignedAllocateMany(uintptr_t *&out, uint32_t demand) noexcept;

    void UnalignedFreeMany(uintptr_t *blocks, uint32_t demand) noexcept;

private:
    Result VerifyOptions(const StaticFixedAllocOptions &options);
    void UnInitInner() noexcept;
    Result MakeMiniBlocks(uint32_t &mini_blocks_created, StaticFixedMiniBlock *&blocks) noexcept;

    uint32_t AlignUpToSingleBatchSize(uint32_t size) noexcept;
    void TidyUnaligned() noexcept;

    uint32_t AlignedAllocOneBatchInnerPartial(StaticFixedMiniBlock *&blocks) noexcept;

private:
    /* hot area of gc, make sure is 64bytes fit to one cache line of cpu */
    StaticFixedMiniBlock *aligned_mini_blocks__ = nullptr;   /* head of mini blocks  */
    StaticFixedMiniBlock *unaligned_mini_blocks__ = nullptr; /* head of mini blocks for unaligned  */
    uint32_t aligned_free_mini_blocks_ = 0;                  /* how many mini blocks freed */
    uint32_t unaligned_free_mini_blocks_ = 0;                /* how many mini blocks freed */
    pthread_spinlock_t aligned_spinlock_;                    /* allocate first lock spin lock */
    pthread_spinlock_t unaligned_spinlock_;                  /* allocate first lock spin lock */
    bool inited_ = false;                                    /* init or not */
    bool aligned_allocation_ = false;                        /* aligned allocation */
    std::atomic<uint32_t> free_blocks_{0};                   /* total free blocks in both GC lists */
    uint64_t reserved[1];                                    /* reserved for 64 bytes */

    /* non-hot area */
    uintptr_t start_address_ = 0;     /* start address */
    uintptr_t end_address_ = 0;       /* end address of buffer */
    std::mutex mutex_;                /* mutex of init and uninit */
    uint32_t total_mini_blocks_ = 0;  /* total mini blocks created, protected by spinlock_ */
    StaticFixedAllocOptions options_; /* options */
};
using StaticFixedGlobalCachePtr = Ref<StaticFixedGlobalCache>;

/*
 * The free blocks of the global cache are kept in two lists:
 *   - aligned list   : groups of STATIC_ALLOC_GC_BATCH_SIZE contiguous mini blocks
 *   - unaligned list : single mini blocks which can not form a full batch
 * Every free mini block is chained by StaticFixedMiniBlock::next, a batch head carries the batch
 * size in free_count and the last block of the group in tail, and the group list is linked through
 * tail->next. Blocks handed out to callers are always a chain of individual blocks linked by next
 * and null terminated, so a group must be detached by setting its tail->next to nullptr.
 */

ALWAYS_INLINE Result StaticFixedGlobalCache::VerifyOptions(const StaticFixedAllocOptions &options)
{
    const uint64_t block_size = SIZE_1K * static_cast<uint64_t>(options.mini_block_size_kb);
    /* step1: verify block size and block count */
    if (options.mini_block_size_kb == 0 || options.mini_block_count == 0 ||
        options.mini_block_count % static_cast<uint32_t>(STATIC_ALLOC_GC_BATCH_SIZE) != 0) {
        UBS_VLOG_ERR("Invalid options, mini_block_size_kb=%u mini_block_count=%u", options.mini_block_size_kb,
                     options.mini_block_count);
        return UBS_INVALID_PARAM;
    }

    /* step2: verify two size */
    const uint64_t calc_total_size = block_size * options.mini_block_count;
    const uint64_t options_size = SIZE_1M * static_cast<uint64_t>(options.gc_mem_size_mb);
    if (options_size == 0 || calc_total_size != options_size) {
        UBS_VLOG_ERR("Invalid options, gc_mem_size_mb(%ul bytes) != mini_block_size_kb * mini_block_count(%ul)",
                     static_cast<unsigned long>(options_size), static_cast<unsigned long long>(calc_total_size));
        return UBS_INVALID_PARAM;
    }

    /* step3: verify gc_mem_start_address */
    if (options.gc_mem_start_address == 0) {
        UBS_VLOG_ERR("Invalid options, gc_mem_start_address is 0");
        return UBS_INVALID_PARAM;
    }

    return UBS_OK;
}

ALWAYS_INLINE Result StaticFixedGlobalCache::Init(const StaticFixedAllocOptions &options) noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Already initialized");
        return UBS_OK;
    }

    /* step1: verify options */
    auto result = VerifyOptions(options);
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to verify options of static fixed global cache, result=%d", result);
        return result;
    }
    options_ = options;

    /* step2: init spin lock */
    if (pthread_spin_init(&aligned_spinlock_, PTHREAD_PROCESS_PRIVATE) != 0) {
        UBS_VLOG_ERR("Failed to init aligned spinlock");
        return UBS_ERROR;
    }

    if (pthread_spin_init(&unaligned_spinlock_, PTHREAD_PROCESS_PRIVATE) != 0) {
        UBS_VLOG_ERR("Failed to init unaligned spinlock");
        pthread_spin_destroy(&aligned_spinlock_);
        return UBS_ERROR;
    }

    /* step2: make mini blocks */
    uint32_t mini_blocks_created = 0;
    StaticFixedMiniBlock *blocks = nullptr;
    result = MakeMiniBlocks(mini_blocks_created, blocks);
    if (result != UBS_OK) {
        return result;
    }

    /* step3: assign things under lock */
    pthread_spin_lock(&aligned_spinlock_);
    pthread_spin_lock(&unaligned_spinlock_);

    total_mini_blocks_ = mini_blocks_created;
    free_blocks_.store(mini_blocks_created, std::memory_order_relaxed);
    inited_ = true;
    aligned_allocation_ = options_.enable_aligned_alloc;
    if (aligned_allocation_) {
        /* aligned allocation */
        aligned_mini_blocks__ = blocks;
        aligned_free_mini_blocks_ = mini_blocks_created;
    } else {
        /* unaligned allocation: all blocks start on the unaligned free list */
        unaligned_mini_blocks__ = blocks;
        unaligned_free_mini_blocks_ = mini_blocks_created;
    }
    pthread_spin_unlock(&aligned_spinlock_);
    pthread_spin_unlock(&unaligned_spinlock_);

    UBS_VLOG_INFO("Initialized");
    return UBS_OK;
}

ALWAYS_INLINE void StaticFixedGlobalCache::UnInit() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("Not initialized");
        return;
    }

    UnInitInner();
    UBS_VLOG_DEBUG("Uninitialized");
}

ALWAYS_INLINE void StaticFixedGlobalCache::UnInitInner() noexcept
{
    pthread_spin_lock(&aligned_spinlock_);
    pthread_spin_lock(&unaligned_spinlock_);
    aligned_mini_blocks__ = nullptr;
    unaligned_mini_blocks__ = nullptr;
    aligned_free_mini_blocks_ = 0;
    unaligned_free_mini_blocks_ = 0;
    total_mini_blocks_ = 0;
    free_blocks_.store(0, std::memory_order_relaxed);

    inited_ = false;
    pthread_spin_unlock(&aligned_spinlock_);
    pthread_spin_unlock(&unaligned_spinlock_);
}

ALWAYS_INLINE Result StaticFixedGlobalCache::MakeMiniBlocks(uint32_t &mini_blocks_created,
                                                            StaticFixedMiniBlock *&blocks) noexcept
{
    /* step1: reset out param */
    mini_blocks_created = 0;
    blocks = nullptr;

    /* step2: double check address */
    if (UNLIKELY(options_.gc_mem_start_address == 0)) {
        UBS_VLOG_ERR("Invalid options, gc_mem_start_address is 0");
        return UBS_INVALID_PARAM;
    }

    /* step3: calculate stride and loop count */
    const uint64_t stride = SIZE_1K * static_cast<uint64_t>(options_.mini_block_size_kb);
    /* get loop count, which mini block count minus 1 */
    const uint32_t loop_count = options_.mini_block_count - 1;
    const uint32_t batch = static_cast<uint32_t>(STATIC_ALLOC_GC_BATCH_SIZE);

    /* step4: set last mini block */
    auto *tail = reinterpret_cast<StaticFixedMiniBlock *>(options_.gc_mem_start_address + stride * loop_count);
    tail->next = nullptr;

    /* step5: split to mini blocks and link them */
    uintptr_t address = options_.gc_mem_start_address;
    for (uint32_t i = 0; i < loop_count; i++) {
        auto *mini_block = reinterpret_cast<StaticFixedMiniBlock *>(address);

        /* the head of one batch carries the group size and the last mini block of the group */
        if (i % batch == 0) {
            mini_block->next_count = static_cast<uint16_t>(batch);
            mini_block->next_n = reinterpret_cast<StaticFixedMiniBlock *>(address + stride * (batch - 1));
        }

        /* move to next and link next, the next of a group tail is the head of the next group */
        address += stride;
        mini_block->next = reinterpret_cast<StaticFixedMiniBlock *>(address);
    }

    /* step: assign out params */
    mini_blocks_created = loop_count + 1;
    blocks = reinterpret_cast<StaticFixedMiniBlock *>(options_.gc_mem_start_address);

    return UBS_OK;
}

ALWAYS_INLINE uint32_t StaticFixedGlobalCache::AlignUpToSingleBatchSize(uint32_t size) noexcept
{
    constexpr uint32_t mask = ~(static_cast<uint32_t>(STATIC_ALLOC_GC_BATCH_SIZE) - 1);
    return (size + static_cast<uint32_t>(STATIC_ALLOC_GC_BATCH_SIZE) - 1) & mask;
}

ALWAYS_INLINE uint32_t StaticFixedGlobalCache::AlignedBatchAllocate(bool partialSatisfy, StaticFixedMiniBlock *&blocks)
{
    (void)partialSatisfy;
    /* The batch allocator serves both the whole-batch refill path and the partial path: it
     * takes one detached group when available and otherwise drains the unaligned list. */
    return AlignedAllocOneBatchInnerPartial(blocks);
}

ALWAYS_INLINE uint32_t StaticFixedGlobalCache::AlignedAllocOneBatchInnerPartial(StaticFixedMiniBlock *&blocks) noexcept
{
    /* step1: reset out param: blocks */
    blocks = nullptr;
    if (!aligned_allocation_) {
        UBS_VLOG_WARN("Call aligned allocation for un-aligned mode(%u)", aligned_allocation_);
        return UBS_ERROR;
    }

    /* step2: allocate from aligned list with its spinlock */
    pthread_spin_lock(&aligned_spinlock_);
    /* need to check inited */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_INFO("Allocate blocks failed, as global cache is not initialized");
        pthread_spin_unlock(&aligned_spinlock_);
        return 0;
    }
    StaticFixedMiniBlock *one_batch = aligned_mini_blocks__;
    if (one_batch != nullptr) {
        /* the group tail is recorded in next_n, use it to detach the batch quickly */
        const uint32_t one_block_blocks = one_batch->next_count;
        aligned_mini_blocks__ = one_batch->next_n->next;
        one_batch->next_n->next = nullptr;
        aligned_free_mini_blocks_ -= one_block_blocks;
        free_blocks_.fetch_sub(one_block_blocks, std::memory_order_relaxed);
        pthread_spin_unlock(&aligned_spinlock_);
        blocks = one_batch;
        return one_block_blocks;
    }
    pthread_spin_unlock(&aligned_spinlock_);

    /* step3: allocate from unaligned list with its spinlock,
     * only when some thread exited and make un-aligned list not empty
     * in this case, we just take all of them */
    pthread_spin_lock(&unaligned_spinlock_);

    if (UNLIKELY(!inited_)) {
        UBS_VLOG_INFO("Allocate blocks failed, as global cache is not initialized");
        pthread_spin_unlock(&unaligned_spinlock_);
        return 0;
    }

    StaticFixedMiniBlock *unaligned_blocks = unaligned_mini_blocks__;
    if (unaligned_blocks == nullptr) {
        pthread_spin_unlock(&unaligned_spinlock_);
        return 0;
    }

    const uint32_t unaligned_block_count = unaligned_free_mini_blocks_;
    unaligned_mini_blocks__ = nullptr;
    unaligned_free_mini_blocks_ = 0;
    free_blocks_.fetch_sub(unaligned_block_count, std::memory_order_relaxed);
    pthread_spin_unlock(&unaligned_spinlock_);

    blocks = unaligned_blocks;
    return unaligned_block_count;
}

ALWAYS_INLINE void StaticFixedGlobalCache::AlignedBatchFree(StaticFixedMiniBlock *block, uint16_t freeSize) noexcept
{
    /* step1: check state and param */
    if (UNLIKELY(block == nullptr || freeSize == 0)) {
        return;
    }

    if (!aligned_allocation_) {
        UBS_VLOG_WARN("Call aligned allocation for un-aligned mode(%u)", aligned_allocation_);
        return;
    }

    /* step2: return to align list with its spin lock if freeSize is equal to one batch, using next_n to do quick things */
    if (freeSize == STATIC_ALLOC_GC_BATCH_SIZE) {
        /* the caller marks the batch tail in next_n, no need to walk the chain */
        block->next_count = freeSize;
        pthread_spin_lock(&aligned_spinlock_);
        /* check init or not */
        if (UNLIKELY(!inited_)) {
            UBS_VLOG_INFO("Free blocks failed, as global cache is not initialized");
            pthread_spin_unlock(&aligned_spinlock_);
            return;
        }
        block->next_n->next = aligned_mini_blocks__;
        aligned_mini_blocks__ = block;
        aligned_free_mini_blocks_ += freeSize;
        free_blocks_.fetch_add(freeSize, std::memory_order_relaxed);
        pthread_spin_unlock(&aligned_spinlock_);
        return;
    }

    /* step3: return to unaligned list if not, using next_n to do quick things */
    block->next_count = freeSize;
    pthread_spin_lock(&unaligned_spinlock_);
    /* check init or not */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_INFO("Free blocks failed, as global cache is not initialized");
        pthread_spin_unlock(&unaligned_spinlock_);
        return;
    }
    block->next_n->next = unaligned_mini_blocks__;
    unaligned_mini_blocks__ = block;
    unaligned_free_mini_blocks_ += freeSize;
    free_blocks_.fetch_add(freeSize, std::memory_order_relaxed);

    /* step4: do tidy under lock */
    TidyUnaligned();

    pthread_spin_unlock(&unaligned_spinlock_);
}

ALWAYS_INLINE void StaticFixedGlobalCache::TidyUnaligned() noexcept
{
    const uint16_t batch = STATIC_ALLOC_GC_BATCH_SIZE;

    StaticFixedMiniBlock *tidied_blocks = nullptr;
    uint16_t tidied_block_count = 0;

    /* step1: check if tidy is required(i.e. unaligned free blocks >= batch size) */
    if (unaligned_free_mini_blocks_ < batch) {
        return;
    }

    /* step2: calculate how many batches will be created */
    const uint16_t batch_count = static_cast<uint16_t>(unaligned_free_mini_blocks_ / batch);

    /* step3: loop unaligned blocks from head to tail */
    StaticFixedMiniBlock *current = unaligned_mini_blocks__;
    StaticFixedMiniBlock *tidied_tail = nullptr;
    for (uint16_t i = 0; i < batch_count; ++i) {
        StaticFixedMiniBlock *batch_head = current;
        StaticFixedMiniBlock *batch_tail = batch_head;
        for (uint16_t j = 1; j < batch; ++j) {
            batch_tail = batch_tail->next;
        }
        current = batch_tail->next;

        /* mark this batch and link it into the tidied list */
        batch_head->next_count = batch;
        batch_head->next_n = batch_tail;
        if (tidied_tail == nullptr) {
            tidied_blocks = batch_head;
        } else {
            tidied_tail->next = batch_head;
        }
        tidied_tail = batch_tail;
        tidied_block_count = static_cast<uint16_t>(tidied_block_count + batch);
    }

    /* step4: set head, tail and free for unaligned, set tidied variables then unlock */
    const uint16_t remain_count = static_cast<uint16_t>(unaligned_free_mini_blocks_ - tidied_block_count);
    if (remain_count != 0) {
        StaticFixedMiniBlock *remain_tail = current;
        for (uint16_t i = 1; i < remain_count; ++i) {
            remain_tail = remain_tail->next;
        }
        current->next_count = remain_count;
        current->next_n = remain_tail;
        remain_tail->next = nullptr;
        unaligned_mini_blocks__ = current;
    } else {
        unaligned_mini_blocks__ = nullptr;
    }
    unaligned_free_mini_blocks_ = remain_count;

    /* step5: take aligned lock and linked tidied blocks into */
    pthread_spin_lock(&aligned_spinlock_);
    tidied_tail->next = aligned_mini_blocks__;
    aligned_mini_blocks__ = tidied_blocks;
    aligned_free_mini_blocks_ += tidied_block_count;
    pthread_spin_unlock(&aligned_spinlock_);
}

ALWAYS_INLINE uint32_t StaticFixedGlobalCache::UnalignedAllocateMany(uintptr_t *&out, uint32_t demand) noexcept
{
    /* step1: check params */
    if (UNLIKELY(out == nullptr || demand == 0)) {
        return 0;
    }

    /* step2: check allocation mode */
    if (aligned_allocation_) {
        UBS_VLOG_WARN("Call un-aligned allocation for aligned mode(%u)", aligned_allocation_);
        return 0;
    }

    /* step3: take from un-aligned list  */
    pthread_spin_lock(&unaligned_spinlock_);
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_INFO("Allocate blocks failed, as global cache is not initialized");
        pthread_spin_unlock(&unaligned_spinlock_);
        return 0;
    }

    uint32_t out_count = std::min(demand, unaligned_free_mini_blocks_);
    StaticFixedMiniBlock *node = unaligned_mini_blocks__;
    for (uint32_t i = 0; i < out_count; ++i) {
        StaticFixedMiniBlock *next = node->next;
        out[i] = reinterpret_cast<uintptr_t>(node);
        node = next;
    }

    /* the rest of the un-aligned list stays cached */
    unaligned_mini_blocks__ = node;
    unaligned_free_mini_blocks_ -= out_count;
    free_blocks_.fetch_sub(out_count, std::memory_order_relaxed);

    pthread_spin_unlock(&unaligned_spinlock_);
    return out_count;
}

ALWAYS_INLINE void StaticFixedGlobalCache::UnalignedFreeMany(uintptr_t *blocks, uint32_t count) noexcept
{
    /* step1: check params */
    if (UNLIKELY(blocks == nullptr || count == 0 || !inited_)) {
        return;
    }

    /* step2: check allocation mode */
    if (aligned_allocation_) {
        UBS_VLOG_WARN("Call un-aligned allocation for aligned mode(%u)", aligned_allocation_);
        return;
    }

    /* step3: make a miniblock list without lock */
    StaticFixedMiniBlock *head = reinterpret_cast<StaticFixedMiniBlock *>(blocks[0]);
    StaticFixedMiniBlock *tail = head;
    for (uint16_t i = 1; i < count; ++i) {
        StaticFixedMiniBlock *node = reinterpret_cast<StaticFixedMiniBlock *>(blocks[i]);
        tail->next = node;
        tail = node;
    }
    tail->next = nullptr;

    /* step3: attach unaligned list */
    pthread_spin_lock(&unaligned_spinlock_);
    tail->next = unaligned_mini_blocks__;
    unaligned_mini_blocks__ = head;
    unaligned_free_mini_blocks_ += count;
    free_blocks_.fetch_add(count, std::memory_order_relaxed);
    pthread_spin_unlock(&unaligned_spinlock_);
}

} // namespace allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_STATIC_SIZE_GC_H

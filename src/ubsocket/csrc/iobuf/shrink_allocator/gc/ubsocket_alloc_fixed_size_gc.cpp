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
#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"

#include <sys/mman.h>

namespace ock {
namespace ubs {
namespace shrink_allocator {

FixedAllocatorStats FixedGlobalCache::GetStats() noexcept
{
    FixedAllocatorStats stats;
    if (space_.IsReserved()) {
        stats.reserved_bytes = space_.End() - space_.Start();
        stats.reserved_valid = true;
    }

    if (pthread_spin_trylock(&spinlock_aligned_) != 0) {
        return stats;
    }
    stats.mini_total_blocks = mini_.totalMini;
    stats.mini_global_free_blocks = mini_.freeMinis;
    const auto directResident = direct_.resident;
    const auto directAllocated = direct_.allocatedBytes;
    pthread_spin_unlock(&spinlock_aligned_);

    stats.mini_valid = true;
    stats.direct_total_bytes = uint64_t{directResident} * options_.block_size_mb * SIZE_1M;
    if (directAllocated <= stats.direct_total_bytes) {
        stats.direct_free_bytes = stats.direct_total_bytes - directAllocated;
        stats.direct_valid = true;
    }
    return stats;
}

uint32_t FixedGlobalCache::AlignUpToSingleBatchSize(uint32_t size) noexcept
{
    const uint32_t batchSize = options_.batch_size;
    constexpr uint32_t ALIGN_MASK_BASE = 1;
    const uint32_t alignMask = ~(batchSize - ALIGN_MASK_BASE);
    return (size + batchSize - ALIGN_MASK_BASE) & alignMask;
}

void FixedGlobalCache::InitDerivedStateLocked() noexcept
{
    minis_per_block_ = static_cast<uint32_t>(options_.block_size_mb) * SIZE_1K / options_.mini_block_size_kb;
    /* Bucket zero stays empty because blocks without a full batch are not indexed. */
    MiniPoolEnv miniEnv;
    miniEnv.minisPerBlock = minis_per_block_;
    miniEnv.blockSizeMb = static_cast<uint32_t>(options_.block_size_mb);
    miniEnv.batchSize = options_.batch_size;
    miniEnv.space = &space_;
    miniEnv.shrink = &shrink_;
    miniEnv.blocks = &blocks_;
    mini_.Init(minis_per_block_ / options_.batch_size, miniEnv);
    direct_.Bind(shrink_);
    /* A zero resident floor preserves the number of blocks allocated at startup. */
    mini_.minResident = options_.shrink_min_resident_mini_blocks != 0 ? options_.shrink_min_resident_mini_blocks :
                                                                        options_.init_block_count;
    direct_.minResident = options_.shrink_min_resident_direct_blocks != 0 ? options_.shrink_min_resident_direct_blocks :
                                                                            options_.init_direct_block_count;
    if ((options_.shrink_min_resident_mini_blocks != 0 &&
         options_.shrink_min_resident_mini_blocks < options_.init_block_count) ||
        (options_.shrink_min_resident_direct_blocks != 0 &&
         options_.shrink_min_resident_direct_blocks < options_.init_direct_block_count)) {
        UBS_VLOG_INFO("[IOBUF_POOL] shrink resident floor is below startup pre-expansion: mini=%u (init=%u), direct=%u "
                      "(init=%u); explicit override honored",
                      options_.shrink_min_resident_mini_blocks, options_.init_block_count,
                      options_.shrink_min_resident_direct_blocks, options_.init_direct_block_count);
    }
    async_expand_enable_ = options_.async_expand;
    direct_async_expand_enable_ = options_.async_expand && options_.direct_async_expand;
    if (async_expand_enable_ && !direct_async_expand_enable_) {
        UBS_VLOG_INFO("[IOBUF_POOL] direct pool async expansion disabled: expands only on demand (sync)");
    }
}

Result FixedGlobalCache::InitDirectAllocatorLocked() noexcept
{
    return direct_.ranges.Init(space_.Start(), static_cast<uint32_t>(options_.block_size_mb) * SIZE_1M,
                               static_cast<uint32_t>(blocks_.size()));
}

Result FixedGlobalCache::PreExpandBlocksLocked() noexcept
{
    for (uint16_t i = 0; i < options_.init_direct_block_count; i++) {
        auto result = maintainer_.ExpandDirectFromHighWaterLocked(*this);
        if (result != UBS_OK) {
            return result;
        }
    }

    for (uint16_t i = 0; i < options_.init_block_count; i++) {
        auto result = maintainer_.ExpandMiniFromHighWater(*this);
        if (result != UBS_OK) {
            return result;
        }
    }
    return UBS_OK;
}

Result FixedGlobalCache::Init(FixedAllocatorOptions &options) noexcept
{
    UBS_VLOG_INFO("[IOBUF_POOL] enter");
    std::lock_guard<std::mutex> lock(mutex_);
    if (IsInit()) {
        UBS_VLOG_INFO("[IOBUF_POOL] Already initialized");
        return UBS_OK;
    }

    /* Normalize the caller's options before storing them. */
    auto result = ValidateOptions(options);
    if (result != UBS_OK) {
        return result;
    }
    options_ = options;

    result = ReserveSpace();
    if (result != UBS_OK) {
        UnInitInner();
        return result;
    }

    InitDerivedStateLocked();

    result = InitDirectAllocatorLocked();
    if (result != UBS_OK) {
        UnInitInner();
        return result;
    }

    result = PreExpandBlocksLocked();
    if (result != UBS_OK) {
        UnInitInner();
        return result;
    }

    maintainer_.Start(*this);

    init_.store(true, std::memory_order_release);
    UBS_VLOG_INFO("[IOBUF_POOL] Initialized");
    return UBS_OK;
}

void FixedGlobalCache::UnInit() noexcept
{
    /* Joining the maintainer while holding mutex_ can deadlock. */
    maintainer_.Stop(*this);

    std::lock_guard<std::mutex> lock(mutex_);
    pthread_spin_lock(&spinlock_unaligned_);
    pthread_spin_lock(&spinlock_aligned_);
    const bool wasInitialized = init_.exchange(false, std::memory_order_acq_rel);
    pthread_spin_unlock(&spinlock_aligned_);
    pthread_spin_unlock(&spinlock_unaligned_);
    if (!wasInitialized) {
        return;
    }
    UnInitInner();
}

void FixedGlobalCache::UnInitInner() noexcept
{
    maintainer_.ShrinkAll(*this);

    /* Unmap the reserved VA before resetting its bounds. */
    if (space_.IsReserved()) {
        if (munmap(reinterpret_cast<void *>(space_.Start()), SIZE_1G * options_.pool_space_size_gb) == 0) {
            UBS_VLOG_INFO("VA unmap tid=%ld gc=%p", syscall(SYS_gettid), static_cast<void *>(this));
        }
    }
    space_.Reset();
    mini_.Reset();
    shrink_.Reset();
    direct_.Reset();
    blocks_.Reset();
    maintainer_.Reset();
    dfx_.DfxReset();
}

uint32_t FixedGlobalCache::BatchAllocate(uint16_t requestSize, BatchFill fill, FixedMiniBlock *&blocks)
{
    if (UNLIKELY(requestSize == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] BatchAllocate rejected: requestSize is 0");
        return 0;
    }

    if (fill == BatchFill::AllowPartial) {
        return BatchAllocateInnerPartial(requestSize, blocks);
    }

    return BatchAllocateInner(requestSize, blocks);
}

uint32_t FixedGlobalCache::BatchAllocateInner(uint16_t requestSize, FixedMiniBlock *&blocks) noexcept
{
    const auto aligned_request_size = AlignUpToSingleBatchSize(requestSize);
    uint32_t allocated = 0;
    FixedMiniBlock *head = nullptr;
    uint32_t idle_rounds = 0;

    /* The maintainer serializes expansion. Async callers retry, while sync callers wait for publication. */
    while (allocated < aligned_request_size) {
        FixedMiniBlock *tmp_mini_blocks = nullptr;
        auto allocated_one_time = BatchAllocateInnerPartial(aligned_request_size - allocated, tmp_mini_blocks);
        allocated += allocated_one_time;
        if (allocated_one_time > 0) {
            idle_rounds = 0;
            if (head == nullptr) {
                head = tmp_mini_blocks;
            } else {
                head->tail->next = tmp_mini_blocks;
                head->tail = tmp_mini_blocks->tail;
            }
        }

        if (async_expand_enable_ && maintainer_.NeedAsyncExpand(*this)) {
            (void)RequestExpandMini(ExpandWait::Async);
        }

        if (allocated == aligned_request_size) {
            break;
        }

        if (async_expand_enable_) {
            if (allocated_one_time == 0 && ++idle_rounds >= ASYNC_EXPAND_MAX_RETRIES) {
                UBS_VLOG_ERR_EVERY_SECOND("[IOBUF_POOL] Failed to allocate %u mini blocks, expander cannot catch up",
                                          aligned_request_size);
                break;
            }
            if (allocated_one_time == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            continue;
        }

        if (RequestExpandMini(ExpandWait::Sync) != UBS_OK) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] BatchAllocateInner abort: sync expand mini failed after allocated=%u of %u",
                           allocated, aligned_request_size);
            break;
        }
    }

    blocks = head;
    return allocated;
}

uint32_t FixedGlobalCache::BatchAllocateInnerPartial(uint32_t requestSize, FixedMiniBlock *&blocks) noexcept
{
    /* Take unaligned before aligned. */
    pthread_spin_lock(&spinlock_unaligned_);
    pthread_spin_lock(&spinlock_aligned_);
    const uint32_t allocated = IsInit() ? mini_.AllocatePartialLocked(requestSize, blocks) : 0;
    pthread_spin_unlock(&spinlock_aligned_);
    pthread_spin_unlock(&spinlock_unaligned_);
    return allocated;
}

void FixedGlobalCache::BatchFree(FixedMiniBlock *block, uint32_t freeSize) noexcept
{
    if (UNLIKELY(freeSize == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Un-reachable path, count of mini blocks to be freed is 0");
        return;
    }
    if (UNLIKELY(block == nullptr)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Un-reachable path, pointer of mini blocks to be freed is nullptr");
        return;
    }
    pthread_spin_lock(&spinlock_unaligned_);
    pthread_spin_lock(&spinlock_aligned_);
    if (IsInit()) {
        mini_.FreeLocked(block, freeSize, NowMs());
    }
    pthread_spin_unlock(&spinlock_aligned_);
    pthread_spin_unlock(&spinlock_unaligned_);
}

bool FixedGlobalCache::ReleaseThreadCache(FixedMiniBlock *alignedBlocks, uint32_t alignedCount,
                                          FixedMiniBlock *unalignedBlocks, uint32_t unalignedCount) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!IsInit()) {
        return false;
    }
    if (alignedBlocks != nullptr) {
        BatchFree(alignedBlocks, alignedCount);
    }
    if (unalignedBlocks != nullptr) {
        BatchFree(unalignedBlocks, unalignedCount);
    }
    return true;
}

bool FixedGlobalCache::InRange(uintptr_t address, uint64_t size) noexcept
{
    return space_.InRange(address, size);
}

bool FixedGlobalCache::BatchInRange(uint16_t batchSize, uintptr_t *addresses, uint64_t *size) noexcept
{
    for (uint16_t i = 0; i < batchSize; i++) {
        if (!InRange(addresses[i], size[i])) {
            return false;
        }
    }
    return true;
}

/* The caller holds mutex_. Update BlockMeta and usedBlocks under spinlock_aligned_. */
bool FixedGlobalCache::DirectAllocateLocked(uint32_t size, uintptr_t &address) noexcept
{
    for (auto &meta : blocks_) {
        bool usable = false;
        pthread_spin_lock(&spinlock_aligned_);
        usable = DirectPool::IsUsable(meta);
        pthread_spin_unlock(&spinlock_aligned_);
        if (!usable) {
            continue;
        }
        if (!direct_.ranges.Allocate(size, meta.blockIndex, address)) {
            continue;
        }

        pthread_spin_lock(&spinlock_aligned_);
        if (!direct_.AccountAlloc(meta, size)) {
            pthread_spin_unlock(&spinlock_aligned_);
            UBS_VLOG_DEBUG(
                "[IOBUF_POOL] DirectAllocateLocked: block %u state changed after range cut, rollback 0x%lx size=%u",
                meta.blockIndex, address, size);
            if (!direct_.ranges.Free(address, size)) {
                UBS_VLOG_DEBUG("[IOBUF_POOL] DirectAllocateLocked: rollback Free failed for 0x%lx size=%u", address,
                               size);
            }
            continue;
        }
        pthread_spin_unlock(&spinlock_aligned_);
        direct_.allocated.emplace(address, size);
        return true;
    }
    return false;
}

bool FixedGlobalCache::DirectAllocate(uint32_t size, uintptr_t &address) noexcept
{
    if (UNLIKELY(!IsInit())) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to allocate memory as global cache not initialized");
        return false;
    }

    const uint64_t block_size = static_cast<uint64_t>(options_.block_size_mb) * SIZE_1M;
    if (UNLIKELY(size == 0 || static_cast<uint64_t>(size) > block_size)) {
        UBS_VLOG_ERR("[IOBUF_POOL] Reject direct allocate 0x%x bytes, block_size is 0x%lx", size,
                     static_cast<unsigned long>(block_size));
        return false;
    }

    uint32_t idle_rounds = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (DirectAllocateLocked(size, address)) {
                /* Release mutex_ before asking the maintainer to expand. */
                break;
            }
            bool exhausted = false;
            pthread_spin_lock(&spinlock_aligned_);
            exhausted = (space_.End() - space_.HighWaterRef() < block_size) && direct_.retiredVas.empty();
            pthread_spin_unlock(&spinlock_aligned_);
            if (exhausted) {
                UBS_VLOG_ERR("[IOBUF_POOL] Failed to direct allocate 0x%x bytes, pool exhausted", size);
                return false;
            }
        }

        const ExpandWait wait = direct_async_expand_enable_ ? ExpandWait::Async : ExpandWait::Sync;
        auto result = RequestExpandDirect(wait);
        if (result != UBS_OK) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] Failed to direct allocate 0x%x bytes, expand request result=%d", size, result);
            return false;
        }
        if (direct_async_expand_enable_ && ++idle_rounds >= ASYNC_EXPAND_MAX_RETRIES) {
            UBS_VLOG_ERR("[IOBUF_POOL] Failed to direct allocate 0x%x bytes, expander cannot catch up", size);
            return false;
        }
        if (direct_async_expand_enable_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /* Pre-expand after a successful allocation to keep the next request off the slow path. */
    if (direct_async_expand_enable_ && maintainer_.NeedDirectAsyncExpand(*this)) {
        (void)RequestExpandDirect(ExpandWait::Async);
    }
    return true;
}

void FixedGlobalCache::DirectFree(uintptr_t address) noexcept
{
    if (UNLIKELY(!IsInit())) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to free memory as global cache not initialized");
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t size = 0;
    if (UNLIKELY(!direct_.TakeLive(address, size))) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to free 0x%lx, not a live direct allocation", address);
        return;
    }
    auto &meta = blocks_[BlockIndexOf(address)];
    if (!direct_.ranges.Free(address, size)) {
        /* Restore the live allocation if returning its range fails. */
        direct_.allocated.emplace(address, size);
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to free 0x%lx to the range allocator", address);
        return;
    }

    pthread_spin_lock(&spinlock_aligned_);
    direct_.AccountFree(meta, size, NowMs());
    pthread_spin_unlock(&spinlock_aligned_);
}

Result FixedGlobalCache::ReserveSpace() noexcept
{
    Result result = space_.Reserve(options_);
    if (result != UBS_OK) {
        return result;
    }

    const uint32_t blockCount = space_.Slots(options_.block_size_mb);
    const uint32_t blockSizeKb = static_cast<uint32_t>(options_.block_size_mb) * SIZE_1K;
    blocks_.InitSlots(space_.Start(), blockCount, blockSizeKb);

    return UBS_OK;
}

Result FixedGlobalCache::RequestExpandMini(ExpandWait wait) noexcept
{
    return maintainer_.RequestExpandMini(*this, wait);
}
Result FixedGlobalCache::RequestExpandDirect(ExpandWait wait) noexcept
{
    return maintainer_.RequestExpandDirect(*this, wait);
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

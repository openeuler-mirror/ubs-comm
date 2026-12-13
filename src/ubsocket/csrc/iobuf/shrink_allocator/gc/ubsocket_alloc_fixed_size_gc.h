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
#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_GLOBAL_CACHE_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_GLOBAL_CACHE_H

#include <semaphore.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "iobuf/shrink_allocator/maintainer/ubsocket_alloc_fixed_size_maintainer.h"
#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_direct_pool.h"
#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_mini_pool.h"
#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_pool_space.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_config.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"
#include "iobuf/ubsocket_alloc_fixed_size_stats.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

struct DfxDumper;

/* GC owns shared pool state. Lock order: unaligned -> aligned.
 * Heap allocations and the direct/init state are cache-line aligned. */
class alignas(CACHE_LINE_ALIGNMENT) FixedGlobalCache : public Referable {
    friend class FixedAllocator;
    friend class Maintainer;
    friend struct DfxDumper;

public:
    FixedGlobalCache() noexcept
    {
        pthread_spin_init(&spinlock_aligned_, PTHREAD_PROCESS_PRIVATE);
        pthread_spin_init(&spinlock_unaligned_, PTHREAD_PROCESS_PRIVATE);
    }

    virtual ~FixedGlobalCache() noexcept
    {
        pthread_spin_destroy(&spinlock_aligned_);
        pthread_spin_destroy(&spinlock_unaligned_);
        UBS_VLOG_INFO("GC destroy tid=%ld gc=%p", syscall(SYS_gettid), static_cast<void *>(this));
    }

    ALWAYS_INLINE bool IsInit() const noexcept
    {
        return init_.load(std::memory_order_acquire);
    }

    /* Normalize options and reserve the pool's VA. */
    Result Init(FixedAllocatorOptions &options) noexcept;

    /* Stop maintenance, unregister blocks, and release the VA. */
    void UnInit() noexcept;

    /* Return the actual number of mini blocks allocated. */
    uint32_t BatchAllocate(uint16_t requestSize, BatchFill fill, FixedMiniBlock *&blocks);

    /* Return each mini block to its owning block. */
    void BatchFree(FixedMiniBlock *block, uint32_t freeSize) noexcept;

    bool ReleaseThreadCache(FixedMiniBlock *alignedBlocks, uint32_t alignedCount, FixedMiniBlock *unalignedBlocks,
                            uint32_t unalignedCount) noexcept;

    ALWAYS_INLINE uint16_t BatchSize() const noexcept
    {
        return options_.batch_size;
    }

    /* Compute the block index from an in-range address without locking. */
    ALWAYS_INLINE uint32_t BlockIndexOf(uintptr_t address) const noexcept
    {
        return space_.BlockIndexOf(address, options_.block_size_mb);
    }

    bool InRange(uintptr_t address, uint64_t size) noexcept;

    bool BatchInRange(uint16_t batchSize, uintptr_t *addresses, uint64_t *size) noexcept;

    /* Allocate a contiguous range aligned to 4 KiB. */
    bool DirectAllocate(uint32_t size, uintptr_t &address) noexcept;

    void DirectFree(uintptr_t address) noexcept;

    void DfxDumpToLog() noexcept;

    /* DFX: 每发生一次 TC 绑定(含换绑到本池)计数加一, 用于 total_tc 历史累计。 */
    void DfxNoteTcBind() noexcept
    {
        dfx_.tcBindTotal.fetch_add(1, std::memory_order_relaxed);
    }

private:
    /* FixedAllocator holds its lifecycle mutex while reading the snapshot. */
    FixedAllocatorStats GetStats() noexcept;
    void UnInitInner() noexcept;
    Result ReserveSpace() noexcept;

    /* These initialization helpers require mutex_. */
    void InitDerivedStateLocked() noexcept;
    Result InitDirectAllocatorLocked() noexcept;
    Result PreExpandBlocksLocked() noexcept;

    uint32_t BatchAllocateInner(uint16_t requestSize, FixedMiniBlock *&blocks) noexcept;
    uint32_t BatchAllocateInnerPartial(uint32_t requestSize, FixedMiniBlock *&blocks) noexcept;
    uint32_t AlignUpToSingleBatchSize(uint32_t size) noexcept;

    Result RequestExpandMini(ExpandWait wait) noexcept;
    Result RequestExpandDirect(ExpandWait wait) noexcept;

    /* Direct pool operations require mutex_. */
    bool DirectAllocateLocked(uint32_t size, uintptr_t &address) noexcept;

    ALWAYS_INLINE static uint64_t NowMs() noexcept
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    /* Mini allocation state. */
    PoolSpace space_;
    MiniPool mini_;
    ShrinkPlane shrink_;
    pthread_spinlock_t spinlock_aligned_;   /* Guards buckets, free lists, candidates, and block state. */
    pthread_spinlock_t spinlock_unaligned_; /* Acquire before spinlock_aligned_. */
    bool async_expand_enable_ = false;
    /* Direct-pool part of async_expand_enable_: false = expand only on demand (sync). */
    bool direct_async_expand_enable_ = false;
    std::atomic<bool> init_{false};

    /* Direct and initialization state start on a cache-line boundary. */
    alignas(CACHE_LINE_ALIGNMENT) std::mutex mutex_; /* Guards lifecycle and direct allocations. */
    DirectPool direct_;
    BlockRegistry blocks_;
    uint32_t minis_per_block_ = 0;
    FixedAllocatorOptions options_;

    Maintainer maintainer_;

    alignas(CACHE_LINE_ALIGNMENT) FixedDfxCounters dfx_;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_GLOBAL_CACHE_H

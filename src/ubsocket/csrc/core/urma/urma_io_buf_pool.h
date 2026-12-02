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
#ifndef UBS_COMM_URMA_IO_BUF_POOL_H
#define UBS_COMM_URMA_IO_BUF_POOL_H

#include <limits.h>
#include <pthread.h>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_obj_pool.h"
#include "iobuf/expand_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/ubsocket_alloc_fixed_size_stats.h"
#include "iobuf/ubsocket_zcopy_adapter.h"
#include "under_api/urma/urma_types.h"
#include "urma_context_pool.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {
class FixedAllocator;
struct FixedPoolDumpData;
} // namespace shrink_allocator
namespace urma {

/**
 * @brief Local segment registry for zero-copy allocator
 *
 * Holds per-context URMA segments for local buffer blocks
 * (keyed by context id, indexed by block index).
 * Constructed and destroyed together with the owning UrmaIoBufferPool.
 */
struct MemPoolTargetSegments {
    std::unordered_map<uint32_t, std::vector<urma_target_seg_t *>> local_target_segs_; /**< Local buffer segments */
};

struct UrmaPoolStats {
    FixedAllocatorStats memory;
    uint32_t mini_block_size = 0;
    uint64_t mini_failures = 0;
    uint64_t direct_failures = 0;
};

/**
 * @brief URMA zero-copy memory allocator
 *
 * Implements UbsZeroCopyAllocator using URMA registered memory backed by a
 * fixed-size block allocator. Maintains local segment tracking: URMA target
 * segments for own buffer blocks, registered on allocation and indexed by
 * block index in MemPoolTargetSegments.
 *
 * Allocation and deallocation delegate to the underlying FixedAllocator,
 * with memory registration/deregistration callbacks triggered on pool
 * expansion and contraction.
 */
class UrmaIoBufferPool : public UbsZeroCopyAllocator {
public:
    UrmaIoBufferPool() noexcept;
    ~UrmaIoBufferPool() override;
    bool shrink_enabled() const noexcept
    {
        return shrink_allocator_ != nullptr;
    }

    UrmaPoolStats GetPoolStats() noexcept;
    int CollectIobufDump(shrink_allocator::FixedPoolDumpData &dump) noexcept;

    Result init(const UrmaContextPoolPtr &ctx_pool) noexcept;
    Result init(const allocator::FixedAllocatorOptions &options, const UrmaContextPoolPtr &ctx_pool) noexcept;
    void un_init() noexcept;
    void *allocate(size_t size) override;
    void deallocate(void *ptr) override;
    bool multi_allocate(uint16_t count, allocator::FixedLinkedBlock *&blocks) noexcept;
    void *direct_allocate(size_t size) noexcept;
    void direct_release(void *ptr) noexcept;
    uintptr_t get_local_start_addr() const noexcept;
    uintptr_t get_mini_block_head(uintptr_t addr) const noexcept;
    uint32_t get_mini_block_size() const noexcept;
    /* Map between a mini-block head address and its pool-relative index (index = (head -
     * local_start) / mini_block_size). The index fits SenderCRContext.direct.mini_block (21 bits
     * covers a 128GB pool of 64KB blocks). Callers must ensure the address is a mini-block head
     * (get_mini_block_head) inside the pool. */
    uint32_t get_mini_block_index(uintptr_t block_head) const noexcept;
    uintptr_t get_mini_block_head_by_index(uint32_t index) const noexcept;
    uint32_t get_block_size() const noexcept;
    bool InRange(uintptr_t address, uint64_t size) noexcept;
    urma_target_seg_t *get_local_target_seg(UrmaContextPtr ctx, uintptr_t ptr) const noexcept;

    DEFINE_REF_OPERATION_FUNC

private:
    Result init_shrink(const UrmaContextPoolPtr &ctxPool) noexcept;
    Result register_shrink_mem(const UrmaContextPoolPtr &ctxPool, uintptr_t address, size_t size) noexcept;
    Result deregister_shrink_mem(uintptr_t address) noexcept;
    bool allocate_shrink_batch(uint16_t count, allocator::FixedLinkedBlock *&blocks) noexcept;
    uintptr_t shrink_mini_block_head(uintptr_t address) const noexcept;
    bool shrink_in_range(uintptr_t address, uint64_t size) noexcept;
    Result register_mem(const UrmaContextPoolPtr &ctx_pool, uintptr_t ptr, size_t size) noexcept;
    Result deregister_mem(const UrmaContextPoolPtr &ctx_pool, uintptr_t ptr, size_t size) noexcept;
    void RecordAllocationFailure(int &counter) noexcept;

    uintptr_t local_start_addr_{0};
    bool initialized_ = false;
    MemPoolTargetSegments target_segments_;
    DECLARE_REF_COUNT_VARIABLE;
    std::mutex allocation_failures_mutex_;
    int mini_failures_{0};
    int direct_failures_{0};
    allocator::FixedAllocator fixed_allocator_;
    allocator::FixedAllocatorOptions options_;
    std::unique_ptr<shrink_allocator::FixedAllocator> shrink_allocator_;
};
using UrmaIoBufferPoolPtr = Ref<UrmaIoBufferPool>;

ALWAYS_INLINE bool UrmaIoBufferPool::multi_allocate(uint16_t count, allocator::FixedLinkedBlock *&blocks) noexcept
{
    const bool allocated = UNLIKELY(shrink_enabled()) ? allocate_shrink_batch(count, blocks) :
                                                        fixed_allocator_.BatchAllocateWithLinkList(count, blocks);
    if (UNLIKELY(!allocated)) {
        RecordAllocationFailure(mini_failures_);
    }
    return allocated;
}

ALWAYS_INLINE uintptr_t UrmaIoBufferPool::get_local_start_addr() const noexcept
{
    return local_start_addr_;
}

ALWAYS_INLINE uintptr_t UrmaIoBufferPool::get_mini_block_head(uintptr_t addr) const noexcept
{
    if (UNLIKELY(shrink_enabled())) {
        return shrink_mini_block_head(addr);
    }
    return fixed_allocator_.MiniBlockHead(addr);
}

ALWAYS_INLINE uint32_t UrmaIoBufferPool::get_mini_block_size() const noexcept
{
    return options_.mini_block_size_kb << 10;
    ;
}

ALWAYS_INLINE uint32_t UrmaIoBufferPool::get_block_size() const noexcept
{
    return static_cast<uint32_t>(options_.block_size_mb) << 20;
    ;
}

ALWAYS_INLINE uint32_t UrmaIoBufferPool::get_mini_block_index(uintptr_t block_head) const noexcept
{
    return static_cast<uint32_t>((block_head - local_start_addr_) / get_mini_block_size());
}

ALWAYS_INLINE uintptr_t UrmaIoBufferPool::get_mini_block_head_by_index(uint32_t index) const noexcept
{
    return local_start_addr_ + static_cast<uintptr_t>(index) * get_mini_block_size();
}

/* Whether [address, address + size) falls inside the registered buffer pool; callers use it
 * to decide whether an arbitrary iov base carries a mini-block identity. */
ALWAYS_INLINE bool UrmaIoBufferPool::InRange(uintptr_t address, uint64_t size) noexcept
{
    if (UNLIKELY(shrink_enabled())) {
        return shrink_in_range(address, size);
    }
    return fixed_allocator_.InRange(address, size);
}

ALWAYS_INLINE uintptr_t UrmaIoBufferPool::shrink_mini_block_head(uintptr_t address) const noexcept
{
    return shrink_allocator_->MiniBlockHead(address);
}

ALWAYS_INLINE bool UrmaIoBufferPool::shrink_in_range(uintptr_t address, uint64_t size) noexcept
{
    return shrink_allocator_->InRange(address, size);
}

class UrmaDataMetaPool {
public:
    static UrmaDataMetaPool &Instance()
    {
        static UrmaDataMetaPool meta_pool;
        return meta_pool;
    }

public:
    Result Init() noexcept;
    void UnInit() noexcept;

    UrmaDataMeta *Allocate() noexcept;
    void Free(UrmaDataMeta *m) noexcept;

    UrmaDataMeta *BatchAllocate(uint16_t batchSize) noexcept;
    void BatchFree(UrmaDataMeta *m) noexcept;

private:
    ObjectThreadCache &GetTc() noexcept;

private:
    ObjectGlobalCachePtr global_cache_;
    std::mutex mutex_;
};

ALWAYS_INLINE Result UrmaDataMetaPool::Init() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (global_cache_ != nullptr) {
        UBS_VLOG_DEBUG("Already initialized, skip");
        return UBS_OK;
    }

    ObjectPoolOptions options;
    options.block_size_mb = 2;
    options.mini_block_size_bytes = 64;
    options.tc_batch_alloc_count = 128;

    auto tmp_gc = MakeRef<ObjectGlobalCache>("UrmaDataMetaPool", options);
    if (tmp_gc == nullptr) {
        UBS_VLOG_ERR("Failed to init UrmaDataMetaPool ojbect, as create global cache failed, probably out of memory");
        return UBS_ERROR;
    }

    auto result = tmp_gc->Initialize();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to init UrmaDataMetaPool ojbect as init global cache failed");
        return UBS_ERROR;
    }

    global_cache_ = tmp_gc;

    UBS_VLOG_DEBUG("Init UrmaDataMetaPool finished");
    return UBS_OK;
}

ALWAYS_INLINE void UrmaDataMetaPool::UnInit() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (global_cache_ == nullptr) {
        UBS_VLOG_DEBUG("Not initialized, skip");
        return;
    }

    global_cache_->UnInitialize();
    global_cache_ = nullptr;
}

ALWAYS_INLINE ObjectThreadCache &UrmaDataMetaPool::GetTc() noexcept
{
    /* rebind every call: the shared cache may have been re-created by UnInit()/Init() */
    static thread_local ObjectThreadCache tc;
    tc.Rebind(global_cache_.Get());
    return tc;
}

ALWAYS_INLINE UrmaDataMeta *UrmaDataMetaPool::Allocate() noexcept
{
    return reinterpret_cast<UrmaDataMeta *>(GetTc().Allocate());
}

ALWAYS_INLINE void UrmaDataMetaPool::Free(UrmaDataMeta *m) noexcept
{
    GetTc().Free(reinterpret_cast<void *>(m));
}

ALWAYS_INLINE UrmaDataMeta *BatchAllocate(uint16_t batchSize) noexcept
{
    // TODO
    (void)batchSize;
    return nullptr;
}

ALWAYS_INLINE void BatchFree(UrmaDataMeta *m) noexcept
{
    (void)m;
    // TODO
}

/*
 * Fixed-size object pool for UrmaRxOps::DataSlot nodes. A DataSlot must fit (and now exactly
 * fills) the 64B mini block of the shared ObjectGlobalCache, so new fields need another home;
 * this replaces the former 256-entry inline array (16KB per connection).
 */
class UrmaDataSlotPool {
public:
    static UrmaDataSlotPool &Instance()
    {
        static UrmaDataSlotPool slot_pool;
        return slot_pool;
    }

public:
    Result Init() noexcept;
    void UnInit() noexcept;

    void *Allocate() noexcept;
    void Free(void *slot) noexcept;

private:
    ObjectThreadCache &GetTc() noexcept;

private:
    ObjectGlobalCachePtr global_cache_;
    std::mutex mutex_;
};

ALWAYS_INLINE Result UrmaDataSlotPool::Init() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (global_cache_ != nullptr) {
        return UBS_OK;
    }

    ObjectPoolOptions options;
    options.block_size_mb = 2;
    options.mini_block_size_bytes = 64; /* must hold one DataSlot (64B) */
    options.tc_batch_alloc_count = 128;

    auto tmp_gc = MakeRef<ObjectGlobalCache>("UrmaDataSlotPool", options);
    if (tmp_gc == nullptr) {
        UBS_VLOG_ERR("Failed to init UrmaDataSlotPool as create global cache failed");
        return UBS_ERROR;
    }

    auto result = tmp_gc->Initialize();
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to init UrmaDataSlotPool as init global cache failed");
        return UBS_ERROR;
    }

    global_cache_ = tmp_gc;
    return UBS_OK;
}

ALWAYS_INLINE void UrmaDataSlotPool::UnInit() noexcept
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (global_cache_ == nullptr) {
        return;
    }

    global_cache_->UnInitialize();
    global_cache_ = nullptr;
}

ALWAYS_INLINE ObjectThreadCache &UrmaDataSlotPool::GetTc() noexcept
{
    /* rebind every call: the shared cache may have been re-created by UnInit()/Init() */
    static thread_local ObjectThreadCache tc;
    tc.Rebind(global_cache_.Get());
    return tc;
}

ALWAYS_INLINE void *UrmaDataSlotPool::Allocate() noexcept
{
    if (UNLIKELY(global_cache_ == nullptr)) {
        if (UNLIKELY(Init() != UBS_OK)) {
            return nullptr;
        }
    }
    return GetTc().Allocate();
}

ALWAYS_INLINE void UrmaDataSlotPool::Free(void *slot) noexcept
{
    if (slot == nullptr || global_cache_ == nullptr) {
        return;
    }
    GetTc().Free(slot);
}
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_IO_BUF_POOL_H

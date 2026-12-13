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

#ifndef UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXD_SIZE_H
#define UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXD_SIZE_H

#include "ubsocket_alloc_static_fixed_size_gc.h"
#include "ubsocket_alloc_static_fixed_size_tc.h"
#include "ubsocket_alloc_static_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace allocator {

class StaticFixedAllocator {
public:
    StaticFixedAllocator() noexcept = default;
    ~StaticFixedAllocator() = default;

    /**
     * @brief Initialize the allocator with the given options
     *
     * The pool space must be reserved by the caller and passed in through
     * StaticFixedAllocOptions::gc_mem_start_address.
     *
     * @param options      [in] options of the allocator
     * @return UBS_OK if successful
     */
    Result Init(const StaticFixedAllocOptions &options) noexcept;

    /**
     * @brief Release the allocator and the mini blocks it owns
     */
    void UnInit() noexcept;

    /**
     * @brief Allocate one mini block
     *
     * Allocates through the thread cache when it is enabled, otherwise from the global cache.
     *
     * @param out          [out] address of the allocated mini block
     * @return true if allocated
     */
    bool TcAllocate(uintptr_t &out) noexcept;

    /**
     * @brief Free one mini block
     *
     * Frees through the thread cache when it is enabled, otherwise to the global cache.
     *
     * @param ptr          [in] address returned by Allocate()
     */
    void TcFree(uintptr_t ptr) noexcept;

    /**
     * @brief Allocate demand mini blocks from the global cache directly
     *
     * Bypasses the thread cache. The addresses of the allocated mini blocks are filled into out.
     *
     * @param out          [out] array that receives the allocated mini block addresses
     * @param demand       [in] how many mini blocks requested
     * @return allocated mini block count, 0 if nothing is allocated
     */
    uint32_t GcAllocate(uintptr_t *&out, uint16_t demand) noexcept;

    /**
     * @brief Free size mini blocks to the global cache directly
     *
     * Bypasses the thread cache. The mini block addresses to be freed are stored in ptr.
     *
     * @param ptr          [in] array of the mini block addresses to be freed
     * @param size         [in] count of the mini block addresses
     */
    void GcFree(uintptr_t *ptr, uint16_t size) noexcept;

    /**
     * @brief Get the start address of the reserved pool
     *
     * @param out          [out] start address of the pool
     * @return true if the allocator is initialized
     */
    bool GetMemStartAddress(uintptr_t &out) noexcept;

    /**
     * @brief Get the total size of the reserved pool
     *
     * @return pool size in bytes, 0 if the allocator is not initialized
     */
    uint64_t GetMemSize() noexcept;

    /**
     * @brief Get the count of mini blocks in the pool
     *
     * @return mini block count, 0 if the allocator is not initialized
     */
    uint32_t GetBlockCount() const noexcept;

    /**
     * @brief Get the free mini block count held by the global cache
     *
     * Blocks cached in thread caches are not included.
     *
     * @return free mini block count in the global cache
     */
    uint32_t FreeBlockCount() const noexcept;

private:
    StaticFixedThreadCache &GetTC() noexcept;

private:
    StaticFixedGlobalCachePtr gc_{nullptr};
    bool inited_{false};
    bool enable_tc_{false};
    uint32_t block_count_{0};
    uintptr_t mem_start_address_{0};
    uint64_t mem_size_{0};
    std::mutex mutex_;
};

ALWAYS_INLINE bool StaticFixedAllocator::TcAllocate(uintptr_t &out) noexcept
{
    /* step0: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Not initialized");
        return false;
    }

    out = 0;

    /* step1 get and rebind tc */
    auto &tc = GetTC();
    tc.Rebind(gc_);

    /* step1 call tc to allocate */
    return tc.Allocate(out);
}

ALWAYS_INLINE void StaticFixedAllocator::TcFree(uintptr_t ptr) noexcept
{
    if (UNLIKELY(ptr == 0)) {
        return;
    }

    /* step0: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Not initialized");
        return;
    }

    /* step1.1 get and rebind tc */
    auto &tc = GetTC();
    tc.Rebind(gc_);

    /* step1.2 call tc to free */
    tc.Free(ptr);
}

ALWAYS_INLINE uint32_t StaticFixedAllocator::GcAllocate(uintptr_t *&out, uint16_t demand) noexcept
{
    /* step1: check param */
    if (UNLIKELY(out == nullptr || demand == 0)) {
        return 0;
    }

    /* step2: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Not initialized");
        return 0;
    }

    /* step3: check gc is nullptr or not */
    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_ERR("Global cache is null");
        return 0;
    }

    /* step4: call gc to allocate many */
    return gc_->UnalignedAllocateMany(out, demand);
}

ALWAYS_INLINE void StaticFixedAllocator::GcFree(uintptr_t *ptr, uint16_t size) noexcept
{
    /* step1: check param */
    if (UNLIKELY(ptr == nullptr || size == 0)) {
        return;
    }

    /* step2: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Not initialized");
        return;
    }

    /* step3: check gc is nullptr or not */
    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_ERR("Global cache is null");
        return;
    }

    /* step4: call gc to free many */
    gc_->UnalignedFreeMany(ptr, size);
}

ALWAYS_INLINE bool StaticFixedAllocator::GetMemStartAddress(uintptr_t &out) noexcept
{
    if (UNLIKELY(!inited_ || mem_start_address_ == 0)) {
        UBS_VLOG_ERR("Not initialized");
        return false;
    }

    out = mem_start_address_;
    return true;
}

ALWAYS_INLINE uint64_t StaticFixedAllocator::GetMemSize() noexcept
{
    return mem_size_;
}

ALWAYS_INLINE uint32_t StaticFixedAllocator::GetBlockCount() const noexcept
{
    return block_count_;
}

ALWAYS_INLINE uint32_t StaticFixedAllocator::FreeBlockCount() const noexcept
{
    if (UNLIKELY(gc_ == nullptr)) {
        return 0;
    }
    return gc_->FreeBlockCount();
}

ALWAYS_INLINE StaticFixedThreadCache &StaticFixedAllocator::GetTC() noexcept
{
    static thread_local StaticFixedThreadCache tc;
    return tc;
}

} // namespace allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXD_SIZE_H

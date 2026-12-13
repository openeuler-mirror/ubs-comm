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
#include "urma_io_buf_pool.h"

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"
#include "urma_backend.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

Result UrmaIoBufferPool::init(const UrmaContextPoolPtr &ctx_pool) noexcept
{
    if (initialized_) {
        return UBS_OK;
    }
    if (UrmaSetting::UBS_BUF_SHRINK_MODE == BufShrinkMode::ENABLED) {
        const auto result = init_shrink(ctx_pool);
        initialized_ = result == UBS_OK;
        return result;
    }
    options_.expanded_callback = [this, ctx_pool](uintptr_t address, uint64_t size, uint32_t flags) -> Result {
        if (flags == allocator::ADD) {
            return this->register_mem(ctx_pool, address, size);
        }
        if (flags == allocator::REMOVE) {
            return this->deregister_mem(ctx_pool, address, size);
        }
        return UBS_ERROR;
    };

    auto block_count = (options_.pool_space_size_gb << 10) / options_.block_size_mb;
    auto all_contexts = ctx_pool->Contexts();
    for (auto &iter : all_contexts) {
        auto &ctx = iter.second;
        if (ctx == nullptr) {
            UBS_VLOG_WARN("context for dev(%s) eid index(%d) is null, dont create jfce for this device",
                          iter.first.first.c_str(), iter.first.second);
            continue;
        }
        target_segments_.local_target_segs_.emplace(ctx->Id(), std::vector<urma_target_seg_t *>(block_count, nullptr));
    }

    auto res = fixed_allocator_.Init(options_);
    if (res != UBS_OK) {
        UBS_SLOG_ERR("fixed_allocator initialization failed, result: " << res);
        return res;
    }

    initialized_ = true;
    return UBS_OK;
}

Result UrmaIoBufferPool::init(const allocator::FixedAllocatorOptions &options,
                              const UrmaContextPoolPtr &ctx_pool) noexcept
{
    if (!initialized_) {
        options_ = options;
    }

    return init(ctx_pool);
}

void UrmaIoBufferPool::un_init() noexcept
{
    if (shrink_enabled()) {
        shrink_allocator_->UnInit();
        shrink_allocator_.reset();
        target_segments_.local_target_segs_.clear();
        local_start_addr_ = 0;
    } else {
        fixed_allocator_.UnInit();
    }
    initialized_ = false;
}

void *UrmaIoBufferPool::allocate(size_t size)
{
    if (UNLIKELY(size > options_.mini_block_size_kb * 1024U)) {
        UBS_SLOG_WARN("size = " << size << ", should not greater then " << options_.mini_block_size_kb << "KB");
        return nullptr;
    }

    uintptr_t address = 0;
    const bool allocated = shrink_enabled() ? shrink_allocator_->Allocate(address) : fixed_allocator_.Allocate(address);
    if (LIKELY(allocated)) {
        return reinterpret_cast<void *>(address);
    }
    RecordAllocationFailure(mini_failures_);
    return nullptr;
}

void UrmaIoBufferPool::deallocate(void *ptr)
{
    if (UNLIKELY(shrink_enabled())) {
        shrink_allocator_->Free(reinterpret_cast<uintptr_t>(ptr));
        return;
    }
    fixed_allocator_.Free(reinterpret_cast<uintptr_t>(ptr));
}

void *UrmaIoBufferPool::direct_allocate(size_t size) noexcept
{
    uintptr_t address = 0;
    const bool allocated = shrink_enabled() ? shrink_allocator_->DirectAllocate(size, address) :
                                              fixed_allocator_.DirectAllocate(size, address);
    if (LIKELY(allocated)) {
        return reinterpret_cast<void *>(address);
    }
    RecordAllocationFailure(direct_failures_);
    return nullptr;
}

void UrmaIoBufferPool::RecordAllocationFailure(int &counter) noexcept
{
    std::lock_guard<std::mutex> lock(allocation_failures_mutex_);
    if (counter < INT_MAX) {
        ++counter;
    }
}

UrmaPoolStats UrmaIoBufferPool::GetPoolStats() noexcept
{
    UrmaPoolStats stats;
    stats.memory = shrink_enabled() ? shrink_allocator_->GetStats() : fixed_allocator_.GetStats();
    stats.mini_block_size = get_mini_block_size();
    std::lock_guard<std::mutex> lock(allocation_failures_mutex_);
    stats.mini_failures = static_cast<uint64_t>(mini_failures_);
    stats.direct_failures = static_cast<uint64_t>(direct_failures_);
    return stats;
}

void UrmaIoBufferPool::direct_release(void *ptr) noexcept
{
    if (UNLIKELY(shrink_enabled())) {
        shrink_allocator_->DirectFree(reinterpret_cast<uintptr_t>(ptr));
        return;
    }
    fixed_allocator_.DirectFree(reinterpret_cast<uintptr_t>(ptr));
}

urma_target_seg_t *UrmaIoBufferPool::get_local_target_seg(UrmaContextPtr ctx, uintptr_t ptr) const noexcept
{
    if (UNLIKELY(ctx == nullptr)) {
        UBS_SLOG_WARN("get_local_target_seg: null context, addr=0x" << std::hex << ptr);
        return nullptr;
    }
    uint32_t block_index = static_cast<uint32_t>(((ptr - local_start_addr_) >> 20) / options_.block_size_mb);
    if (UNLIKELY(block_index >= (options_.pool_space_size_gb << 10) / options_.block_size_mb)) {
        return nullptr;
    }
    auto iter = target_segments_.local_target_segs_.find(ctx->Id());
    if (UNLIKELY(iter == target_segments_.local_target_segs_.end())) {
        return nullptr;
    }
    if (UNLIKELY(shrink_enabled())) {
        return __atomic_load_n(&iter->second[block_index], __ATOMIC_ACQUIRE);
    }
    return iter->second[block_index];
}

Result UrmaIoBufferPool::register_mem(const UrmaContextPoolPtr &ctx_pool, uintptr_t ptr, size_t size) noexcept
{
    if (local_start_addr_ == 0) {
        local_start_addr_ = ptr;
    }
    uint32_t block_index = static_cast<uint32_t>(((ptr - local_start_addr_) >> 20) / options_.block_size_mb);

    urma_reg_seg_flag_t flag{};
    flag.value = 0;
    flag.bs.token_policy = URMA_TOKEN_NONE;
    flag.bs.cacheable = URMA_NON_CACHEABLE;
    flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;

    urma_seg_cfg_t seg_cfg = {
        .va = ptr, .len = size, .token_id = nullptr, .token_value = {}, .flag = flag, .user_ctx = 0, .iova = 0};
    auto all_contexts = ctx_pool->Contexts();
    for (auto &iter : all_contexts) {
        auto &ctx = iter.second;
        if (ctx == nullptr) {
            UBS_VLOG_WARN("context for dev(%s) eid index(%d) is null, dont create jfce for this device",
                          iter.first.first.c_str(), iter.first.second);
            continue;
        }
        seg_cfg.token_id = ctx->TokenId();
        seg_cfg.flag.bs.token_id_valid = (seg_cfg.token_id != nullptr) ? URMA_TOKEN_ID_VALID : URMA_TOKEN_ID_INVALID;
        errno = 0;
        auto local_seg = UrmaApi::urma_register_seg(ctx->Handle(), &seg_cfg);
        if (local_seg == nullptr) {
            errno = UrmaErrnoConverter::ConvertErrno(errno, UrmaApiGroup::UAG_RESOURCE);
            UBS_VLOG_ERR("[URMA_API] urma register_seg(ptr=0x%lx, size=0x%lx) failed, errno: %d!", ptr, size, errno);
            return UBS_ERROR;
        }

        target_segments_.local_target_segs_[ctx->Id()][block_index] = local_seg;

        UBS_VLOG_TRACE("urma register_seg(ptr=0x%lx, size=0x%lx) token-id: 0x%x OK", ptr, size,
                       local_seg->seg.token_id);
        UBS_SLOG_TRACE("register got segment: " << local_seg->seg);
    }
    return UBS_OK;
}

Result UrmaIoBufferPool::deregister_mem(const UrmaContextPoolPtr &ctx_pool, uintptr_t ptr, size_t size) noexcept
{
    uint32_t block_index = static_cast<uint32_t>(((ptr - local_start_addr_) >> 20) / options_.block_size_mb);
    for (auto iter : target_segments_.local_target_segs_) {
        auto target_segs = iter.second;
        if (target_segs.size() <= block_index) {
            UBS_SLOG_ERR("urma deregister_seg(ptr=0x" << std::hex << ptr << ", size=0x" << size
                                                      << ") failed for block_index error!");
            return UBS_ERROR;
        }
        auto local_seg = target_segs[block_index];
        if (local_seg == nullptr) {
            UBS_SLOG_ERR("urma deregister_seg(ptr=0x" << std::hex << ptr << ", size=0x" << size
                                                      << ") failed for seg is null!");
            return UBS_ERROR;
        }
        auto unregister_ret = UrmaApi::urma_unregister_seg(local_seg);
        if (unregister_ret != URMA_SUCCESS) {
            errno = UrmaErrnoConverter::Convert(unregister_ret, UrmaApiGroup::UAG_RESOURCE);
            UBS_SLOG_ERR("[URMA_API] urma deregister_seg(ptr=0x" << std::hex << ptr << ", size=0x" << size
                                                                 << ") failed, errno " << errno);
            return UBS_ERROR;
        }
        target_segs[block_index] = nullptr;
    }
    return UBS_OK;
}

} // namespace urma
} // namespace ubs
} // namespace ock

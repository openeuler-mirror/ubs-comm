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
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_config.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

UrmaIoBufferPool::UrmaIoBufferPool() noexcept = default;

UrmaIoBufferPool::~UrmaIoBufferPool()
{
    if (shrink_enabled()) {
        un_init();
    }
}

Result UrmaIoBufferPool::init_shrink(const UrmaContextPoolPtr &ctxPool) noexcept
{
    auto pool =
        std::unique_ptr<shrink_allocator::FixedAllocator>(new (std::nothrow) shrink_allocator::FixedAllocator());
    if (pool == nullptr) {
        return UBS_MALLOC_FAILED;
    }

    shrink_allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = options_.pool_space_start_tb;
    options.pool_space_size_gb = options_.pool_space_size_gb;
    options.block_size_mb = options_.block_size_mb;
    /* Convert the rounded block counts back to MiB for the shrink allocator. */
    options.init_size_mb = static_cast<uint32_t>(options_.init_block_count) * options_.block_size_mb;
    options.init_direct_size_mb = static_cast<uint32_t>(options_.init_direct_block_count) * options_.block_size_mb;
    options.mini_block_size_kb = options_.mini_block_size_kb;
    options.batch_size = UrmaSetting::UBS_BUF_BATCH_SIZE;
    options.async_expand = options_.async_expand;
    options.async_expand_threshold = options_.async_expand_threshold;
    options.shrink_free_ratio = UrmaSetting::UBS_BUF_SHRINK_FREE_RATIO;
    options.shrink_min_free_blocks = UrmaSetting::UBS_BUF_SHRINK_MIN_FREE_BLOCKS;
    options.shrink_min_resident_mini_blocks = UrmaSetting::UBS_BUF_SHRINK_MIN_RESIDENT_MINI_BLOCKS;
    options.shrink_min_resident_direct_blocks = UrmaSetting::UBS_BUF_SHRINK_MIN_RESIDENT_DIRECT_BLOCKS;
    options.shrink_decay_ms = UrmaSetting::UBS_BUF_SHRINK_DECAY_MS;
    options.shrink_tick_ms = UrmaSetting::UBS_BUF_SHRINK_TICK_MS;
    options.shrink_cooldown_ms = UrmaSetting::UBS_BUF_SHRINK_COOLDOWN_MS;
    options.expanded_callback = [this, ctxPool](uintptr_t address, uint64_t size, uint32_t flag) {
        return flag == shrink_allocator::ADD ? register_shrink_mem(ctxPool, address, size) :
                                               deregister_shrink_mem(address);
    };
    const auto verified = shrink_allocator::ValidateOptions(options);
    if (verified != UBS_OK) {
        return verified;
    }
    options_.pool_space_size_gb = options.pool_space_size_gb;
    options_.block_size_mb = options.block_size_mb;
    options_.mini_block_size_kb = options.mini_block_size_kb;
    const auto count = (options_.pool_space_size_gb << 10) / options_.block_size_mb;
    auto &local = target_segments_.local_target_segs_;
    local.clear();
    local_start_addr_ = 0;
    for (const auto &entry : ctxPool->Contexts()) {
        if (entry.second != nullptr) {
            local.emplace(entry.second->Id(), std::vector<urma_target_seg_t *>(count, nullptr));
        }
    }
    const auto result = pool->Init(options);
    if (result == UBS_OK) {
        shrink_allocator_ = std::move(pool);
    } else {
        local.clear();
        local_start_addr_ = 0;
    }
    return result;
}

Result UrmaIoBufferPool::register_shrink_mem(const UrmaContextPoolPtr &ctxPool, uintptr_t address, size_t size) noexcept
{
    if (local_start_addr_ == 0) {
        local_start_addr_ = address;
    }
    const auto blockIndex = (address - local_start_addr_) / get_block_size();
    urma_seg_cfg_t config{};
    config.va = address;
    config.len = size;
    config.flag.bs.token_policy = URMA_TOKEN_NONE;
    config.flag.bs.cacheable = URMA_NON_CACHEABLE;
    config.flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;
    const auto contexts = ctxPool->Contexts();
    for (const auto &entry : contexts) {
        const auto &ctx = entry.second;
        if (ctx == nullptr) {
            continue;
        }
        const auto found = target_segments_.local_target_segs_.find(ctx->Id());
        if (found == target_segments_.local_target_segs_.end() || blockIndex >= found->second.size()) {
            (void)deregister_shrink_mem(address);
            return UBS_ERROR;
        }
        auto &slot = found->second[blockIndex];
        config.token_id = ctx->TokenId();
        config.flag.bs.token_id_valid = config.token_id != nullptr ? URMA_TOKEN_ID_VALID : URMA_TOKEN_ID_INVALID;
        auto *segment = UrmaApi::urma_register_seg(ctx->Handle(), &config);
        if (segment == nullptr) {
            UBS_VLOG_ERR("[IOBUF_POOL] register segment failed, address=0x%lx errno=%d", address, errno);
            (void)deregister_shrink_mem(address);
            return UBS_ERROR;
        }
        __atomic_store_n(&slot, segment, __ATOMIC_RELEASE);
    }
    return UBS_OK;
}

Result UrmaIoBufferPool::deregister_shrink_mem(uintptr_t address) noexcept
{
    const auto blockIndex = (address - local_start_addr_) / get_block_size();
    Result result = UBS_OK;
    for (auto &entry : target_segments_.local_target_segs_) {
        if (blockIndex >= entry.second.size()) {
            /* Continue unregistering from the remaining contexts. */
            result = UBS_ERROR;
            continue;
        }
        auto &slot = entry.second[blockIndex];
        auto *segment = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        if (segment == nullptr) {
            continue;
        }
        if (UrmaApi::urma_unregister_seg(segment) != URMA_SUCCESS) {
            UBS_VLOG_ERR("[IOBUF_POOL] unregister segment failed, address=0x%lx errno=%d", address, errno);
            result = UBS_ERROR;
            continue;
        }
        __atomic_store_n(&slot, static_cast<urma_target_seg_t *>(nullptr), __ATOMIC_RELEASE);
    }
    return result;
}

bool UrmaIoBufferPool::allocate_shrink_batch(uint16_t count, allocator::FixedLinkedBlock *&blocks) noexcept
{
    shrink_allocator::FixedLinkedBlock *head = nullptr;
    if (!shrink_allocator_->BatchAllocateWithLinkList(count, head)) {
        return false;
    }
    static_assert(sizeof(*head) == sizeof(*blocks), "iobuf batch link size");
    static_assert(alignof(decltype(*head)) == alignof(decltype(*blocks)), "iobuf batch link alignment");
    blocks = reinterpret_cast<allocator::FixedLinkedBlock *>(head);
    return true;
}

uintptr_t UrmaIoBufferPool::shrink_mini_block_head(uintptr_t address) const noexcept
{
    return shrink_allocator_->MiniBlockHead(address);
}

bool UrmaIoBufferPool::shrink_in_range(uintptr_t address, uint64_t size) noexcept
{
    return shrink_allocator_->InRange(address, size);
}

} // namespace urma
} // namespace ubs
} // namespace ock

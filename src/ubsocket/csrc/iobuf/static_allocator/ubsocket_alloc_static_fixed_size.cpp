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

#include "ubsocket_alloc_static_fixed_size.h"

namespace ock {
namespace ubs {
namespace allocator {

Result StaticFixedAllocator::Init(const StaticFixedAllocOptions &options) noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (gc_ != nullptr) {
        UBS_VLOG_DEBUG("Already initialized");
        return UBS_OK;
    }

    auto gc = MakeRef<StaticFixedGlobalCache>();
    if (gc == nullptr) {
        UBS_VLOG_ERR("Failed to create global cache, probably out of memory");
        return UBS_MALLOC_FAILED;
    }

    auto result = gc->Init(options);
    if (result != UBS_OK) {
        UBS_VLOG_ERR("Failed to init static fixed allocator, result=%d", result);
        return result;
    }

    gc_ = gc;
    block_count_ = options.mini_block_count;
    mem_start_address_ = options.gc_mem_start_address;
    mem_size_ = SIZE_1M * static_cast<uint64_t>(options.gc_mem_size_mb);
    inited_ = true;

    UBS_VLOG_DEBUG("Initialized");
    return UBS_OK;
}

void StaticFixedAllocator::UnInit() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (gc_ == nullptr) {
        UBS_VLOG_DEBUG("Not initialized");
        return;
    }

    gc_->UnInit();
    gc_ = nullptr;
    enable_tc_ = false;
    mem_start_address_ = 0;
    mem_size_ = 0;
    block_count_ = 0;
    inited_ = false;
    UBS_VLOG_DEBUG("Uninitialized");
}

} // namespace allocator
} // namespace ubs
} // namespace ock

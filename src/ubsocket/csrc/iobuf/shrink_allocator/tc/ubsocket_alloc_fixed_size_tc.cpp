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
#include "iobuf/shrink_allocator/tc/ubsocket_alloc_fixed_size_tc.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

void FixedThreadCache2::UpdateBatchSize() noexcept
{
    const uint32_t configured = (gc_ != nullptr) ? gc_->BatchSize() : DEFAULT_BATCH_SIZE;
    batch_size_ = (configured == 0) ? DEFAULT_BATCH_SIZE : configured;
    free_threshold_ = 2 * batch_size_;
}

FixedMiniBlock *FixedThreadCache2::AllocateFromGC(uint32_t requestSize, uint32_t &allocatedCount) noexcept
{
    FixedMiniBlock *tmp = nullptr;
    allocatedCount = 0;

    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_ERR("[IOBUF_POOL] Thread cache is not bound to a global cache");
        return nullptr;
    }

    /* RequireFull can request expansion when the cache cannot supply a full batch. */
    allocatedCount = static_cast<uint32_t>(gc_->BatchAllocate(requestSize, BatchFill::RequireFull, tmp));
    return tmp;
}

void FixedThreadCache2::UnInit() noexcept
{
    if (gc_ == nullptr) {
        return;
    }
    if (gc_->IsInit()) {
        FreeAllToGC();
    } else {
        DropAll();
    }
    gc_ = nullptr;
}

void FixedThreadCache2::Rebind(FixedGlobalCache *pool) noexcept
{
    if (gc_.Get() == pool) {
        return;
    }

    if (gc_ != nullptr) {
        if (gc_->IsInit()) {
            FreeAllToGC();
        } else {
            DropAll();
        }
    }
    gc_ = pool;
    UpdateBatchSize();
}

void FixedThreadCache2::DropAll() noexcept
{
    unaligned_head_ = nullptr;
    unaligned_tail_ = nullptr;
    unaligned_free_count_ = 0;
    n_m_aligned_head_ = nullptr;
    n_m_aligned_tail_ = nullptr;
    n_m_aligned_free_count_ = 0;
}

void FixedThreadCache2::FreeAllToGC() noexcept
{
    if (unaligned_free_count_ == 0 && n_m_aligned_free_count_ == 0) {
        return;
    }
    if (gc_ == nullptr) {
        DropAll();
        return;
    }

    if (n_m_aligned_head_ != nullptr) {
        gc_->BatchFree(n_m_aligned_head_, n_m_aligned_free_count_);
    }
    if (unaligned_head_ != nullptr) {
        gc_->BatchFree(unaligned_head_, unaligned_free_count_);
    }
    DropAll();
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

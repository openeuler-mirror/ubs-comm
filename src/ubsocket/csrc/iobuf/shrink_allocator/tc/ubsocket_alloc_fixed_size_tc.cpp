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

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

void FixedDfxTcRegistry::DfxUnbind(FixedThreadCache2 *tc) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].tc != tc) {
            continue;
        }
        /* 调用方保证归还已完成(FreeAllToGC/DropAll 在前), 此处计数即最终未归还量。 */
        uint32_t unaligned = 0;
        uint32_t alignedMinis = 0;
        int64_t borrowed = 0;
        FixedGlobalCache *owner = nullptr;
        tc->DfxFillSnapshot(unaligned, alignedMinis, borrowed, owner);
        const uint64_t held = static_cast<uint64_t>(unaligned) + alignedMinis;
        if (owner != nullptr && borrowed != static_cast<int64_t>(held)) {
            retired_.push_back(FixedDfxRetiredTc{entries_[i].tid, owner, unaligned, alignedMinis, borrowed});
            if (retired_.size() > DFX_RETIRED_MAX) {
                retired_.erase(retired_.begin());
            }
        }
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
        return;
    }
}

void FixedThreadCache2::UpdateBatchSize() noexcept
{
    const uint32_t configured = (gc_ != nullptr) ? gc_->BatchSize() : DEFAULT_BATCH_SIZE;
    batch_size_ = (configured == 0) ? DEFAULT_BATCH_SIZE : configured;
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
    if (allocatedCount == requestSize) {
        /* 短链由调用方还回 GC，不计入净借走。 */
        dfx_borrowed_ += allocatedCount;
    }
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
    /* 先归还再注销: 快照里留下的才是最终未归还量。 */
    GetDfxTcRegistry().DfxUnbind(this);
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
    GetDfxTcRegistry().DfxUnbind(this);
    dfx_borrowed_ = 0;
    gc_ = pool;
    UpdateBatchSize();
    if (pool != nullptr) {
        GetDfxTcRegistry().DfxBind(this);
        pool->DfxNoteTcBind();
    }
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
    dfx_borrowed_ -= (n_m_aligned_free_count_ + unaligned_free_count_);
    DropAll();
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

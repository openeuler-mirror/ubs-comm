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
#ifndef UBS_COMM_URMA_TIME_PAGE_H
#define UBS_COMM_URMA_TIME_PAGE_H

#include <atomic>
#include <cstdint>
#include <unordered_map>

#include "common/ubsocket_common_includes.h"
#include "profiling/ubsocket_prof.h"
#include "under_api/urma/urma_types.h"
#include "urma_context_pool.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Process-wide 4K page that publishes the local monotonic clock so peers can read it with a
 * one-sided URMA READ.
 *
 * Layout (all slots are 8-byte aligned):
 *   slot 0            : the local clock, refreshed by the index-0 poller every cycle
 *   slots 1 .. 511    : local landing buffers for peer-time READ requests; managed by a bitmap
 *
 * The page is registered per URMA context with the same token/flag as the IO buffer pool, so an
 * import-free user tseg carrying the peer's pool token can read slot 0 across the wire.
 */
class UrmaTimePage {
public:
    static constexpr uint32_t kPageSize = 4096;
    static constexpr uint32_t kSlotCount = kPageSize / sizeof(uint64_t); /* 512 */
    static constexpr uint32_t kSlotWords = kSlotCount / 64U;             /* 8 x 64-bit words */
    static constexpr uint32_t kTimeSlotIndex = 0;
    static constexpr uint32_t kFirstDataSlot = 1;
    static constexpr uint32_t kDataSlotCount = kSlotCount - kFirstDataSlot; /* 511 */

    UrmaTimePage() noexcept
    {
        ResetSlots();
    }
    ~UrmaTimePage() noexcept
    {
        UnInit();
    }

    UrmaTimePage(const UrmaTimePage &) = delete;
    UrmaTimePage &operator=(const UrmaTimePage &) = delete;

    Result Init(const UrmaContextPoolPtr &ctxPool) noexcept;
    void UnInit() noexcept;

    bool Enabled() const noexcept;
    uintptr_t BaseAddr() const noexcept;
    uintptr_t SlotAddr(uint32_t slot) const noexcept;
    /* Registered target segment of this context (nullptr if the context is unknown). */
    urma_target_seg_t *Seg(uint32_t ctxId) const noexcept;

    /* Allocate/free a landing slot (1..511). Alloc returns -1 when the bitmap is exhausted. */
    int AllocSlot() noexcept;
    void FreeSlot(uint32_t slot) noexcept;

    /* Poller cycle hook: installed only on the index-0 poller; writes the clock slot each call. */
    void OnPollCycle() noexcept;

    /* Bounded wait timeout (ms) the updater poller should use; 0 when the feature is disabled. */
    static uint32_t RefreshIntervalMs() noexcept;

private:
    void ResetSlots() noexcept;

    bool enabled_ = false;
    void *page_ = nullptr;
    uintptr_t base_ = 0;
    std::unordered_map<uint32_t, urma_target_seg_t *> segs_;
    /* One bit per 8-byte slot; bit 0 (the published clock slot) stays permanently set.
     * Allocation/free are wait-free CAS/fetch_and, so no mutex is needed. */
    std::atomic<uint64_t> slots_[kSlotWords];
};

ALWAYS_INLINE bool UrmaTimePage::Enabled() const noexcept
{
    return enabled_;
}

ALWAYS_INLINE uintptr_t UrmaTimePage::BaseAddr() const noexcept
{
    return base_;
}

ALWAYS_INLINE uintptr_t UrmaTimePage::SlotAddr(uint32_t slot) const noexcept
{
    return base_ + static_cast<uintptr_t>(slot) * sizeof(uint64_t);
}

ALWAYS_INLINE urma_target_seg_t *UrmaTimePage::Seg(uint32_t ctxId) const noexcept
{
    auto iter = segs_.find(ctxId);
    return iter == segs_.end() ? nullptr : iter->second;
}

ALWAYS_INLINE void UrmaTimePage::FreeSlot(uint32_t slot) noexcept
{
    if (UNLIKELY(slot < kFirstDataSlot || slot >= kSlotCount)) {
        return;
    }
    const uint32_t word = slot / 64U;
    const uint64_t mask = 1ULL << (slot % 64U);
    slots_[word].fetch_and(~mask, std::memory_order_acq_rel);
}

ALWAYS_INLINE void UrmaTimePage::OnPollCycle() noexcept
{
    if (UNLIKELY(!enabled_)) {
        return;
    }
    /* Consumed only by remote URMA READ/DMA (no local reader), and the 8-byte slot carries no
     * companion field, so relaxed is enough; the store is still atomic and cannot be elided. */
    __atomic_store_n(reinterpret_cast<uint64_t *>(SlotAddr(kTimeSlotIndex)), ubsocket_get_timeNs(), __ATOMIC_RELAXED);
}

ALWAYS_INLINE uint32_t UrmaTimePage::RefreshIntervalMs() noexcept
{
    const uint32_t us = UrmaSetting::UBS_TIME_PAGE_REFRESH_US;
    const uint32_t ms = (us + 999U) / 1000U;
    return ms == 0 ? 1U : ms;
}

ALWAYS_INLINE void UrmaTimePage::ResetSlots() noexcept
{
    for (uint32_t i = 0; i < kSlotWords; ++i) {
        slots_[i].store(0, std::memory_order_relaxed);
    }
    /* Reserve the published-clock slot permanently. */
    slots_[kTimeSlotIndex / 64U].store(1ULL << (kTimeSlotIndex % 64U), std::memory_order_relaxed);
}

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_TIME_PAGE_H

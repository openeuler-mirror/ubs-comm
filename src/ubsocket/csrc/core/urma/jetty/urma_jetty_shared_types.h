/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_URMA_JETTY_SHARED_TYPES_H
#define UBS_COMM_URMA_JETTY_SHARED_TYPES_H
#include <atomic>
#include <vector>
#include "core/urma/urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

/* Transient atomic view over a plain object */
template <typename T>
class atomic_ref {
    std::atomic<T>* ref_;
public:
    explicit atomic_ref(T& obj)
        : ref_(reinterpret_cast<std::atomic<T>*>(&obj)) {}

    void store(T val, std::memory_order order = std::memory_order_seq_cst) const noexcept
    {
        ref_->store(val, order);
    }

    T load(std::memory_order order = std::memory_order_seq_cst) const noexcept
    {
        return ref_->load(order);
    }

    T fetch_add(T val, std::memory_order order = std::memory_order_seq_cst) noexcept
    {
        return ref_->fetch_add(val, order);
    }

    bool compare_exchange_strong(T& expected, T desired,
                                 std::memory_order success = std::memory_order_seq_cst,
                                 std::memory_order failure = std::memory_order_seq_cst) noexcept
    {
        return ref_->compare_exchange_strong(expected, desired, success, failure);
    }
};

/* Atomic round-robin over a plain counter: fetch-add modulo range with wrap-back so the
 * counter never drifts beyond its range under concurrency. The counter must only be
 * touched via atomic_ref on the data path (see atomic_ref rules). */
inline uint32_t FetchAddRoundRobin(uint32_t &counter, uint32_t range) noexcept
{
    atomic_ref<uint32_t> atomic_counter(counter);
    uint32_t idx = atomic_counter.fetch_add(1, std::memory_order_relaxed);
    if (UNLIKELY(idx >= range)) {
        idx = idx % range;
        uint32_t next = idx + 1;
        atomic_counter.compare_exchange_strong(next, idx, std::memory_order_relaxed, std::memory_order_relaxed);
    }
    return idx;
}

struct UrmaJettySlotBase {
    UrmaJettyPtr jetty;
    uint32_t bucket_index;
    /* pick output: 1 when the picked WR must carry a local completion (per-jetty post cadence) */
    uint32_t complete_enable = 0;
};

struct UrmaSendJettySlot : UrmaJettySlotBase {
    /* WRs routed to this jetty, counted across all post paths; every period-th post carries a
     * local CQE so the shared jfs drains */
    uint32_t wr_post_count = 0;

    /* returns 1 when this post must set complete_enable; period must be non-zero */
    uint32_t OnPost(uint32_t period) noexcept
    {
        atomic_ref<uint32_t> count(wr_post_count);
        return count.fetch_add(1, std::memory_order_relaxed) % period == 0 ? 1U : 0U;
    }
};

struct UrmaRecvJettySlot : UrmaJettySlotBase {
    /* recv slots are never send-picked; cadence not applicable */
    uint32_t OnPost(uint32_t) noexcept
    {
        return 0;
    }
};

/**
 * @brief One send-jetty pick result handed to the post paths
 *
 * The main pick always carries a jetty; the candidate pick carries null when the ctx owns a
 * single usable send jetty, so the caller knows there is no fallback to retry on.
 */
struct UrmaSendJettyPick {
    UrmaJettyPtr jetty;
    /* 1 when the post on this jetty must carry a local completion (per-jetty post cadence) */
    uint32_t complete_enable = 0;
};

template <typename SlotType>
struct UrmaJettySlotBucketBase {
    UrmaContextPtr ctx;
    std::vector<SlotType> slots;
    /* send slots usable by data posts: [0, data_slot_count); [data_slot_count, slots.size()) is
     * reserved for ctrl-only posts when the pool isolates the ctrl channel. Always kept equal to
     * slots.size() unless a ctrl slot is reserved, so ctrl and data share the full range. */
    uint32_t data_slot_count = 0;
    /* round-robin counters, written only via atomic_ref on the data path (see atomic_ref rules);*/
    uint32_t slot_index = 0;
};

struct UrmaSendJettySlotBucket : UrmaJettySlotBucketBase<UrmaSendJettySlot> {
    /* only used for isolated ctrl channel */
    uint32_t ctrl_slot_index = 0;

    uint32_t *CtrlSlotIndex() noexcept
    {
        return &ctrl_slot_index;
    }
};

struct UrmaRecvJettySlotBucket : UrmaJettySlotBucketBase<UrmaRecvJettySlot> {
    /* recv buckets carry no reserved ctrl slot and are never picked with is_ctrl */
    uint32_t *CtrlSlotIndex() noexcept
    {
        return nullptr;
    }
};

class UrmaJettySlotBuckets {
public:
    Result Init(const std::vector<UrmaContextPtr> &ctxs,
                const std::vector<std::vector<UrmaJettyPtr>> &send_jetties_per_ctx,
                const std::vector<std::vector<UrmaJettyPtr>> &recv_jetties_per_ctx, bool isolate_ctrl) noexcept;

    void UnInit() noexcept;

    Result PickRecvJettySlot(const UrmaContextPtr &context, UrmaRecvJettySlot *recv_jetty_slot) noexcept;

    /* Picks a send slot and counts the post on it; every complete_period-th post on the picked
     * jetty sets the out slot's complete_enable to 1. complete_period must be non-zero.
     * candidate_slot, when given, receives the next slot in the same round-robin range as the
     * fallback post target; its jetty is null when the range holds a single usable slot. */
    Result PickSendJettySlot(const UrmaContextPtr &context, bool is_ctrl, uint32_t complete_period,
                             UrmaSendJettySlot *send_jetty_slot, UrmaSendJettySlot *candidate_slot = nullptr) noexcept;

    const std::vector<UrmaSendJettySlotBucket> &SendBuckets() const noexcept
    {
        return send_jetty_slot_buckets_;
    }

    const std::vector<UrmaRecvJettySlotBucket> &RecvBuckets() const noexcept
    {
        return recv_jetty_slot_buckets_;
    }

private:
    std::vector<UrmaSendJettySlotBucket> send_jetty_slot_buckets_;
    std::vector<UrmaRecvJettySlotBucket> recv_jetty_slot_buckets_;
};

/**
 * @brief One resolved target jetty together with its resolution identity
 */
struct UrmaTargetJetty {
    UrmaContextPtr ctx;
    urma_target_jetty_t *jetty{nullptr};
    urma_jetty_id_t peer_jetty_id{}; /* raw jetty id of the peer the target was resolved for */
    uint32_t peer_token = 0;         /* jfr token of the peer the target was resolved for */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_URMA_JETTY_SHARED_TYPES_H

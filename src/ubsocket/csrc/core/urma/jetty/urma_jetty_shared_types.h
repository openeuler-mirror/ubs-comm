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
#include <thread>
#include <vector>
#include "common/ubsocket_defines.h"
#include "core/urma/urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

/* Transient atomic view over a plain object */
template <typename T>
class atomic_ref {
    std::atomic<T> *ref_;

public:
    explicit atomic_ref(T &obj) : ref_(reinterpret_cast<std::atomic<T> *>(&obj)) {}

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

    T fetch_sub(T val, std::memory_order order = std::memory_order_seq_cst) noexcept
    {
        return ref_->fetch_sub(val, order);
    }

    T exchange(T val, std::memory_order order = std::memory_order_seq_cst) noexcept
    {
        return ref_->exchange(val, order);
    }

    bool compare_exchange_strong(T &expected, T desired, std::memory_order success = std::memory_order_seq_cst,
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

/* Stateless hash pick: golden-ratio multiply + xorshift mix over the connection's local socket
 * fd, then Lemire fast-range onto [0, range). The range reduction is a widening multiply plus a
 * shift — no division and no atomic counter anywhere on the pick path. Sequential fd values
 * spread well over arbitrary ranges (low-discrepancy), and the same fd always lands on the same
 * slot, pinning one connection onto one physical jetty so a misbehaving connection cannot walk
 * every jetty of the pool. */
inline uint32_t HashSlotIndex(uint32_t key, uint32_t range) noexcept
{
    uint32_t hash = key * 0x9E3779B9U;
    hash ^= hash >> 16;
    /* (hash * range) >> 32 is uniform over [0, range) with a sub-1-slot bias, no modulo needed */
    return static_cast<uint32_t>((static_cast<uint64_t>(hash) * range) >> 32);
}

enum class JettyHealthState : uint8_t {
    HEALTHY = 0,
    RECOVERING,
    RETIRED
};

struct HousekeepingEvent {
    /* Owning ctx of the jfc the CQE was polled from */
    UrmaContextPtr ctx;
    /* fd of the socket that reported the fault */
    uint32_t fd;
    /* cr.local_id from the error CQE */
    uint32_t jetty_id;
    int32_t cr_status;
    urma_cr_flag_t cr_flag;
};

class SlotState {
public:
    SlotState() noexcept : state_(static_cast<uint32_t>(JettyHealthState::HEALTHY)), post_wr_count_(0U) {}

    /* hot path: relaxed shared read, no RMW, no barrier */
    bool IsHealthy() noexcept
    {
        return atomic_ref<uint32_t>(state_).load(std::memory_order_relaxed) ==
               static_cast<uint32_t>(JettyHealthState::HEALTHY);
    }

    JettyHealthState LoadState() noexcept
    {
        return static_cast<JettyHealthState>(atomic_ref<uint32_t>(state_).load(std::memory_order_acquire));
    }

    uint64_t LoadPostCount() noexcept
    {
        return atomic_ref<uint64_t>(post_wr_count_).load(std::memory_order_relaxed);
    }

    /* cold path (keeper only): publish a new health state */
    JettyHealthState ExchangeState(JettyHealthState state) noexcept
    {
        return static_cast<JettyHealthState>(
            atomic_ref<uint32_t>(state_).exchange(static_cast<uint32_t>(state), std::memory_order_acq_rel));
    }

    /* hot path: one relaxed fetch_add + modulo; returns 1 when this post must set
     * complete_enable. period is frozen at pool Init and non-zero; fetch_add returns the old
     * count, so old % period == 0 means every period-th post carries a local CQE. */
    uint32_t OnPost(uint32_t period) noexcept
    {
        uint64_t count = atomic_ref<uint64_t>(post_wr_count_).fetch_add(1U, std::memory_order_relaxed);
        return count % period == 0U ? 1U : 0U;
    }

    void ResetPostCount() noexcept
    {
        atomic_ref<uint64_t>(post_wr_count_).store(0U, std::memory_order_relaxed);
    }

private:
    uint32_t state_;         /* hot: relaxed read by every post, cold exchange by the keeper */
    uint64_t post_wr_count_; /* hot: relaxed RMW per post, monotonic (compiler pads to 8B) */
};

struct UrmaJettySlotBase {
    UrmaJettyPtr jetty;
    uint32_t bucket_index;
    /* global index among all recv jetties of the same role; data slots use it as the jfr_index
     * stamped into ReceiverCRContext so the receive path can locate the owning jfr */
    uint32_t global_index = 0;
    SlotState state;
};

/* One full line per send slot: jetty / state_ / post_wr_count_ are all read or written on every
 * post and thus share one line (one fetch); the 64-byte stride prevents a neighbour's counter from
 * landing on that same line. Keeper-only fields sit in the tail of the line and are cold. */
struct alignas(CACHE_LINE_ALIGNMENT) UrmaSendJettySlot : UrmaJettySlotBase {
    bool tx_flush_done = false;
    uint64_t recovery_deadline = 0;
    uint8_t rebuild_attempts = 0;
};

static_assert(sizeof(UrmaSendJettySlot) == CACHE_LINE_ALIGNMENT, "A send slot must occupy exactly one cache line");

struct UrmaRecvJettySlot : UrmaJettySlotBase {};

/**
 * The data/ctrl send slots one connection lands on, resolved once per acquire. ctrl == data
 * unless the pool isolates the ctrl channel, where the ctrl slot comes from the ctx's dedicated
 * ctrl send bucket (same count and hash pick as the data bucket).
 */
struct UrmaSendJettySlots {
    UrmaSendJettySlot *data = nullptr;
    UrmaSendJettySlot *ctrl = nullptr;
};

template <typename SlotType>
struct UrmaJettySlotBucketBase {
    UrmaContextPtr ctx;
    std::vector<SlotType> slots;
    /* round-robin counter for recv picks (one per bind), written only via atomic_ref on the data
     * path (see atomic_ref rules); send picks are stateless (local-fd hash) and never touch it */
    uint32_t slot_index = 0;
};

struct UrmaSendJettySlotBucket : UrmaJettySlotBucketBase<UrmaSendJettySlot> {};

struct UrmaRecvJettySlotBucket : UrmaJettySlotBucketBase<UrmaRecvJettySlot> {};

class UrmaJettySlotBuckets {
public:
    Result Init(const std::vector<UrmaContextPtr> &ctxs,
                const std::vector<std::vector<UrmaJettyPtr>> &send_jetties_per_ctx,
                const std::vector<std::vector<UrmaJettyPtr>> &ctrl_send_jetties_per_ctx,
                const std::vector<std::vector<UrmaJettyPtr>> &recv_jetties_per_ctx,
                const std::vector<std::vector<UrmaJettyPtr>> &ctrl_recv_jetties_per_ctx, bool isolate_ctrl) noexcept;

    void UnInit() noexcept;

    Result PickRecvJettySlot(const UrmaContextPtr &context, UrmaRecvJettySlot *recv_jetty_slot) noexcept;

    Result PickCtrlRecvJettySlot(const UrmaContextPtr &context, UrmaRecvJettySlot *recv_jetty_slot) noexcept;

    /* Resolve a data recv slot by its global jfr index (ReceiverCRContext.jfr_index). */
    Result ResolveRecvJettySlot(uint32_t jfr_index, UrmaRecvJettySlot *recv_jetty_slot) noexcept;

    /**
     * @brief Resolve the send jetty slots one connection lands on within its ctx's send buckets
     *
     * @param bucket_index [in] index of the ctx's send bucket, as returned by the recv pick
     * @param local_fd     [in] the connection's local socket fd, hashed into the bucket's pick range
     * @param slots        [out] data/ctrl slots the connection lands on
     *
     * @return UBS_OK if resolved, UBS_ERROR if a bucket is empty, UBS_INVALID_PARAM if the
     * bucket index is out of range
     */
    Result ResolveSendJetty(uint32_t bucket_index, uint32_t local_fd, UrmaSendJettySlots *slots) noexcept;

    std::vector<UrmaSendJettySlotBucket> &SendBuckets() noexcept
    {
        return send_jetty_slot_buckets_;
    }

    std::vector<UrmaSendJettySlotBucket> &CtrlSendBuckets() noexcept
    {
        return ctrl_send_jetty_slot_buckets_;
    }

    const std::vector<UrmaSendJettySlotBucket> &CtrlSendBuckets() const noexcept
    {
        return ctrl_send_jetty_slot_buckets_;
    }

    std::vector<UrmaRecvJettySlotBucket> &RecvBuckets() noexcept
    {
        return recv_jetty_slot_buckets_;
    }

    const std::vector<UrmaRecvJettySlotBucket> &CtrlRecvBuckets() const noexcept
    {
        return ctrl_recv_jetty_slot_buckets_;
    }

private:
    std::vector<UrmaSendJettySlotBucket> send_jetty_slot_buckets_;
    std::vector<UrmaSendJettySlotBucket> ctrl_send_jetty_slot_buckets_;
    std::vector<UrmaRecvJettySlotBucket> recv_jetty_slot_buckets_;
    std::vector<UrmaRecvJettySlotBucket> ctrl_recv_jetty_slot_buckets_;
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

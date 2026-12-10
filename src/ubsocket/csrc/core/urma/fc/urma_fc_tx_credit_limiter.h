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
#ifndef UBS_COMM_URMA_FC_TX_CREDIT_LIMITER_H
#define UBS_COMM_URMA_FC_TX_CREDIT_LIMITER_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "common/ubsocket_leaky_singleton.h"
#include "urma_fc_common.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Process-level byte budget for in-flight READ payload this process has promised to its peers.
 *
 * One source may serve N receivers; each receiver pulls data with RDMA READ bounded only by its
 * own credit pool, so the source's outstanding READ bytes grow ~N-fold and the receivers cannot
 * see each other. This gate bounds the aggregate: each PRE_WRITE / PRE_WRITE_COMPOSE charges the
 * payload bytes the peer will READ (LARGE = all iov bytes, COMPOSE = pointer-slice bytes), and
 * the ack/teardown returns exactly that (sum of the slot's block_ref lengths).
 *
 * Oversize rule: a single message larger than the whole window would otherwise never be admitted.
 * When the pool is empty and the request exceeds the limit, it is granted in full (bounded
 * overshoot); once anything is in flight the normal limit applies again. Under sustained fan-in
 * traffic from other peers the pool may rarely be empty, so an oversize message waits until the
 * outstanding bytes drain; per-peer shares (phase 2) are the intended bound for that case.
 *
 * Waiters register per socket with an epoch (the transport wakes a socket, not a thread): every
 * ParkSocket hands a fresh epoch to its caller and UnparkSocketIfEpoch only removes the entry
 * when that epoch is unchanged, so a stale unpark cannot remove a newer registration.
 *
 * One registration per socket, embedded in the socket (UrmaTxCreditWaiter) and linked into a strict
 * FIFO queue while registered (O(1) link/unlink, no allocation). Releases wake from the head; the
 * first demand that does not fit parks everyone behind it for that round, and a woken registration
 * keeps its position until its writer answers. Queue access is under mutex_; notify runs unlocked
 * and nothing touches a registration after that unlock: a failed notify is not retried, the
 * registration stays woken and leaves the queue when its socket unregisters it.
 */
class UrmaFcTxCreditLimiter
    : public FcLimiter
    , public LeakySingleton<UrmaFcTxCreditLimiter> {
public:
    /* Notify a socket that budget may be available; the hook validates (fd, sockGeneration) and a
     * non-zero return means the notification failed: the registration stays woken and is counted as
     * a dropped wake (its socket may be gone by then, so the limiter does not touch it again). */
    using NotifyFn = std::function<int(int fd, uint64_t sockGeneration)>;

    static UrmaFcTxCreditLimiter &Instance() noexcept;

    /* startup-only; afterwards limit_bytes_/notify_ are read-only. Not noexcept: the hook copy may allocate. */
    void Init(bool enabled, uint64_t limitBytes, NotifyFn notify);

    /* Grant exactly wantBytes or 0 (all-or-nothing at descriptor granularity). wantBytes == 0
     * returns 0 without a deny (byte-free plans short-circuit). Grants everything while
     * disabled/inactive; a request larger than the limit is fully granted when the pool is empty
     * (oversize pass-through). */
    uint64_t AcquireCredit(uint64_t wantBytes) noexcept;

    /* Return bytes (ack: that message's payload; teardown: socket total) and wake waiters.
     * Returns the actual amount freed (clamped on underflow). fromReclaim=true suppresses
     * the underflow error log: idle reclaim releases park demand (never acquired from the
     * pool), so underflow is expected and not a bug. */
    uint64_t ReleaseCredit(uint64_t bytes, bool fromReclaim = false) noexcept;

    /* Racy hint for Writable(): used_bytes_ + wantBytes <= limit_bytes_ (or empty oversize). */
    bool CanAcquire(uint64_t wantBytes = 1) const noexcept;

    /* Register the socket that owns waiter as waiting for wantBytes; returns the park epoch (0 =
     * the gate is closed). heldParkTime is the parkTime the caller holds from its earlier park (0 =
     * none): the same value means a lost race and keeps the queue position; none means a new demand,
     * which joins at the tail. parkTimeOut receives this registration's parkTime. */
    uint64_t ParkSocket(UrmaTxCreditWaiter &waiter, int fd, uint64_t sockGeneration, uint64_t wantBytes,
                        uint64_t heldParkTime = 0, uint64_t *parkTimeOut = nullptr) noexcept;

    /* Remove the registration only if it still belongs to this park epoch. */
    void UnparkSocketIfEpoch(UrmaTxCreditWaiter &waiter, uint64_t epoch) noexcept;

    /* Removes the socket's registration whatever its park epoch or state: for a writer admitted
     * without parking, and for the close path - the node lives in the socket, so it must leave the
     * queue before the socket's memory goes away. */
    void UnparkSocket(UrmaTxCreditWaiter &waiter) noexcept;

    bool HasWaiters() const noexcept
    {
        return waiting_.load(std::memory_order_acquire) != 0;
    }

    /* KPI export switch (UBS_FC_STAT_ENABLE): turns the park-duration/repeat accounting on and
     * lets OutputKpiJson publish this gate's counters. Off (default) the data plane pays nothing
     * and the exported ubsStatFcTx* fields are forced to zero. Mirrors the RX limiter. */
    void SetStatEnabled(bool enabled) noexcept
    {
        statEnabled_ = enabled;
    }

    bool StatEnabled() const noexcept
    {
        return statEnabled_;
    }

    /* KPI getters, all relaxed reads of event counters maintained by the gate itself. */
    uint64_t ParkCount() const noexcept
    {
        return parks_.load(std::memory_order_relaxed);
    }

    /* Parks that landed on an fd whose previous entry was still present (re-park without a
     * wake in between - the demand-matched wake never delivered a usable grant). */
    uint64_t RepeatParkCount() const noexcept
    {
        return repeatParkCount_.load(std::memory_order_relaxed);
    }

    /* Parked-until-wake duration extremes; parks ended by close/teardown are not counted
     * (same rule as the RX limiter's teardown-terminated parks). */
    uint64_t MaxParkDurationNs() const noexcept
    {
        return maxParkDurationNs_.load(std::memory_order_relaxed);
    }

    uint64_t TotalParkDurationNs() const noexcept
    {
        return totalParkDurationNs_.load(std::memory_order_relaxed);
    }

    uint64_t WaitingCount() const noexcept
    {
        return waiting_.load(std::memory_order_relaxed);
    }

    uint64_t WakeCount() const noexcept
    {
        return wakes_.load(std::memory_order_relaxed);
    }

    uint64_t DenyCount() const noexcept
    {
        return deny_.load(std::memory_order_relaxed);
    }

    uint64_t GateSkipCount() const noexcept
    {
        return gate_skip_.load(std::memory_order_relaxed);
    }

    uint64_t MatchMissCount() const noexcept
    {
        return match_miss_.load(std::memory_order_relaxed);
    }

    /* Woken registrations whose writer lost the race for the freed bytes and parked again. */
    uint64_t WakeLostRaceCount() const noexcept
    {
        return wakeLostRaceCount_.load(std::memory_order_relaxed);
    }

    /* Woken registrations whose notification failed: the limiter never retries them. */
    uint64_t WakeDroppedCount() const noexcept
    {
        return wakeDroppedCount_.load(std::memory_order_relaxed);
    }

    uint64_t OversizeGrantCount() const noexcept
    {
        return oversize_grant_.load(std::memory_order_relaxed);
    }

    /* Pre-borrow shard (UBS_FC_TX_CREDIT_SHARD_CHUNK): a writer borrows a chunk from the pool
     * into its own atomic account and spends admissions with a conditional CAS on that
     * private line; acks go through the poller release shard (SetReleaseFoldThreshold) and
     * the park path runs the two-tier ShardReclaimAll. Default 512KB; 0=disabled. */
    void SetShardChunkBytes(uint64_t chunkBytes) noexcept
    {
        chunkBytes_ = chunkBytes;
    }

    uint64_t ShardChunkBytes() const noexcept
    {
        return chunkBytes_;
    }

    bool ShardEnabled() const noexcept
    {
        return chunkBytes_ != 0;
    }

    /* Poller release shard (fold threshold 64KB): ack threads accumulate on a private cache
     * line and fold once into the pool, matching wake included, past the threshold; removing
     * the global-line CAS from every ack. 0 = fold every call (the plain-pool baseline). */
    void SetReleaseFoldThreshold(uint64_t thresholdBytes) noexcept
    {
        releaseFoldThreshold_ = thresholdBytes;
    }

    uint64_t ReleaseFoldThreshold() const noexcept
    {
        return releaseFoldThreshold_;
    }

    bool ReleaseShardEnabled() const noexcept
    {
        return releaseFoldThreshold_ != 0;
    }

    /* Drain every release shard back into the pool (two-tier reclaim, tier-1: ack residuals
     * held by other poller threads are invisible to the pool until this runs; the acquire
     * slow path and the park-retry reclaim both need the exact pool view). */
    void DrainAllReleaseShards() noexcept;

    uint64_t ReleaseFoldCount() const noexcept
    {
        return releaseFoldCount_.load(std::memory_order_relaxed);
    }

    /* Sum of all release-shard balances right now (relaxed reads; KPI only, never gates). */
    uint64_t ReleaseShardResidual() const noexcept;

    /* Ack-side release (poller/CQE thread): fetch_add this thread's release shard (private
     * cache line, zero global-line traffic); crossing releaseFoldThreshold_ folds once into
     * the pool with the matching wake. Threshold 0 folds every call (= the plain pool
     * release baseline, the rollback switch). fromReclaim suppresses underflow error log
     * when the release follows a ledger consume (reclaim previously released to pool). */
    void ReleaseCreditEx(uint64_t bytes, bool fromReclaim = false) noexcept;

    /* Drain every writer account back into the pool (park-retry path). */
    void ShardReclaimAll() noexcept;

    /* Single-writer guard for inline idle reclaim with rate-limiting: only one denier
     * at a time runs the scan, and only if minIntervalNs has elapsed since the last
     * attempt. Prevents deny storms from hammering the wait queue lock on every message
     * when no socket can possibly be idle yet. Must be paired with EndReclaimIdle(). */
    bool BeginReclaimIdle(uint64_t minIntervalNs) noexcept;

    void EndReclaimIdle() noexcept
    {
        reclaim_in_progress_.store(false, std::memory_order_release);
    }

    void IncIdleReclaimCount() noexcept
    {
        idleReclaimCount_.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t IdleReclaimCount() const noexcept
    {
        return idleReclaimCount_.load(std::memory_order_relaxed);
    }

    /* Collect (fd, sockGeneration, wantBytes) for parked waiters whose park duration
     * exceeds timeoutNs. Called by idle reclaim under BeginReclaimIdle. */
    void CollectIdleWaiters(uint64_t timeoutNs, std::vector<std::tuple<int, uint64_t, uint64_t>> &out) noexcept;

    /* Age of the oldest queued registration right now (0 when nobody waits); takes mutex_, KPI only. */
    uint64_t OldestWaitNs() const noexcept;

    /* Logs the oldest queued registration once per second while it has waited past kStuckWaitNs. */
    void ReportStuckWaiters(uint64_t nowNs) noexcept;

    uint64_t StuckReportCount() const noexcept
    {
        return stuckReportCount_.load(std::memory_order_relaxed);
    }

    /* Calling thread's account slot; -1 when the thread has no account. */
    int CurrentAccountSlot() const noexcept;

    uint64_t BorrowCount() const noexcept
    {
        return borrowCount_.load(std::memory_order_relaxed);
    }

    uint64_t FoldBackCount() const noexcept
    {
        return foldBackCount_.load(std::memory_order_relaxed);
    }

    uint64_t ReclaimCount() const noexcept
    {
        return reclaimCount_.load(std::memory_order_relaxed);
    }

    uint64_t OutstandingBytes() const noexcept
    {
        return used_bytes_.load(std::memory_order_relaxed);
    }

    /* teardown closes the gate: no further release/wake-up walks the wait table. */
    void Deactivate() noexcept;

private:
    /* Oldest queued wait that trips the liveness report, and the report's rate limit. */
    static constexpr uint64_t kStuckWaitNs = 1000ULL * 1000 * 1000;
    static constexpr uint64_t kStuckWaitReportIntervalNs = 1000ULL * 1000 * 1000;

    /* One wake-up handed to the notify loop outside the lock. No default member initializers:
     * C++11 aggregates cannot have them. */
    struct WakeTarget {
        int fd;
        uint64_t sockGeneration;
    };

    UrmaFcTxCreditLimiter() = default;
    friend class LeakySingleton<UrmaFcTxCreditLimiter>;

    /* KPI: fold one completed park (woken by a matched release, or self-rescued by the parker's
     * own re-check) into the max/total duration pair. Caller holds mutex_; no-op when the switch
     * is off, so the data plane pays nothing while UBS_FC_STAT_ENABLE=false. */
    void ReportParkResumedLocked(uint64_t parkedNs) noexcept;

    /* Global pool admission (seq_cst Dekker loop with the oversize pass-through and the deny
     * accounting): the shared tail of every acquire path. Returns true when wantBytes left the
     * pool (caller must count them into its own ledger). */
    bool PoolAcquireExact(uint64_t wantBytes) noexcept;
    /* Conditional account spend; false when the balance is short (reclaimed concurrently). */
    static bool AccountTake(uint32_t slot, uint64_t want) noexcept;

    /* Walk the queue from the head and mark every queued registration as woken while its demand still
     * fits in available (strict FIFO: the first one that does not fit ends the round). A registration
     * that is already woken is stepped over. An oversize waiter is woken only when nothing else was
     * woken and the pool is empty. Callers invoke notify outside the lock. */
    void TakeMatchingWaitersLocked(uint64_t available, uint64_t usedBytes, std::vector<WakeTarget> &targets) noexcept;

    /* Locked helpers for the queue; RemoveLocked also returns the node to "not registered". */
    void UnlinkAllLocked() noexcept;
    void UnlinkLocked(UrmaTxCreditWaiter &waiter) noexcept;
    void LinkTailLocked(UrmaTxCreditWaiter &waiter) noexcept;
    void RemoveLocked(UrmaTxCreditWaiter &waiter) noexcept;
    void PublishQueuedLocked() noexcept;

    /* Hot counters sit on separate cache lines from mutex_/the wait queue to keep the acquire CAS
     * off the slow-path line. enabled_/active_ come from FcLimiter. */
    uint64_t limit_bytes_{0};
    alignas(64) std::atomic<uint64_t> used_bytes_{0};
    alignas(64) std::atomic<uint32_t> waiting_{0};
    NotifyFn notify_{};
    alignas(64) mutable std::mutex mutex_; /* mutable: OldestWaitNs() reads under it */
    /* Strict FIFO of the registered UrmaTxCreditWaiter nodes (one per socket, embedded in it): every
     * mutation O(1), no allocation. Guarded by mutex_; queued_ counts the nodes with queued set. */
    UrmaTxCreditWaiter *head_{nullptr};
    UrmaTxCreditWaiter *tail_{nullptr};
    uint32_t queued_{0};
    /* Global monotonic park epoch (never reused) rules out ABA on a re-parked socket. */
    uint64_t next_park_epoch_{0};
    /* Smallest recorded demand (0 while an oversize waiter is parked). Erasures only ever raise
     * the true minimum, so a stale low value is safe: it makes Release take the lock needlessly
     * but never skips a wake-up. Lets saturation-time acks (available below every demand) exit
     * without touching the global mutex. */
    std::atomic<uint64_t> min_want_{UINT64_MAX};
    std::atomic<uint64_t> deny_{0};
    std::atomic<uint64_t> parks_{0};
    std::atomic<uint64_t> wakes_{0};
    std::atomic<uint64_t> wake_lost_{0};
    std::atomic<uint64_t> wakeLostRaceCount_{0};
    std::atomic<uint64_t> wakeDroppedCount_{0};
    std::atomic<uint64_t> underflow_{0};
    /* KPI accounting (UBS_FC_STAT_ENABLE): every counter is gated - zero data-plane cost
     * while the switch is off. Gate members come from FcLimiter (enabled_/active_). */
    bool statEnabled_{false};
    std::atomic<uint64_t> repeatParkCount_{0};
    std::atomic<uint64_t> maxParkDurationNs_{0};
    std::atomic<uint64_t> totalParkDurationNs_{0};
    /* Pre-borrow shard: chunk config + borrow/fold-back/reclaim counters (stat-gated event
     * counters; dark unless UBS_FC_STAT_ENABLE turned the collection on). The account slot
     * registry lives in the cpp anonymous namespace. */
    uint64_t chunkBytes_{0};
    std::atomic<uint64_t> borrowCount_{0};
    std::atomic<uint64_t> foldBackCount_{0};
    std::atomic<uint64_t> reclaimCount_{0};
    /* Poller release shard: fold threshold + fold counters (stat-gated event counters; dark
     * unless UBS_FC_STAT_ENABLE turned the collection on). The shard balance registry lives
     * in the cpp anonymous namespace (per-CQE-thread atomic slots, g_releaseShards). */
    uint64_t releaseFoldThreshold_{0};
    std::atomic<uint64_t> releaseFoldCount_{0};
    std::atomic<uint64_t> releaseFoldBytes_{0};

    /* Idle credit reclaim: single-writer guard (CAS) so concurrent deniers skip the scan. */
    alignas(64) std::atomic<bool> reclaim_in_progress_{false};
    std::atomic<uint64_t> last_reclaim_ns_{0};
    std::atomic<uint64_t> idleReclaimCount_{0};

    /* Liveness report of the deny-path scan: at most one line per second. */
    std::atomic<uint64_t> lastStuckReportNs_{0};
    std::atomic<uint64_t> stuckReportCount_{0};

    /* Observation-only, benign races (lost samples) are acceptable: they never gate behaviour. */
    std::atomic<uint64_t> peak_used_{0};
    std::atomic<uint64_t> oversize_grant_{0};
    /* Saturation fast path, stat-gated; keep it off the counters line above: a multi-TX
     * deployment would otherwise ping-pong that line on every short release. */
    alignas(64) std::atomic<uint64_t> gate_skip_{0}; /* releases skipped by the demand lower bound */
    std::atomic<uint64_t> match_miss_{0};            /* releases that scanned the table but woke nobody */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_CREDIT_LIMITER_H

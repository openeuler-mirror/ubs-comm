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
#include <map>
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
 * Waiters register per fd with an epoch (the transport wakes a socket, not a thread): ParkSocket
 * advances the epoch, UnparkSocketIfEpoch only removes the entry if unchanged, so a concurrent
 * re-park on the same fd is not lost. The epoch plays the same role as the RX side's wake_pending:
 * per-entry freshness so a stale wake can never match a newer registration. Wait table access is
 * under mutex_; notify runs unlocked.
 */
class UrmaFcTxCreditLimiter
    : public FcLimiter
    , public LeakySingleton<UrmaFcTxCreditLimiter> {
public:
    /* Notify a socket that budget may be available; the hook validates (fd, sockGeneration) and a
     * non-zero return means the notification failed: the entry is put back with its original epoch
     * and demand so a later release retries it. */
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

    /* Register the socket as waiting for wantBytes; returns an advancing epoch (0 = not
     * registered). A re-park on the same fd overwrites the demand and advances the epoch. */
    uint64_t ParkSocket(int fd, uint64_t sockGeneration, uint64_t wantBytes) noexcept;

    /* Remove the registration only if it still belongs to this park epoch. */
    void UnparkSocketIfEpoch(int fd, uint64_t sockGeneration, uint64_t epoch) noexcept;

    /* Unconditional removal; used when the socket closes. */
    void UnparkSocket(int fd, uint64_t sockGeneration) noexcept;

    /* Close-path removal that ignores the generation: the fd is dying, so ANY entry left on it
     * is stale - either this socket's own park or an older-generation orphan left behind by a
     * notify-failure reinsert that raced the close (review B3-04). Never touches other fds. */
    void UnparkSocketAny(int fd) noexcept;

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
     * attempt. Prevents deny storms from hammering the waiters_ lock on every message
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
    struct Waiter {
        uint64_t sockGeneration{0};
        uint64_t epoch{0};
        uint64_t wantBytes{0};  /* demand of the parked batch; drives inclusive wake matching */
        uint64_t parkedAtNs{0}; /* KPI: park start stamp, valid while statEnabled_ */
    };

    /* A waiter taken out of the table, carrying its epoch and demand so a failed notify can put it
     * back unchanged. No default member initializers: C++11 aggregates cannot have them. */
    struct WakeTarget {
        int fd;
        uint64_t sockGeneration;
        uint64_t epoch;
        uint64_t wantBytes;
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

    /* Select and erase the waiters whose demand still fits in available (round-robin, at most one
     * full scan); an oversize waiter is only woken when nothing else matched and the pool is empty.
     * Callers invoke notify outside the lock. usedBytes is the pool state re-read under the lock
     * and decides whether an oversize waiter may run. */
    void TakeMatchingWaitersLocked(uint64_t available, uint64_t usedBytes, std::vector<WakeTarget> &targets) noexcept;

    /* Hot counters sit on separate cache lines from mutex_/waiters_ to keep the acquire CAS off
     * the slow-path line. enabled_/active_ come from FcLimiter. */
    uint64_t limit_bytes_{0};
    alignas(64) std::atomic<uint64_t> used_bytes_{0};
    alignas(64) std::atomic<uint32_t> waiting_{0};
    NotifyFn notify_{};
    alignas(64) std::mutex mutex_;
    /* Ordered by fd so the round-robin scan and the greedy packing are deterministic; lookups are
     * only on the slow path (park/release) and the table is bounded by the socket count. */
    std::map<int, Waiter> waiters_;
    /* Global monotonic epoch (never reused) rules out ABA on a re-parked fd. */
    uint64_t next_epoch_{0};
    int next_waiter_fd_{-1}; /* round-robin resume point, -1 means start from begin() */
    /* Smallest recorded demand (0 while an oversize waiter is parked). Erasures only ever raise
     * the true minimum, so a stale low value is safe: it makes Release take the lock needlessly
     * but never skips a wake-up. Lets saturation-time acks (available below every demand) exit
     * without touching the global mutex. */
    std::atomic<uint64_t> min_want_{UINT64_MAX};
    std::atomic<uint64_t> deny_{0};
    std::atomic<uint64_t> parks_{0};
    std::atomic<uint64_t> wakes_{0};
    std::atomic<uint64_t> wake_lost_{0};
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

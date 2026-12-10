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
#include "urma_fc_tx_credit_limiter.h"

#include <chrono>
#include <utility>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_logger.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* Pre-borrow shard account registry: one atomic byte balance per concurrent writer thread,
 * racing the cross-thread exchange(0) of the park reclaim. 64 slots cover every live writer;
 * an exhausted slot index degrades that thread to the plain global path for good. Threads
 * are long-lived and slots are never reused; Init zeroes all balances. */
constexpr uint32_t kMaxFcAccounts = 64;
constexpr uint32_t kNoFcAccount = 0xFFFFFFFFu;
alignas(64) std::atomic<uint64_t> g_fcAccounts[kMaxFcAccounts];
std::atomic<uint32_t> g_fcAccountNext{0};
thread_local uint32_t t_fcAccountSlot = kNoFcAccount;

uint32_t FcAccountSlot() noexcept
{
    uint32_t slot = t_fcAccountSlot;
    if (UNLIKELY(slot > kMaxFcAccounts)) {
        slot = g_fcAccountNext.fetch_add(1U, std::memory_order_relaxed);
        t_fcAccountSlot = (slot < kMaxFcAccounts) ? slot : kMaxFcAccounts;
    }
    return slot;
}

/* Poller release shard registry: one atomic balance per CQE thread. Ack threads only
 * fetch_add their own slot (private cache line) and the holder folds past the threshold via
 * exchange(0); the two-tier reclaim (acquire slow path, park reclaim, gate close) drains
 * every slot from any thread - that is what makes other threads' residuals visible to the
 * pool. 32 slots, never reused; an exhausted slot index degrades to the plain pool release. */
constexpr uint32_t kMaxFcReleaseShards = 32;
alignas(64) std::atomic<uint64_t> g_releaseShards[kMaxFcReleaseShards];
std::atomic<uint32_t> g_releaseShardNext{0};
thread_local uint32_t t_releaseShardSlot = kNoFcAccount;

uint32_t ReleaseShardSlot() noexcept
{
    uint32_t slot = t_releaseShardSlot;
    if (UNLIKELY(slot > kMaxFcReleaseShards)) {
        slot = g_releaseShardNext.fetch_add(1U, std::memory_order_relaxed);
        t_releaseShardSlot = (slot < kMaxFcReleaseShards) ? slot : kMaxFcReleaseShards;
    }
    return slot;
}

/* KPI park clock: steady monotonic, self-contained (max/total are never compared against other
 * clocks). Read only while statEnabled_, so the default data plane never pays for it. */
uint64_t StatNowNs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
} // namespace

/* Conditional account spend: if ShardReclaimAll's exchange(0) drains the balance first,
 * return false and the caller falls back to the global path (safe, no ledger loss). */
bool UrmaFcTxCreditLimiter::AccountTake(uint32_t slot, uint64_t want) noexcept
{
    uint64_t bal = g_fcAccounts[slot].load(std::memory_order_relaxed);
    for (;;) {
        if (bal < want) {
            return false;
        }
        if (g_fcAccounts[slot].compare_exchange_weak(bal, bal - want, std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {
            return true;
        }
    }
}

UrmaFcTxCreditLimiter &UrmaFcTxCreditLimiter::Instance() noexcept
{
    return LeakySingleton<UrmaFcTxCreditLimiter>::Instance();
}

void UrmaFcTxCreditLimiter::Init(bool enabled, uint64_t limitBytes, NotifyFn notify)
{
    limit_bytes_ = limitBytes;
    used_bytes_.store(0, std::memory_order_relaxed);
    notify_ = std::move(notify);
    /* limit == 0 means unlimited: normalize to disabled so it cannot become a permanent deny. */
    OpenGate(enabled && (limitBytes != 0));

    deny_.store(0, std::memory_order_relaxed);
    parks_.store(0, std::memory_order_relaxed);
    wakes_.store(0, std::memory_order_relaxed);
    wake_lost_.store(0, std::memory_order_relaxed);
    underflow_.store(0, std::memory_order_relaxed);
    peak_used_.store(0, std::memory_order_relaxed);
    oversize_grant_.store(0, std::memory_order_relaxed);
    gate_skip_.store(0, std::memory_order_relaxed);
    match_miss_.store(0, std::memory_order_relaxed);
    min_want_.store(UINT64_MAX, std::memory_order_relaxed);
    borrowCount_.store(0, std::memory_order_relaxed);
    foldBackCount_.store(0, std::memory_order_relaxed);
    reclaimCount_.store(0, std::memory_order_relaxed);
    releaseFoldCount_.store(0, std::memory_order_relaxed);
    releaseFoldBytes_.store(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kMaxFcAccounts; ++i) {
        g_fcAccounts[i].store(0, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < kMaxFcReleaseShards; ++i) {
        g_releaseShards[i].store(0, std::memory_order_relaxed);
    }
    /* Slot allocators are never reset: monotonic allocation rules out slot reuse. */

    wakeLostRaceCount_.store(0, std::memory_order_relaxed);
    wakeDroppedCount_.store(0, std::memory_order_relaxed);
    lastStuckReportNs_.store(0, std::memory_order_relaxed);
    stuckReportCount_.store(0, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(mutex_);
    UnlinkAllLocked();
    waiting_.store(0, std::memory_order_release);
    next_park_epoch_ = 0;
}

void UrmaFcTxCreditLimiter::Deactivate() noexcept
{
    /* Close the gate first so no release walks the table any more; the hook stays installed. */
    FcLimiter::Deactivate();
    /* Fold leftover pre-borrowed balances straight out of the ledger: the gate is closed, so
     * no writer can admit anymore and ReleaseCredit would early-return on the closed gate. */
    uint64_t releaseLeft = 0;
    for (uint32_t i = 0; i < kMaxFcReleaseShards; ++i) {
        releaseLeft += g_releaseShards[i].exchange(0, std::memory_order_relaxed);
    }
    if (releaseLeft != 0 && used_bytes_.load(std::memory_order_relaxed) >= releaseLeft) {
        used_bytes_.fetch_sub(releaseLeft, std::memory_order_relaxed);
    }
    uint64_t leftover = 0;
    for (uint32_t i = 0; i < kMaxFcAccounts; ++i) {
        leftover += g_fcAccounts[i].exchange(0, std::memory_order_relaxed);
    }
    if (leftover != 0 && used_bytes_.load(std::memory_order_relaxed) >= leftover) {
        used_bytes_.fetch_sub(leftover, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    UnlinkAllLocked();
    waiting_.store(0, std::memory_order_release);
    min_want_.store(UINT64_MAX, std::memory_order_relaxed);
}

void UrmaFcTxCreditLimiter::ReportParkResumedLocked(uint64_t parkedNs) noexcept
{
    if (!statEnabled_) {
        return;
    }
    auto cur = maxParkDurationNs_.load(std::memory_order_relaxed);
    while (parkedNs > cur && !maxParkDurationNs_.compare_exchange_weak(cur, parkedNs, std::memory_order_relaxed,
                                                                       std::memory_order_relaxed)) {}
    totalParkDurationNs_.fetch_add(parkedNs, std::memory_order_relaxed);
}

bool UrmaFcTxCreditLimiter::PoolAcquireExact(uint64_t wantBytes) noexcept
{
    uint64_t used = used_bytes_.load(std::memory_order_seq_cst);
    for (;;) {
        const bool oversizePass = (used == 0 && wantBytes > limit_bytes_);
        if (!oversizePass && !(used < limit_bytes_ && wantBytes <= (limit_bytes_ - used))) {
            /* All-or-nothing at batch granularity: a batch is admitted whole or not at all. */
            if (statEnabled_) {
                deny_.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        /* seq_cst: forms the store-load (Dekker) pair with ReleaseCredit's CAS->waiting_ load; with
         * relaxed accesses the releaser could skip the wake-up and this writer park forever. */
        if (used_bytes_.compare_exchange_weak(used, used + wantBytes, std::memory_order_seq_cst,
                                              std::memory_order_seq_cst)) {
            /* Observation only; a lost peak sample is harmless. Gated by the stat switch: without
             * it the data plane pays a relaxed load (and a same-line store on every new peak) per
             * pool admission. */
            if (statEnabled_) {
                uint64_t peak = peak_used_.load(std::memory_order_relaxed);
                if (used + wantBytes > peak) {
                    peak_used_.store(used + wantBytes, std::memory_order_relaxed);
                }
            }
            if (oversizePass) {
                if (statEnabled_) {
                    oversize_grant_.fetch_add(1U, std::memory_order_relaxed);
                }
            }
            return true;
        }
    }
}

uint64_t UrmaFcTxCreditLimiter::AcquireCredit(uint64_t wantBytes) noexcept
{
    if (wantBytes == 0) {
        /* Byte-free batch; callers only call this for credit batches so 0 is never read as a deny. */
        return 0;
    }
    if (!enabled_ || !active_.load(std::memory_order_acquire)) {
        return wantBytes;
    }

    /* Pre-borrow shard: the fast path spends from this thread's own account (conditional CAS,
     * racing only the park reclaim); on shortfall it borrows a fresh chunk when nobody waits
     * (one pool CAS amortized over many batches) and folds its residual back through the full
     * release path (matching wake included) when they do. chunkBytes_ == 0 (default) skips the
     * whole branch: baseline behavior. */
    if (chunkBytes_ != 0) {
        const uint32_t slot = FcAccountSlot();
        if (slot < kMaxFcAccounts) {
            if (AccountTake(slot, wantBytes)) {
                return wantBytes; /* zero-pool-CAS fast path */
            }
            if (!HasWaiters()) {
                const uint64_t wantChunk = std::max<uint64_t>(chunkBytes_, wantBytes);
                if (PoolAcquireExact(wantChunk)) {
                    if (statEnabled_) {
                        borrowCount_.fetch_add(1U, std::memory_order_relaxed);
                    }
                    g_fcAccounts[slot].fetch_add(wantChunk, std::memory_order_relaxed);
                    if (AccountTake(slot, wantBytes)) {
                        return wantBytes;
                    }
                    /* account drained by a concurrent reclaim: fall back to the global path */
                    if (PoolAcquireExact(wantBytes)) {
                        return wantBytes;
                    }
                    return 0;
                }
            }
            /* shortfall: fold this thread's residual through the full release path, then the
             * pool view is exact */
            const uint64_t folded = g_fcAccounts[slot].exchange(0, std::memory_order_relaxed);
            if (folded != 0) {
                if (statEnabled_) {
                    foldBackCount_.fetch_add(1U, std::memory_order_relaxed);
                }
                ReleaseCredit(folded);
            }
            /* Tier-1 reclaim: drain every release shard so the pool view is exact again */
            DrainAllReleaseShards();
            if (PoolAcquireExact(wantBytes)) {
                return wantBytes;
            }
            return 0;
        }
        /* exhausted slot index: safe fallback to the plain global path */
    }

    return PoolAcquireExact(wantBytes) ? wantBytes : 0;
}

uint64_t UrmaFcTxCreditLimiter::ReleaseCredit(uint64_t bytes, bool fromReclaim) noexcept
{
    if (bytes == 0 || !enabled_ || !active_.load(std::memory_order_acquire)) {
        return 0;
    }

    uint64_t used = used_bytes_.load(std::memory_order_relaxed);
    uint64_t freed = 0;
    uint64_t usedAfter = 0;
    for (;;) {
        /* Underflow is expected in two scenarios: (1) reclaim releases park demand that was never
         * acquired from the pool, (2) concurrent ACK releases in a shared pool where the CAS loop
         * observes a transient used < bytes after another thread's release. The clamp to 0 preserves
         * accounting correctness in both cases. Count it as a statistic but do not log: the error
         * log fires on normal operation and floods server logs under load. */
        if (UNLIKELY(used < bytes)) {
            underflow_.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t next = (used >= bytes) ? (used - bytes) : 0ULL;
        /* seq_cst pairs with ParkSocket's store and AcquireCredit's re-check load; see AcquireCredit. */
        if (used_bytes_.compare_exchange_weak(used, next, std::memory_order_seq_cst, std::memory_order_seq_cst)) {
            freed = used - next;
            usedAfter = next;
            break;
        }
    }
    if (freed == 0 || waiting_.load(std::memory_order_seq_cst) == 0 || !notify_) {
        return freed;
    }

    /* Wake only the sockets whose recorded demand still fits: waking freed/64KiB sockets regardless
     * of demand made ~15 of every 16 wake-ups futile (the released 1MB fits a single 1MB batch), and
     * each futile wake costs an eventfd write, an epoll round trip and a re-park. available is the
     * pool view after this release, not the freed delta, so budget left over from earlier releases
     * is counted too. */
    const uint64_t available = (usedAfter >= limit_bytes_) ? 0ULL : (limit_bytes_ - usedAfter);
    /* min_want_ is a conservative lower bound of the parked demands (erasures only raise the true
     * minimum), so a shortfall here can never hide a wake-up. Under saturation most acks land in
     * this branch and skip the global mutex entirely. */
    if (available == 0) {
        return freed;
    }
    if (available < min_want_.load(std::memory_order_relaxed)) {
        if (statEnabled_) {
            gate_skip_.fetch_add(1, std::memory_order_relaxed);
        }
        return freed;
    }
    /* Reused per thread: a normal ack must not malloc while holding the global lock. */
    static thread_local std::vector<WakeTarget> targets;
    targets.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        /* Re-read under the lock: other writers may have consumed the freed budget between the CAS
         * above and here, and waking on a stale pool view sends sockets to a lock they lose. */
        const uint64_t usedNow = used_bytes_.load(std::memory_order_seq_cst);
        const uint64_t availableNow = (usedNow >= limit_bytes_) ? 0ULL : (limit_bytes_ - usedNow);
        if (availableNow != 0) {
            TakeMatchingWaitersLocked(availableNow, usedNow, targets);
        }
    }
    if (targets.empty()) {
        if (statEnabled_) {
            match_miss_.fetch_add(1, std::memory_order_relaxed);
        }
        return freed;
    }
    for (const auto &target : targets) {
        if (LIKELY(notify_(target.fd, target.sockGeneration) == 0)) {
            if (statEnabled_) {
                wakes_.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        /* Notify failed, which is what the hook reports for a socket that is gone. The registration is
         * not touched any more: its node lives in the socket, which may be freed by now. It stays woken
         * (later releases step over it) until its writer parks again or its socket unregisters it. */
        wake_lost_.fetch_add(1, std::memory_order_relaxed);
        if (statEnabled_) {
            wakeDroppedCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return freed;
}

bool UrmaFcTxCreditLimiter::CanAcquire(uint64_t wantBytes) const noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire)) {
        return true;
    }
    const uint64_t used = used_bytes_.load(std::memory_order_relaxed);
    /* Racy hint only; mirrors AcquireCredit's oversize pass-through so an empty pool never looks
     * blocked. */
    if (used == 0) {
        return true;
    }
    return used < limit_bytes_ && wantBytes <= (limit_bytes_ - used);
}

void UrmaFcTxCreditLimiter::ShardReclaimAll() noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire)) {
        return;
    }
    /* Tier-2: writer account residuals (accounts exist only while the pre-borrow shard is on). */
    if (chunkBytes_ != 0) {
        uint64_t sum = 0;
        const uint32_t n = std::min<uint32_t>(g_fcAccountNext.load(std::memory_order_relaxed), kMaxFcAccounts);
        for (uint32_t i = 0; i < n; ++i) {
            sum += g_fcAccounts[i].exchange(0, std::memory_order_relaxed);
        }
        if (sum != 0) {
            if (statEnabled_) {
                reclaimCount_.fetch_add(1U, std::memory_order_relaxed);
            }
            ReleaseCredit(sum); /* full release path, matching wake included: drained bytes wake waiters at once */
        }
    }
    /* Tier-1: poller release shard residuals, so the park-retry re-check sees an exact pool. */
    DrainAllReleaseShards();
}

void UrmaFcTxCreditLimiter::ReleaseCreditEx(uint64_t bytes, bool fromReclaim) noexcept
{
    if (bytes == 0 || !enabled_ || !active_.load(std::memory_order_acquire)) {
        return;
    }
    /* Release shard: fetch_add this thread's slot (private line, zero global-line traffic);
     * past the threshold the holder folds once into the pool with the matching wake, and
     * threshold 0 folds every call (= the plain-pool baseline). Racing a concurrent drain,
     * the exchange(0) return is authoritative: whichever side grabs the balance releases it,
     * so no byte is lost. */
    const uint32_t slot = ReleaseShardSlot();
    if (slot >= kMaxFcReleaseShards) {
        ReleaseCredit(bytes, fromReclaim); /* slots exhausted: safe fallback to the plain pool release */
        return;
    }
    const uint64_t bal = g_releaseShards[slot].fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (bal >= releaseFoldThreshold_) {
        const uint64_t folded = g_releaseShards[slot].exchange(0, std::memory_order_relaxed);
        if (folded != 0) {
            ReleaseCredit(folded, fromReclaim);
            if (statEnabled_) {
                releaseFoldCount_.fetch_add(1U, std::memory_order_relaxed);
                releaseFoldBytes_.fetch_add(folded, std::memory_order_relaxed);
            }
        }
    }
}

void UrmaFcTxCreditLimiter::DrainAllReleaseShards() noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire)) {
        return;
    }
    uint64_t sum = 0;
    const uint32_t n = std::min<uint32_t>(g_releaseShardNext.load(std::memory_order_relaxed), kMaxFcReleaseShards);
    for (uint32_t i = 0; i < n; ++i) {
        sum += g_releaseShards[i].exchange(0, std::memory_order_relaxed);
    }
    if (sum != 0) {
        ReleaseCredit(sum); /* full release path, matching wake included */
    }
}

uint64_t UrmaFcTxCreditLimiter::ReleaseShardResidual() const noexcept
{
    uint64_t sum = 0;
    const uint32_t n = std::min<uint32_t>(g_releaseShardNext.load(std::memory_order_relaxed), kMaxFcReleaseShards);
    for (uint32_t i = 0; i < n; ++i) {
        sum += g_releaseShards[i].load(std::memory_order_relaxed);
    }
    return sum;
}

int UrmaFcTxCreditLimiter::CurrentAccountSlot() const noexcept
{
    const uint32_t slot = t_fcAccountSlot;
    return (slot < kMaxFcAccounts) ? static_cast<int>(slot) : -1;
}

bool UrmaFcTxCreditLimiter::BeginReclaimIdle(uint64_t minIntervalNs) noexcept
{
    const uint64_t now = StatNowNs();
    const uint64_t last = last_reclaim_ns_.load(std::memory_order_relaxed);
    if (now - last < minIntervalNs) {
        return false;
    }
    bool expected = false;
    if (!reclaim_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    last_reclaim_ns_.store(now, std::memory_order_relaxed);
    return true;
}

void UrmaFcTxCreditLimiter::CollectIdleWaiters(uint64_t timeoutNs,
                                               std::vector<std::tuple<int, uint64_t, uint64_t>> &out) noexcept
{
    const uint64_t now = StatNowNs();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const UrmaTxCreditWaiter *w = head_; w != nullptr; w = w->next) {
        /* Only a queued registration is waiting; a woken one is about to be answered. */
        if (!w->queued || w->parkTime == 0 || now < w->parkTime) {
            continue;
        }
        if (now - w->parkTime >= timeoutNs) {
            out.emplace_back(w->fd, w->sockGeneration, w->wantBytes);
        }
    }
}

void UrmaFcTxCreditLimiter::UnlinkAllLocked() noexcept
{
    /* Every registration goes back to "not registered"; the nodes stay with their sockets. */
    while (head_ != nullptr) {
        RemoveLocked(*head_);
    }
}

void UrmaFcTxCreditLimiter::UnlinkLocked(UrmaTxCreditWaiter &waiter) noexcept
{
    if (waiter.prev != nullptr) {
        waiter.prev->next = waiter.next;
    } else {
        head_ = waiter.next;
    }
    if (waiter.next != nullptr) {
        waiter.next->prev = waiter.prev;
    } else {
        tail_ = waiter.prev;
    }
    waiter.prev = nullptr;
    waiter.next = nullptr;
}

void UrmaFcTxCreditLimiter::LinkTailLocked(UrmaTxCreditWaiter &waiter) noexcept
{
    waiter.prev = tail_;
    waiter.next = nullptr;
    if (tail_ == nullptr) {
        head_ = &waiter;
    } else {
        tail_->next = &waiter;
    }
    tail_ = &waiter;
}

void UrmaFcTxCreditLimiter::RemoveLocked(UrmaTxCreditWaiter &waiter) noexcept
{
    if (waiter.queued) {
        waiter.queued = false;
        --queued_;
    }
    UnlinkLocked(waiter);
    waiter.parkEpoch = 0;
    PublishQueuedLocked();
}

void UrmaFcTxCreditLimiter::PublishQueuedLocked() noexcept
{
    /* seq_cst for every store, lowering ones included, so a registration that turns (back) into a
     * queued one is seen by the release that reads waiting_ after its pool CAS (see AcquireCredit). */
    waiting_.store(queued_, std::memory_order_seq_cst);
}

uint64_t UrmaFcTxCreditLimiter::ParkSocket(UrmaTxCreditWaiter &waiter, int fd, uint64_t sockGeneration,
                                           uint64_t wantBytes, uint64_t heldParkTime, uint64_t *parkTimeOut) noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire) || fd < 0) {
        return 0;
    }
    /* KPI counts every park attempt, whatever state the socket is in. */
    if (statEnabled_) {
        parks_.fetch_add(1, std::memory_order_relaxed);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const bool registered = (waiter.parkEpoch != 0);
    const bool wasQueued = (registered && waiter.queued);
    if (!registered || (!wasQueued && waiter.parkTime != heldParkTime)) {
        /* New registration: an idle node, or a woken one whose parkTime the caller does not hold. */
        if (registered) {
            UnlinkLocked(waiter);
        }
        waiter = UrmaTxCreditWaiter{};
        waiter.parkTime = StatNowNs();
        LinkTailLocked(waiter);
    } else if (!wasQueued) {
        /* Lost race: the caller holds the parkTime of this woken registration. Back to waiting in place. */
        if (statEnabled_) {
            wakeLostRaceCount_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        /* Still queued (a retry, possibly by another writer on the same socket): refresh in place. */
        if (statEnabled_) {
            repeatParkCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    /* Park epoch never reused (0 = no registration), so a stale unpark cannot match a newer one. */
    if (++next_park_epoch_ == 0) {
        ++next_park_epoch_;
    }
    waiter.parkEpoch = next_park_epoch_;
    waiter.wantBytes = wantBytes;
    waiter.sockGeneration = sockGeneration;
    waiter.fd = fd;
    waiter.queued = true;
    if (!wasQueued) {
        ++queued_;
    }
    /* O(1) lower-bound maintenance, only ever lowered: erasures leave a stale low bound behind,
     * which costs an extra lock attempt but can never hide a wake-up. Oversize demands record 0 so
     * the empty-pool pass-through stays reachable whatever the window; that 0 is never raised again
     * (until Init/Deactivate), so one oversize park disables the fast-path gate for good - fine for
     * the target deployments (no message larger than the window), documented as a known edge.
     * Published BEFORE waiting_: a releaser that observes waiting_ != 0 (seq_cst load) synchronizes
     * with the store below and therefore sees the bound too. The reverse order would let it read a
     * stale, too-large bound and skip a waiter it could have woken. Cross-thread visibility is
     * eventual, not linearized: a release observing another thread's waiting_ store may still read
     * a stale bound and defer the wake-up to the next release or the parker's own re-check. */
    const uint64_t demand = (wantBytes > limit_bytes_) ? 0ULL : wantBytes;
    uint64_t minWant = min_want_.load(std::memory_order_relaxed);
    while (demand < minWant && !min_want_.compare_exchange_weak(minWant, demand, std::memory_order_relaxed)) {}
    /* seq_cst: see the store-load order in Acquire. */
    PublishQueuedLocked();
    if (parkTimeOut != nullptr) {
        *parkTimeOut = waiter.parkTime;
    }
    return waiter.parkEpoch;
}

void UrmaFcTxCreditLimiter::UnparkSocketIfEpoch(UrmaTxCreditWaiter &waiter, uint64_t epoch) noexcept
{
    if (epoch == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    /* Not this registration any more: removing it would strand the live waiter. */
    if (waiter.parkEpoch != epoch) {
        return;
    }
    if (waiter.queued && statEnabled_) {
        ReportParkResumedLocked(StatNowNs() - waiter.parkTime);
    }
    RemoveLocked(waiter);
}

void UrmaFcTxCreditLimiter::UnparkSocket(UrmaTxCreditWaiter &waiter) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (waiter.parkEpoch != 0) {
        RemoveLocked(waiter);
    }
}

void UrmaFcTxCreditLimiter::TakeMatchingWaitersLocked(uint64_t available, uint64_t usedBytes,
                                                      std::vector<WakeTarget> &targets) noexcept
{
    /* Strict FIFO: mark every queued registration from the head as woken while its demand still fits;
     * the first one that does not fit ends the round for everyone behind it. A registration that is
     * already woken is stepped over. An oversize head never fits here: it is woken only when nothing
     * else was woken and the pool is empty, and then takes the whole window. */
    for (UrmaTxCreditWaiter *waiter = head_; waiter != nullptr; waiter = waiter->next) {
        if (!waiter->queued) {
            continue;
        }
        const bool oversize = (waiter->wantBytes > limit_bytes_);
        if (oversize) {
            if (!targets.empty() || usedBytes != 0) {
                break;
            }
        } else {
            if (waiter->wantBytes > available) {
                break;
            }
            available -= waiter->wantBytes;
        }
        if (statEnabled_) {
            ReportParkResumedLocked(StatNowNs() - waiter->parkTime);
        }
        waiter->queued = false;
        --queued_; /* waiting_ counts queued registrations only */
        targets.push_back(WakeTarget{waiter->fd, waiter->sockGeneration});
        if (oversize) {
            break; /* takes the whole window */
        }
    }
    PublishQueuedLocked();
}

uint64_t UrmaFcTxCreditLimiter::OldestWaitNs() const noexcept
{
    const uint64_t now = StatNowNs();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const UrmaTxCreditWaiter *w = head_; w != nullptr; w = w->next) {
        if (!w->queued || w->parkTime == 0) {
            continue;
        }
        return (now > w->parkTime) ? (now - w->parkTime) : 0ULL;
    }
    return 0ULL;
}

void UrmaFcTxCreditLimiter::ReportStuckWaiters(uint64_t nowNs) noexcept
{
    uint64_t last = lastStuckReportNs_.load(std::memory_order_relaxed);
    if (last != 0 && nowNs - last < kStuckWaitReportIntervalNs) {
        return;
    }
    int32_t oldestFd = -1;
    uint64_t age = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const UrmaTxCreditWaiter *w = head_; w != nullptr; w = w->next) {
            if (w->queued && w->parkTime != 0 && nowNs >= w->parkTime) {
                oldestFd = w->fd;
                age = nowNs - w->parkTime;
                break;
            }
        }
    }
    if (oldestFd == -1 || age < kStuckWaitNs) {
        return;
    }
    if (!lastStuckReportNs_.compare_exchange_strong(last, nowNs, std::memory_order_relaxed)) {
        return; /* another scanner reported within the interval */
    }
    if (statEnabled_) {
        stuckReportCount_.fetch_add(1, std::memory_order_relaxed);
    }
    const auto queuedNow = static_cast<unsigned>(waiting_.load(std::memory_order_relaxed));
    UBS_VLOG_WARN("tx credit wait stuck: oldest fd=%d waited %llu ms, queued=%u, pool used=%llu bytes", oldestFd,
                  static_cast<unsigned long long>(age / UBSOCKET_MS_TO_NS), queuedNow,
                  static_cast<unsigned long long>(used_bytes_.load(std::memory_order_relaxed)));
}

} // namespace urma
} // namespace ubs
} // namespace ock

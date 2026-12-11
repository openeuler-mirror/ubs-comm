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
/* KPI park clock: steady monotonic, self-contained (max/total are never compared against other
 * clocks). Read only while statEnabled_, so the default data plane never pays for it. */
uint64_t StatNowNs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
} // namespace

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

    stats_.Reset();
    min_want_.store(UINT64_MAX, std::memory_order_relaxed);
    /* Rows only; the row allocators are deliberately not reset (monotonic, never reused). */
    acquireShards_.ClearAll();
    releaseShards_.ClearAll();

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
    const uint64_t releaseLeft = releaseShards_.SumAndClearAll();
    if (releaseLeft != 0 && used_bytes_.load(std::memory_order_relaxed) >= releaseLeft) {
        used_bytes_.fetch_sub(releaseLeft, std::memory_order_relaxed);
    }
    const uint64_t leftover = acquireShards_.SumAndClearAll();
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
    auto cur = stats_.maxParkDurationNs.load(std::memory_order_relaxed);
    while (parkedNs > cur && !stats_.maxParkDurationNs.compare_exchange_weak(cur, parkedNs, std::memory_order_relaxed,
                                                                             std::memory_order_relaxed)) {}
    stats_.totalParkDurationNs.fetch_add(parkedNs, std::memory_order_relaxed);
}

bool UrmaFcTxCreditLimiter::PoolAcquireExact(uint64_t wantBytes) noexcept
{
    uint64_t used = used_bytes_.load(std::memory_order_seq_cst);
    for (;;) {
        const bool oversizePass = (used == 0 && wantBytes > limit_bytes_);
        if (!oversizePass && !(used < limit_bytes_ && wantBytes <= (limit_bytes_ - used))) {
            /* All-or-nothing at batch granularity: a batch is admitted whole or not at all. */
            if (statEnabled_) {
                stats_.denyCount.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        /* seq_cst: forms the store-load (Dekker) pair with ReleaseCredit's CAS->waiting_ load; with
         * relaxed accesses the releaser could skip the wake-up and this writer park forever. */
        if (used_bytes_.compare_exchange_weak(used, used + wantBytes, std::memory_order_seq_cst,
                                              std::memory_order_seq_cst)) {
            if (oversizePass) {
                if (statEnabled_) {
                    stats_.oversizeGrantCount.fetch_add(1U, std::memory_order_relaxed);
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
     * release path (matching wake included) when they do. acquireShardChunkBytes_ == 0 (default) skips the
     * whole branch: baseline behavior. */
    if (acquireShardChunkBytes_ != 0) {
        const uint32_t row = acquireShards_.RowOfThisThread();
        if (acquireShards_.HasRow(row)) {
            if (acquireShards_.Take(row, wantBytes)) {
                return wantBytes; /* zero-pool-CAS fast path */
            }
            if (!HasWaiters()) {
                const uint64_t wantChunk = std::max<uint64_t>(acquireShardChunkBytes_, wantBytes);
                if (PoolAcquireExact(wantChunk)) {
                    if (statEnabled_) {
                        stats_.borrowCount.fetch_add(1U, std::memory_order_relaxed);
                    }
                    acquireShards_.AddAndGet(row, wantChunk);
                    if (acquireShards_.Take(row, wantBytes)) {
                        return wantBytes;
                    }
                    /* row drained by a concurrent reclaim: fall back to the global path */
                    if (PoolAcquireExact(wantBytes)) {
                        return wantBytes;
                    }
                    return 0;
                }
            }
            /* shortfall: fold this thread's residual through the full release path, then the
             * pool view is exact */
            const uint64_t folded = acquireShards_.Exchange(row);
            if (folded != 0) {
                if (statEnabled_) {
                    stats_.foldBackCount.fetch_add(1U, std::memory_order_relaxed);
                }
                ReleaseCredit(folded);
            }
            /* Tier-1 reclaim: drain every release row so the pool view is exact again */
            DrainReleaseShards();
            if (PoolAcquireExact(wantBytes)) {
                return wantBytes;
            }
            return 0;
        }
        /* exhausted row index: safe fallback to the plain global path */
    }

    return PoolAcquireExact(wantBytes) ? wantBytes : 0;
}

uint64_t UrmaFcTxCreditLimiter::ReleaseCredit(uint64_t bytes) noexcept
{
    if (bytes == 0 || !enabled_ || !active_.load(std::memory_order_acquire)) {
        return 0;
    }

    uint64_t used = used_bytes_.load(std::memory_order_relaxed);
    uint64_t freed = 0;
    uint64_t usedAfter = 0;
    for (;;) {
        /* Underflow is expected in one scenario: concurrent ACK releases in a shared pool where the
         * CAS loop observes a transient used < bytes after another thread's release. The clamp to 0
         * preserves accounting correctness then. Count it as a statistic but do not log: the error
         * log fires on normal operation and floods server logs under load. */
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
            stats_.gateSkipCount.fetch_add(1, std::memory_order_relaxed);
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
            stats_.matchMissCount.fetch_add(1, std::memory_order_relaxed);
        }
        return freed;
    }
    for (const auto &target : targets) {
        if (LIKELY(notify_(target.fd, target.sockGeneration) == 0)) {
            if (statEnabled_) {
                stats_.wakeCount.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        /* Notify failed, which is what the hook reports for a socket that is gone. The registration is
         * not touched any more: its node lives in the socket, which may be freed by now. It stays woken
         * (later releases step over it) until its writer parks again or its socket unregisters it. */
        if (statEnabled_) {
            stats_.wakeDroppedCount.fetch_add(1, std::memory_order_relaxed);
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
    /* Tier-2: writer residuals (rows exist only while the acquire shard is on). */
    if (acquireShardChunkBytes_ != 0) {
        const uint64_t sum = acquireShards_.SumAndClearAll();
        if (sum != 0) {
            if (statEnabled_) {
                stats_.reclaimCount.fetch_add(1U, std::memory_order_relaxed);
            }
            ReleaseCredit(sum); /* full release path, matching wake included: drained bytes wake waiters at once */
        }
    }
    /* Tier-1: poller release residuals, so the park-retry re-check sees an exact pool. */
    DrainReleaseShards();
}

void UrmaFcTxCreditLimiter::ReleaseCreditEx(uint64_t bytes) noexcept
{
    if (bytes == 0 || !enabled_ || !active_.load(std::memory_order_acquire)) {
        return;
    }
    /* Threshold 0 is the off switch (the event adapter forces it when the acquire shard is off):
     * return straight to the pool without touching a row, so an A/B against the shard measures no
     * shard activity at all - not even a row allocation. */
    if (releaseFoldThresholdBytes_ == 0) {
        ReleaseCredit(bytes);
        return;
    }
    /* Release shard: fetch_add this thread's row (private line, zero global-line traffic);
     * past the threshold the holder folds once into the pool with the matching wake. Racing a
     * concurrent drain, the exchange(0) return is authoritative: whichever side grabs the balance
     * releases it, so no byte is lost. */
    const uint32_t row = releaseShards_.RowOfThisThread();
    if (!releaseShards_.HasRow(row)) {
        ReleaseCredit(bytes); /* rows exhausted: safe fallback to the plain pool release */
        return;
    }
    const uint64_t balance = releaseShards_.AddAndGet(row, bytes);
    if (balance >= releaseFoldThresholdBytes_) {
        const uint64_t folded = releaseShards_.Exchange(row);
        if (folded != 0) {
            ReleaseCredit(folded);
            if (statEnabled_) {
                stats_.releaseFoldCount.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }
}

void UrmaFcTxCreditLimiter::DrainReleaseShards() noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t sum = releaseShards_.SumAndClearAll();
    if (sum != 0) {
        ReleaseCredit(sum); /* full release path, matching wake included */
    }
}

uint64_t UrmaFcTxCreditLimiter::ReleaseShardResidual() const noexcept
{
    return releaseShards_.SumAllocated();
}

int UrmaFcTxCreditLimiter::CurrentAcquireShardRow() const noexcept
{
    const uint32_t row = acquireShards_.CurrentRowOfThisThread();
    return acquireShards_.HasRow(row) ? static_cast<int>(row) : -1;
}

void UrmaFcTxCreditLimiter::UnlinkAllLocked() noexcept
{
    /* Every registration goes back to "not registered"; the nodes stay with their sockets. */
    while (head_ != nullptr) {
        RemoveLocked(*head_);
    }
    /* The queue is empty now, so the count is 0 whatever the per-node flags said: a flag read from
     * memory that no longer belongs to a live socket must not leave the count adrift, which would
     * make the gate look idle and stop waking anybody. */
    queued_ = 0;
    PublishQueuedLocked();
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
                                           uint64_t wantBytes, uint64_t heldParkTime, uint64_t *parkTimeOut,
                                           const std::atomic<int32_t> *inflightCredit, uint64_t perConnBytes) noexcept
{
    if (!enabled_ || !active_.load(std::memory_order_acquire) || fd < 0) {
        return 0;
    }
    /* KPI counts every park attempt, whatever state the socket is in. */
    if (statEnabled_) {
        stats_.parkCount.fetch_add(1, std::memory_order_relaxed);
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
            stats_.wakeLostRaceCount.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        /* Still queued (a retry, possibly by another writer on the same socket): refresh in place. */
        if (statEnabled_) {
            stats_.repeatParkCount.fetch_add(1, std::memory_order_relaxed);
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
    waiter.inflightCredit = inflightCredit;
    waiter.perConnBytes = perConnBytes;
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

static uint64_t HeldBytesOf(const UrmaTxCreditWaiter &waiter) noexcept
{
    if (waiter.inflightCredit == nullptr) {
        return 0;
    }
    const int32_t held = waiter.inflightCredit->load(std::memory_order_relaxed);
    return (held > 0) ? static_cast<uint64_t>(held) : 0ULL;
}

void UrmaFcTxCreditLimiter::TakeMatchingWaitersLocked(uint64_t available, uint64_t usedBytes,
                                                      std::vector<WakeTarget> &targets) noexcept
{
    /* Strict FIFO: mark every queued registration from the head as woken while its demand still fits;
     * the first one that does not fit ends the round for everyone behind it. A registration that is
     * already woken is stepped over, and so is one its own share blocks: no pool release can let it
     * proceed, so it must not spend the wake-up (its ack frees the share, and the next round then
     * finds it fitting). An oversize head never fits here: it is woken only when nothing else was
     * woken and the pool is empty, and then takes the whole window. */
    for (UrmaTxCreditWaiter *waiter = head_; waiter != nullptr; waiter = waiter->next) {
        if (!waiter->queued) {
            continue;
        }
        if (!TxCreditFitsShare(HeldBytesOf(*waiter), waiter->wantBytes, waiter->perConnBytes)) {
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

} // namespace urma
} // namespace ubs
} // namespace ock

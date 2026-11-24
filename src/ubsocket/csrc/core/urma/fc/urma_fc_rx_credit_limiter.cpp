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
#include "urma_fc_rx_credit_limiter.h"

#include <algorithm>
#include <new>
#include <utility>

#include "common/ubsocket_logger.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* used_ packing:
 *   bit 63        bit 48 bit 47                 bit 0
 *  +---------------+---------------------------------+
 *  |  WR 条数(16)  |        SGE 字节数(48)           |
 *  +---------------+---------------------------------+
 * High 16 bits carry the in-flight WR count, low 48 bits carry the in-flight SGE bytes (256TiB
 * addressable); one CAS updates both, so the two dimensions never disagree. */
constexpr uint32_t FC_WR_SHIFT = 48;
constexpr uint64_t FC_BYTES_MASK = (1ULL << FC_WR_SHIFT) - 1ULL;
} // namespace

UrmaFcRxCreditLimiter &UrmaFcRxCreditLimiter::Instance() noexcept
{
    /*
     * Leaky singleton on aligned static storage + placement new: C++11 global operator new
     * does not honor over-alignment (this class has an alignas(64) member); static storage
     * keeps the alignment guaranteed by the compiler. Constructed on first use and never
     * destroyed, avoiding use-after-destroy during the static destruction phase.
     */
    alignas(UrmaFcRxCreditLimiter) static unsigned char storage[sizeof(UrmaFcRxCreditLimiter)];
    static UrmaFcRxCreditLimiter *instance = new (storage) UrmaFcRxCreditLimiter();
    return *instance;
}

uint32_t UrmaFcRxCreditLimiter::AcquireCredit(uint32_t demandCreditCount) noexcept
{
    return AcquireCredit(0, demandCreditCount, demandCreditCount, nullptr).wrs;
}

UrmaFcRxCreditLimiter::Grant UrmaFcRxCreditLimiter::AcquireCredit(uint32_t startWrs, uint32_t wantWrs,
                                                                  uint32_t chainWrs,
                                                                  const uint64_t *cumBytes) noexcept
{
    const uint32_t want = std::min(wantWrs, chainWrs);
    if (want == 0) {
        return Grant{0, 0};
    }
    if (!enabled_) {
        /* Grant everything; still report the exact bytes so the caller's release accounting
         * (and the CQE-returned charge) stays symmetric. */
        Grant all{want, 0};
        if (cumBytes != nullptr) {
            all.bytes = cumBytes[startWrs + want] - cumBytes[startWrs];
        }
        return all;
    }

    uint64_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t usedWrs = static_cast<uint32_t>(used >> FC_WR_SHIFT);
        const uint64_t usedBytes = used & FC_BYTES_MASK;

        /* WR dimension: never grant more than the free WR slots (or than the chain wants). */
        uint32_t take = (usedWrs < limit_) ? std::min(want, limit_ - usedWrs) : 0U;

        /* Byte dimension: shrink the batch to the largest prefix that fits the free bytes.
         * Exact, not a mean estimate, so the window boundary is hit precisely. */
        if (take > 0 && cumBytes != nullptr && limit_bytes_ != 0) {
            const uint64_t availBytes = (usedBytes < limit_bytes_) ? (limit_bytes_ - usedBytes) : 0ULL;
            const uint64_t *begin = cumBytes + startWrs;
            const uint64_t base = begin[0];
            /* upper_bound over [0, take] finds the first WR whose prefix exceeds the budget;
             * the entry before it is the largest admissible count. */
            const uint64_t *it = std::upper_bound(begin, begin + take + 1, base + availBytes);
            const uint32_t fits = static_cast<uint32_t>(it - begin) - 1U;
            if (fits < take) {
                take = fits;
            }
        }

        /* Anti-starvation: an empty pool always admits one WR, so a chain whose single WR alone
         * overflows the window can still start/resume (overshoot bounded by one WR). */
        if (take == 0 && usedWrs == 0 && usedBytes == 0) {
            take = 1;
        }
        if (take == 0) {
            if (statEnabled_) {
                zeroGrantCount_.fetch_add(1U, std::memory_order_relaxed);
            }
            return Grant{0, 0};
        }

        const uint64_t takeBytes = (cumBytes != nullptr) ? (cumBytes[startWrs + take] - cumBytes[startWrs]) : 0ULL;
        const uint64_t next = (static_cast<uint64_t>(usedWrs + take) << FC_WR_SHIFT) |
                              ((usedBytes + takeBytes) & FC_BYTES_MASK);
        /* relaxed is enough: used_ only carries ticket counts and publishes no data. The block
         * payload's visibility is guaranteed by slot_lock_ (post/complete paths), and a woken
         * waiter always re-Acquires after parking, so a stale read just re-parks. */
        if (used_.compare_exchange_weak(used, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return Grant{take, takeBytes};
        }
    }
}

UrmaFcRxCreditLimiter::Grant UrmaFcRxCreditLimiter::AcquireGlobal(uint32_t wantWrs, uint64_t wantBytes) noexcept
{
    if (wantWrs == 0) {
        return Grant{0, 0};
    }
    /* The waiter's WR size is unknown here: charge the equal-size byte estimate now and settle
     * the exact bytes when the woken owner consumes them (one CAS charges both dimensions). */
    const uint64_t avgBytes = (wantBytes != 0) ? (wantBytes / wantWrs) : 0ULL;
    uint64_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t usedWrs = static_cast<uint32_t>(used >> FC_WR_SHIFT);
        const uint64_t usedBytes = used & FC_BYTES_MASK;
        uint32_t take = (usedWrs < limit_) ? std::min(wantWrs, limit_ - usedWrs) : 0U;
        if (take != 0 && avgBytes != 0 && limit_bytes_ != 0) {
            const uint64_t availBytes = (usedBytes < limit_bytes_) ? (limit_bytes_ - usedBytes) : 0ULL;
            const uint64_t byBytes = availBytes / avgBytes;
            if (byBytes < take) {
                take = static_cast<uint32_t>(byBytes);
            }
        }
        if (take == 0) {
            return Grant{0, 0};
        }
        const uint64_t takeBytes = static_cast<uint64_t>(take) * avgBytes;
        const uint64_t next = (static_cast<uint64_t>(usedWrs + take) << FC_WR_SHIFT) |
                              ((usedBytes + takeBytes) & FC_BYTES_MASK);
        if (used_.compare_exchange_weak(used, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return Grant{take, takeBytes};
        }
    }
}

void UrmaFcRxCreditLimiter::ChargeBytesOnly(uint64_t bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    uint64_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t usedBytes = used & FC_BYTES_MASK;
        const uint64_t next = (used & ~FC_BYTES_MASK) | ((usedBytes + bytes) & FC_BYTES_MASK);
        if (used_.compare_exchange_weak(used, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

void UrmaFcRxCreditLimiter::ReturnBytesOnly(uint64_t bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    uint64_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t usedBytes = used & FC_BYTES_MASK;
        const uint64_t nextBytes = (usedBytes >= bytes) ? (usedBytes - bytes) : 0ULL;
        const uint64_t next = (used & ~FC_BYTES_MASK) | nextBytes;
        if (used_.compare_exchange_weak(used, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

uint32_t UrmaFcRxCreditLimiter::AcquireCreditForWaiter(int fd, uint64_t sockGeneration,
                                                       uint32_t demandCreditCount) noexcept
{
    return AcquireCreditForWaiter(fd, sockGeneration, 0, demandCreditCount, demandCreditCount, nullptr).wrs;
}

UrmaFcRxCreditLimiter::Grant UrmaFcRxCreditLimiter::AcquireCreditForWaiter(int fd, uint64_t sockGeneration,
                                                                           uint32_t startWrs, uint32_t wantWrs,
                                                                           uint32_t chainWrs,
                                                                           const uint64_t *cumBytes) noexcept
{
    const uint32_t want = std::min(wantWrs, chainWrs);
    if (want == 0) {
        return Grant{0, 0};
    }
    /* Claim this connection's reservation first: it is already charged in used_, so no pool CAS
     * is needed and nobody can steal it. The reservedTotal fast path skips the mutex normally. */
    uint32_t fromReserved = 0;
    uint64_t reservedBytes = 0;
    if (enabled_ && fd >= 0 && (reservedTotalWrs_.load(std::memory_order_acquire) != 0 ||
                                reservedTotalBytes_.load(std::memory_order_acquire) != 0)) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = waiters_.find(fd);
        if (it != waiters_.end() && it->second.sockGeneration == sockGeneration && it->second.reservedWrs != 0) {
            Waiter &waiter = it->second;
            fromReserved = std::min(waiter.reservedWrs, want);
            reservedBytes = static_cast<uint64_t>(fromReserved) * waiter.avgWrBytes;
            if (reservedBytes > waiter.reservedBytes) {
                reservedBytes = waiter.reservedBytes;
            }
            waiter.reservedWrs -= fromReserved;
            waiter.reservedBytes -= reservedBytes;
            reservedTotalWrs_.fetch_sub(fromReserved, std::memory_order_acq_rel);
            reservedTotalBytes_.fetch_sub(reservedBytes, std::memory_order_acq_rel);
        }
    }
    if (fromReserved == 0) {
        return AcquireCredit(startWrs, want, want, cumBytes);
    }

    /* The reservation pre-charged an equal-size byte estimate; settle it against the exact SGE
     * bytes of the claimed prefix (bounded by one WR of estimation error). */
    const uint64_t exactBytes =
        (cumBytes != nullptr) ? (cumBytes[startWrs + fromReserved] - cumBytes[startWrs]) : 0ULL;
    if (exactBytes > reservedBytes) {
        ChargeBytesOnly(exactBytes - reservedBytes);
    } else if (exactBytes < reservedBytes) {
        ReturnBytesOnly(reservedBytes - exactBytes);
    }
    Grant head{fromReserved, exactBytes, true};
    if (fromReserved == want) {
        return head;
    }
    const uint32_t rest = want - fromReserved;
    Grant tail = AcquireCredit(startWrs + fromReserved, rest, rest, cumBytes);
    return Grant{head.wrs + tail.wrs, head.bytes + tail.bytes, true};
}

void UrmaFcRxCreditLimiter::ReleaseCredit(uint32_t creditCount) noexcept
{
    ReleaseCredit(creditCount, 0);
}

void UrmaFcRxCreditLimiter::ReleaseCredit(uint32_t creditCount, uint64_t byteCount) noexcept
{
    ReleaseCreditNoNotify(creditCount, byteCount);
    NotifyIfAvailable();
}

void UrmaFcRxCreditLimiter::ReleaseCreditNoNotify(uint32_t creditCount, uint64_t byteCount) noexcept
{
    if ((creditCount == 0 && byteCount == 0) || !enabled_) {
        return;
    }
    uint64_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t usedWrs = static_cast<uint32_t>(used >> FC_WR_SHIFT);
        const uint64_t usedBytes = used & FC_BYTES_MASK;
        /* An underflow is an accounting bug: log an error and clamp to 0, do not crash. */
        if (UNLIKELY(usedWrs < creditCount || usedBytes < byteCount)) {
            UBS_VLOG_ERR("rx credit accounting underflow: used(%u wrs, %llu bytes) < release(%u wrs, %llu bytes), clamp",
                         usedWrs, static_cast<unsigned long long>(usedBytes), creditCount,
                         static_cast<unsigned long long>(byteCount));
        }
        const uint32_t nextWrs = (usedWrs >= creditCount) ? (usedWrs - creditCount) : 0U;
        const uint64_t nextBytes = (usedBytes >= byteCount) ? (usedBytes - byteCount) : 0ULL;
        const uint64_t next = (static_cast<uint64_t>(nextWrs) << FC_WR_SHIFT) | (nextBytes & FC_BYTES_MASK);
        if (used_.compare_exchange_weak(used, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }
}

namespace {
/* Per-thread cache of exactly-charged pool credits; owner-thread-only, plain members. */
struct CreditShard {
    uint32_t wrs{0};
    uint64_t bytes{0};
};
thread_local CreditShard t_creditShard;
} // namespace

UrmaFcRxCreditLimiter::Grant UrmaFcRxCreditLimiter::ShardAdmit(uint32_t wantWrs, uint64_t sliceBytes) noexcept
{
    /* Decline flushes, so the pool acquire below sees the exact ledger. */
    if (!ShardCacheUsable() || t_creditShard.wrs < wantWrs || t_creditShard.bytes < sliceBytes) {
        ShardFlushThread();
        return Grant{};
    }
    t_creditShard.wrs -= wantWrs;
    t_creditShard.bytes -= sliceBytes;
    return Grant{wantWrs, sliceBytes, false};
}

bool UrmaFcRxCreditLimiter::ShardGiveBack(uint32_t creditCount, uint64_t byteCount) noexcept
{
    if (!ShardCacheUsable()) {
        ShardFlushThread();
        return false;
    }
    t_creditShard.wrs += creditCount;
    t_creditShard.bytes += byteCount;
    return true;
}

void UrmaFcRxCreditLimiter::ShardFlushThread() noexcept
{
    if (t_creditShard.wrs == 0 && t_creditShard.bytes == 0) {
        return;
    }
    const CreditShard shard = t_creditShard;
    t_creditShard = {};
    ReleaseCredit(shard.wrs, shard.bytes);
}

void UrmaFcRxCreditLimiter::NotifyIfAvailable() noexcept
{
    if (!enabled_ || waiting_.load(std::memory_order_acquire) == 0) {
        return;
    }
    /* relaxed mirrors the CAS in ReleaseCreditNoNotify: used_ is ticket accounting only, and
     * losing a wake-up is impossible because ParkSocket registers before the post-park
     * Acquire retry. */
    const uint32_t usedWrsAfter = static_cast<uint32_t>(used_.load(std::memory_order_relaxed) >> FC_WR_SHIFT);
    const uint32_t availableCredit = (usedWrsAfter < limit_) ? (limit_ - usedWrsAfter) : 0U;
    if (availableCredit != 0) {
        NotifyOtherThread(availableCredit);
    }
}

void UrmaFcRxCreditLimiter::ReleaseReservationLocked(Waiter &waiter) noexcept
{
    if (waiter.reservedWrs != 0 || waiter.reservedBytes != 0) {
        const uint32_t wrs = waiter.reservedWrs;
        const uint64_t bytes = waiter.reservedBytes;
        waiter.reservedWrs = 0;
        waiter.reservedBytes = 0;
        /* The reservation was pre-charged into used_; hand it back. */
        ReleaseCreditNoNotify(wrs, bytes);
        reservedTotalWrs_.fetch_sub(wrs, std::memory_order_acq_rel);
        reservedTotalBytes_.fetch_sub(bytes, std::memory_order_acq_rel);
    }
}

uint32_t UrmaFcRxCreditLimiter::BucketOf(const std::thread::id &owner) noexcept
{
    return static_cast<uint32_t>(std::hash<std::thread::id>{}(owner)) & (kOwnerBuckets - 1U);
}

void UrmaFcRxCreditLimiter::LinkWaiterLocked(Waiter &waiter) noexcept
{
    const auto owner = std::this_thread::get_id();
    if (waiter.linked && waiter.owner == owner) {
        return;
    }
    UnlinkWaiterLocked(waiter);
    OwnerBucket &bucket = ownerBuckets_[BucketOf(owner)];
    waiter.owner = owner;
    waiter.ownPrev = nullptr;
    waiter.ownNext = bucket.head;
    if (bucket.head != nullptr) {
        bucket.head->ownPrev = &waiter;
    }
    bucket.head = &waiter;
    waiter.linked = true;
    bucket.count.fetch_add(1U, std::memory_order_relaxed); /* hint only: mutex_ orders the list */
}

void UrmaFcRxCreditLimiter::UnlinkWaiterLocked(Waiter &waiter) noexcept
{
    if (!waiter.linked) {
        return;
    }
    OwnerBucket &bucket = ownerBuckets_[BucketOf(waiter.owner)];
    if (waiter.ownPrev != nullptr) {
        waiter.ownPrev->ownNext = waiter.ownNext;
    } else {
        bucket.head = waiter.ownNext;
    }
    if (waiter.ownNext != nullptr) {
        waiter.ownNext->ownPrev = waiter.ownPrev;
    }
    waiter.ownPrev = nullptr;
    waiter.ownNext = nullptr;
    waiter.linked = false;
    bucket.count.fetch_sub(1U, std::memory_order_relaxed);
}

void UrmaFcRxCreditLimiter::ParkSocket(int fd, uint64_t sockGeneration, uint32_t creditBudget,
                                       uint64_t creditByteBudget) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto &waiter = waiters_[fd];
    /* Re-parking this connection: any reservation it did not consume goes back before the new
     * park, otherwise it would stay charged while also waiting for a new wake. */
    ReleaseReservationLocked(waiter);
    waiter.fd = fd;
    waiter.sockGeneration = sockGeneration;
    waiter.creditBudget = creditBudget;
    /* Equal-size WR estimate of this chain, used to bound the wake reservation in bytes. */
    waiter.avgWrBytes = (creditBudget != 0) ? (creditByteBudget / creditBudget) : 0ULL;
    waiter.wake_pending = false;
    /* A demand larger than the whole window can never be matched by a demand-matched wake, which
     * would leave this waiter waiting for good: cap it so progress happens in capped chunks. */
    uint32_t demandCap = limit_;
    if (waiter.avgWrBytes != 0 && limit_bytes_ != 0) {
        const uint64_t byteCap = limit_bytes_ / waiter.avgWrBytes;
        if (byteCap < demandCap) {
            demandCap = static_cast<uint32_t>(byteCap);
        }
    }
    if (demandCap == 0) {
        demandCap = 1U;
    }
    if (waiter.creditBudget > demandCap) {
        waiter.creditBudget = demandCap;
    }
    LinkWaiterLocked(waiter);
    waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
}

void UrmaFcRxCreditLimiter::UnparkSocket(int fd, uint64_t sockGeneration) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = waiters_.find(fd);
    if (it != waiters_.end() && it->second.sockGeneration == sockGeneration) {
        ReleaseReservationLocked(it->second);
        UnlinkWaiterLocked(it->second);
        waiters_.erase(it);
        waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
    }
}

void UrmaFcRxCreditLimiter::ClearWakePending(int fd, uint64_t sockGeneration) noexcept
{
    /* Hot path: the wait table is empty (waiting_ mirrors waiters_.size() under mutex_), so
     * there is no mark to clear and the process-level mutex is not worth taking. */
    if (waiting_.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = waiters_.find(fd);
    if (it != waiters_.end() && it->second.sockGeneration == sockGeneration) {
        it->second.wake_pending = false;
    }
}

void UrmaFcRxCreditLimiter::ReportSlotParked(bool repeatStall) noexcept
{
    if (!statEnabled_) {
        return;
    }
    parkCount_.fetch_add(1U, std::memory_order_relaxed);
    if (repeatStall) {
        repeatParkCount_.fetch_add(1U, std::memory_order_relaxed);
    }
}

void UrmaFcRxCreditLimiter::ReportSlotResumed(uint64_t parkedDurationNs) noexcept
{
    if (!statEnabled_) {
        return;
    }
    auto cur = maxParkDurationNs_.load(std::memory_order_relaxed);
    while (parkedDurationNs > cur &&
           !maxParkDurationNs_.compare_exchange_weak(cur, parkedDurationNs, std::memory_order_relaxed,
                                                        std::memory_order_relaxed)) {
    }
    totalParkDurationNs_.fetch_add(parkedDurationNs, std::memory_order_relaxed);
}

void UrmaFcRxCreditLimiter::Init(bool enabled, uint32_t limit, DrainFn drain, NotifyFn notify,
                                 WakeOwnersFn wakeOwners)
{
    Init(enabled, limit, 0, std::move(drain), std::move(notify), std::move(wakeOwners));
}

void UrmaFcRxCreditLimiter::Init(bool enabled, uint32_t limitWrs, uint64_t limitBytes, DrainFn drain, NotifyFn notify,
                                 WakeOwnersFn wakeOwners)
{
    std::lock_guard<std::mutex> lock(mutex_);
    limit_ = limitWrs;
    limit_bytes_ = limitBytes;
    used_.store(0, std::memory_order_relaxed);
    reservedTotalWrs_.store(0, std::memory_order_relaxed);
    reservedTotalBytes_.store(0, std::memory_order_relaxed);
    /* Rebuild the wait table (startup-only, before worker threads exist). */
    waiters_.clear();
    for (auto &bucket : ownerBuckets_) {
        bucket.head = nullptr;
        bucket.count.store(0, std::memory_order_relaxed);
    }
    waiting_.store(0, std::memory_order_release);
    drain_ = std::move(drain);
    notify_ = std::move(notify);
    wake_owners_ = std::move(wakeOwners);
    enabled_ = enabled;
    /* Installing the hooks opens the gate only when enabled; when disabled the gate stays
     * closed and every reader exits early. */
    active_.store(enabled, std::memory_order_release);
}

void UrmaFcRxCreditLimiter::Deactivate() noexcept
{
    /* teardown closes the gate: runs first, all readers exit early; the hook pointers stay
     * installed and are never cleared. */
    active_.store(false, std::memory_order_release);
}

void UrmaFcRxCreditLimiter::DrainOwnThread() noexcept
{
    if (!active_.load(std::memory_order_acquire)) {
        return;
    }
    if (UNLIKELY(!drain_)) {
        return; /* gate open but no drain hook installed (misconfigured Init) */
    }

    /* Batch-tail backstop: with waiters, flush this thread's cache so a busy thread's
     * balance cannot delay a wake (its idle tick never fires). */
    if (HasWaiters()) {
        ShardFlushThread();
    }

    std::vector<std::pair<int, uint64_t>> mine;
    const auto self = std::this_thread::get_id();
    const uint32_t bucket = BucketOf(self);
    /* Lock-free fast path: a thread that owns no parked connection (the common case at scale)
     * exits without touching mutex_; only this thread adds to its bucket, so a nonzero count
     * guarantees there is something to collect. */
    if (ownerBuckets_[bucket].count.load(std::memory_order_acquire) == 0) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Waiter *waiter = ownerBuckets_[bucket].head; waiter != nullptr; waiter = waiter->ownNext) {
            if (waiter->owner != self) {
                continue; /* hash collision with another owner thread */
            }
            waiter->wake_pending = false;
            mine.emplace_back(waiter->fd, waiter->sockGeneration);
        }
    }
    for (const auto &waiter : mine) {
        if (!drain_(waiter.first, waiter.second)) {
            UnparkSocket(waiter.first, waiter.second);
            continue;
        }
        /* The drain had its chance to consume the wake reservation; the rest goes back to the
         * global pool. Only the owner may settle it - a re-park elsewhere owns the new one. */
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = waiters_.find(waiter.first);
        if (it != waiters_.end() && it->second.sockGeneration == waiter.second && it->second.owner == self) {
            ReleaseReservationLocked(it->second);
        }
    }
}

void UrmaFcRxCreditLimiter::NotifyOtherThread(uint32_t availableCredit) noexcept
{
    if (!active_.load(std::memory_order_acquire)) {
        return;
    }
    if (availableCredit == 0 || (!wake_owners_ && !notify_)) {
        return;
    }

    /* Wake only what is affordable and reserve it: the old 1.5x over-commit woke owners that
     * then could not all get credits (thundering herd), and a hint-only wake could be stolen.
     * Each wake is now pre-charged in both dimensions, at most availableCredit WRs per round. */
    uint32_t wakeBudget = availableCredit;
    const auto self = std::this_thread::get_id();
    std::vector<std::thread::id> owners;
    std::vector<std::pair<int, uint64_t>> marked;
    std::vector<int> to_wake;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t count = waiters_.size();
        if (count == 0) {
            return;
        }
        auto it = (next_waiter_fd_ >= 0) ? waiters_.find(next_waiter_fd_) : waiters_.end();
        if (it == waiters_.end()) {
            it = waiters_.begin();
        }
        for (std::size_t scanned = 0; scanned < count; ++scanned) {
            /* Store only the resume fd, never an iterator: insertions may rehash the map. */
            if (it == waiters_.end()) {
                it = waiters_.begin();
            }
            auto &entry = *it++;
            if (entry.second.wake_pending) {
                continue;
            }
            /* Demand-matched wake: reserve this waiter's full pending demand or nothing at all. A
             * waiter is never handed a partial grant it must then refuse (repark churn) or crawl
             * on (dribble): unaffordable credit simply accumulates in the pool until some waiter's
             * demand fits. */
            const uint32_t want = entry.second.creditBudget;
            if (want == 0 || wakeBudget < want) {
                continue;
            }
            /* Charge the whole wake up front in both dimensions, bounded by this waiter's own
             * pending demand, so neither the WR pool nor the byte window is over-committed. */
            const Grant reserved =
                AcquireGlobal(want, static_cast<uint64_t>(want) * entry.second.avgWrBytes);
            if (reserved.wrs < want) {
                if (reserved.wrs != 0) {
                    ReleaseCreditNoNotify(reserved.wrs, reserved.bytes);
                }
                continue; /* not affordable right now; leave it for a later release */
            }
            entry.second.reservedWrs += reserved.wrs;
            entry.second.reservedBytes += reserved.bytes;
            reservedTotalWrs_.fetch_add(reserved.wrs, std::memory_order_acq_rel);
            reservedTotalBytes_.fetch_add(reserved.bytes, std::memory_order_acq_rel);
            entry.second.wake_pending = true;
            if (statEnabled_) {
                wakeCount_.fetch_add(1U, std::memory_order_relaxed);
            }
            wakeBudget -= reserved.wrs;
            if (wake_owners_) {
                marked.emplace_back(entry.first, entry.second.sockGeneration);
                if (entry.second.owner != self &&
                    std::find(owners.begin(), owners.end(), entry.second.owner) == owners.end()) {
                    owners.push_back(entry.second.owner);
                }
            } else {
                to_wake.push_back(entry.first);
            }
            if (wakeBudget == 0) {
                if (it == waiters_.end()) {
                    it = waiters_.begin();
                }
                next_waiter_fd_ = it->first;
                break;
            }
        }
    }

    if (wake_owners_) {
        /* Connections sharing one owner are woken once. Skip this thread's owner because its
         * batch-tail DrainOwnThread settles those waiters. Roll back the reservation and the mark
         * when the batch wake hook fails; callbacks always run outside the lock. */
        if (owners.empty()) {
            return;
        }
        if (!wake_owners_(owners)) {
            for (const auto &entry : marked) {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = waiters_.find(entry.first);
                if (it != waiters_.end() && it->second.sockGeneration == entry.second) {
                    ReleaseReservationLocked(it->second);
                    it->second.wake_pending = false;
                }
            }
        }
        return;
    }
    for (int fd : to_wake) {
        if (notify_(fd) != 0) {
            /* Notification failed: return the reservation and clear the mark for a later retry. */
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = waiters_.find(fd);
            if (it != waiters_.end()) {
                ReleaseReservationLocked(it->second);
                it->second.wake_pending = false;
            }
        }
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

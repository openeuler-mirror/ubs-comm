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

void UrmaFcRxCreditLimiter::ParkSocket(int fd, uint64_t sockGeneration, uint32_t creditBudget) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto &waiter = waiters_[fd];
    waiter.sockGeneration = sockGeneration;
    waiter.owner = std::this_thread::get_id();
    waiter.creditBudget = creditBudget;
    waiter.wake_pending = false;
    waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
}

void UrmaFcRxCreditLimiter::UnparkSocket(int fd, uint64_t sockGeneration) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = waiters_.find(fd);
    if (it != waiters_.end() && it->second.sockGeneration == sockGeneration) {
        waiters_.erase(it);
        waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
    }
}

void UrmaFcRxCreditLimiter::ClearWakePending(int fd, uint64_t sockGeneration) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = waiters_.find(fd);
    if (it != waiters_.end() && it->second.sockGeneration == sockGeneration) {
        it->second.wake_pending = false;
    }
}

void UrmaFcRxCreditLimiter::Init(bool enabled, uint32_t limit, DrainFn drain, NotifyFn notify,
                                 WakeOwnersFn wakeOwners)
{
    Init(enabled, limit, 0, std::move(drain), std::move(notify), std::move(wakeOwners));
}

void UrmaFcRxCreditLimiter::Init(bool enabled, uint32_t limitWrs, uint64_t limitBytes, DrainFn drain, NotifyFn notify,
                                 WakeOwnersFn wakeOwners)
{
    limit_ = limitWrs;
    limit_bytes_ = limitBytes;
    used_.store(0, std::memory_order_relaxed);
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
    if (!active_.load(std::memory_order_acquire) || waiting_.load(std::memory_order_acquire) == 0) {
        return;
    }
    if (UNLIKELY(!drain_)) {
        return; /* gate open but no drain hook installed (misconfigured Init) */
    }

    std::vector<std::pair<int, uint64_t>> mine;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto self = std::this_thread::get_id();
        for (auto &entry : waiters_) {
            if (entry.second.owner == self) {
                entry.second.wake_pending = false;
                mine.emplace_back(entry.first, entry.second.sockGeneration);
            }
        }
    }
    for (const auto &waiter : mine) {
        if (!drain_(waiter.first, waiter.second)) {
            UnparkSocket(waiter.first, waiter.second);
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

    /* A wake-up is a hint, not a credit reservation: another thread may take the credits before
     * the woken owner runs, and that owner then needs one extra scheduling round to re-park.
     * Wake about 1.5x the affordable demand (plus one spare candidate) so a stolen credit does
     * not stall the chain until the next release. Deduct min(creditBudget, wakeBudget) so a
     * waiter with a larger demand still makes partial progress instead of waiting for its full
     * chain. */
    uint32_t wakeBudget = availableCredit + (availableCredit >> 1) + 1;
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
            entry.second.wake_pending = true;
            wakeBudget -= std::min(entry.second.creditBudget, wakeBudget);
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
         * batch-tail DrainOwnThread settles those waiters. Roll back all marks when the batch
         * hook fails; callbacks always run outside the lock. */
        if (owners.empty()) {
            return;
        }
        if (!wake_owners_(owners)) {
            for (const auto &entry : marked) {
                ClearWakePending(entry.first, entry.second);
            }
        }
        return;
    }
    for (int fd : to_wake) {
        if (notify_(fd) != 0) {
            /* Notification failed: clear the mark so the next release retries. */
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = waiters_.find(fd);
            if (it != waiters_.end()) {
                it->second.wake_pending = false;
            }
        }
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

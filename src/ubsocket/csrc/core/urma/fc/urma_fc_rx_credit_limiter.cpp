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
    if (!enabled_) {
        return demandCreditCount;
    }
    uint32_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        if (used >= limit_) {
            return 0;
        }
        const uint32_t availableCredit = limit_ - used;
        const uint32_t take = (demandCreditCount < availableCredit) ? demandCreditCount : availableCredit;
        if (used_.compare_exchange_weak(used, used + take, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return take;
        }
    }
}

void UrmaFcRxCreditLimiter::ReleaseCredit(uint32_t creditCount) noexcept
{
    if (creditCount == 0 || !enabled_) {
        return;
    }
    uint32_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        /* An underflow is an accounting bug: log an error and clamp to 0, do not crash. */
        if (UNLIKELY(used < creditCount)) {
            UBS_VLOG_ERR("rx credit accounting underflow: used(%u) < release(%u), clamp to 0", used, creditCount);
        }
        const uint32_t next = (used >= creditCount) ? (used - creditCount) : 0;
        if (used_.compare_exchange_weak(used, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
    if (waiting_.load(std::memory_order_acquire) != 0) {
        const uint32_t usedAfter = used_.load(std::memory_order_acquire);
        const uint32_t availableCredit = (usedAfter < limit_) ? (limit_ - usedAfter) : 0;
        if (availableCredit != 0) {
            NotifyOtherThread(availableCredit);
        }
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

void UrmaFcRxCreditLimiter::Init(bool enabled, uint32_t limit, DrainFn drain, NotifyFn notify, WakeOwnersFn wakeOwners)
{
    limit_ = limit;
    used_.store(0, std::memory_order_relaxed);
    drain_ = drain;
    notify_ = notify;
    wake_owners_ = wakeOwners;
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

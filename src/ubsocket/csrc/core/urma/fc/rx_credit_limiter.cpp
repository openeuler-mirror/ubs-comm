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
#include "rx_credit_limiter.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
constexpr uint32_t DEFAULT_CREDIT_LIMIT = 128;
}

RxCreditLimiter &RxCreditLimiter::Instance() noexcept
{
    /*
     * 泄漏式单例: poller 线程不 join, 进程退出期仍可能进入本对象; 首调用构造一次、永不析构,
     * 避免 static destruction 阶段对 mutex/vector 的 use-after-destroy。
     */
    static RxCreditLimiter *instance = new RxCreditLimiter();
    return *instance;
}

uint64_t RxCreditLimiter::NewIdentity() noexcept
{
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void RxCreditLimiter::Configure(bool enabled, uint32_t limit) noexcept
{
    limit_.store(limit != 0 ? limit : DEFAULT_CREDIT_LIMIT, std::memory_order_relaxed);
    used_.store(0, std::memory_order_relaxed);
    enabled_.store(enabled, std::memory_order_release);
}

uint32_t RxCreditLimiter::Acquire(uint32_t want) noexcept
{
    if (!enabled_.load(std::memory_order_relaxed)) {
        return want;
    }
    uint32_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t limit = limit_.load(std::memory_order_relaxed);
        if (used >= limit) {
            return 0;
        }
        const uint32_t available = limit - used;
        const uint32_t take = (want < available) ? want : available;
        if (used_.compare_exchange_weak(used, used + take, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return take;
        }
    }
}

void RxCreditLimiter::Release(uint32_t count) noexcept
{
    if (count == 0 || !enabled_.load(std::memory_order_relaxed)) {
        return;
    }
    uint32_t used = used_.load(std::memory_order_relaxed);
    for (;;) {
        /* 下溢属于记账 bug: 钳到 0, 不崩溃。 */
        const uint32_t next = (used >= count) ? (used - count) : 0;
        if (used_.compare_exchange_weak(used, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
    if (waiting_.load(std::memory_order_acquire) != 0) {
        Pump();
    }
}

void RxCreditLimiter::Park(int fd, uint64_t identity) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &waiter : waiters_) {
        if (waiter.fd == fd) {
            waiter.identity = identity;
            waiter.owner = std::this_thread::get_id();
            waiter.wake_pending = false;
            return;
        }
    }
    waiters_.push_back(Waiter{fd, identity, std::this_thread::get_id(), false});
    waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
}

void RxCreditLimiter::Unpark(int fd, uint64_t identity) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = waiters_.begin(); it != waiters_.end(); ++it) {
        if (it->fd == fd && it->identity == identity) {
            waiters_.erase(it);
            waiting_.store(static_cast<uint32_t>(waiters_.size()), std::memory_order_release);
            return;
        }
    }
}

void RxCreditLimiter::ClearWakePending(int fd, uint64_t identity) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &waiter : waiters_) {
        if (waiter.fd == fd && waiter.identity == identity) {
            waiter.wake_pending = false;
            return;
        }
    }
}

void RxCreditLimiter::SetHooks(DrainFn drain, NotifyFn notify) noexcept
{
    drain_.store(drain, std::memory_order_release);
    notify_.store(notify, std::memory_order_release);
}

void RxCreditLimiter::DrainOwnThread() noexcept
{
    const DrainFn drain = drain_.load(std::memory_order_acquire);
    if (drain == nullptr || waiting_.load(std::memory_order_acquire) == 0) {
        return;
    }
    /* 防重入: drain 回调内部可能再次触发 Release/Pump。 */
    static thread_local bool in_drain = false;
    if (in_drain) {
        return;
    }
    in_drain = true;

    std::vector<Waiter> mine;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto self = std::this_thread::get_id();
        for (auto &waiter : waiters_) {
            if (waiter.owner == self) {
                waiter.wake_pending = false;
                mine.push_back(waiter);
            }
        }
    }
    for (const auto &waiter : mine) {
        if (!drain(waiter.fd, waiter.identity)) {
            Unpark(waiter.fd, waiter.identity);
        }
    }
    in_drain = false;
}

void RxCreditLimiter::Pump() noexcept
{
    const NotifyFn notify = notify_.load(std::memory_order_acquire);
    if (notify == nullptr) {
        return;
    }
    std::vector<int> to_wake;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto &waiter : waiters_) {
            if (!waiter.wake_pending) {
                waiter.wake_pending = true;
                to_wake.push_back(waiter.fd);
            }
        }
    }
    for (int fd : to_wake) {
        if (notify(fd) != 0) {
            /* 通知失败: 清标记, 下次释放再试。 */
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &waiter : waiters_) {
                if (waiter.fd == fd) {
                    waiter.wake_pending = false;
                }
            }
        }
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

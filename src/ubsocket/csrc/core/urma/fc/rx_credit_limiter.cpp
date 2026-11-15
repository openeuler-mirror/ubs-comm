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

#include <algorithm>
#include <new>
#include <utility>

namespace ock {
namespace ubs {
namespace urma {

namespace {
constexpr uint32_t DEFAULT_CREDIT_LIMIT = 128;
}

RxCreditLimiter &RxCreditLimiter::Instance() noexcept
{
    /*
     * 对齐静态存储 + placement new 的泄漏式单例: C++11 全局 operator new 不兑现
     * over-alignment (本类含 alignas(64) 成员), 静态存储的对齐由编译器保证;
     * 首调用构造一次、永不析构, 避免 static destruction 阶段的 use-after-destroy。
     */
    alignas(RxCreditLimiter) static unsigned char storage[sizeof(RxCreditLimiter)];
    static RxCreditLimiter *instance = new (storage) RxCreditLimiter();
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

void RxCreditLimiter::SetHooks(DrainFn drain, NotifyFn notify, WakeOwnersFn wakeOwners) noexcept
{
    drain_.store(drain, std::memory_order_release);
    notify_.store(notify, std::memory_order_release);
    wake_owners_.store(wakeOwners, std::memory_order_release);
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
    const WakeOwnersFn wakeOwners = wake_owners_.load(std::memory_order_acquire);
    if (wakeOwners != nullptr) {
        /* 定向唤醒 (多 poller): 同一属主的多个等待连接只唤醒一次 (owner 聚合去重),
         * waiter 级 wake_pending 去重保证每释放突发每等待者至多一唤; 整体失败回滚
         * 全部标记 (批量钩子无法区分个别失败), 下次释放重试。回调在锁外执行。
         * 跳过释放线程自身的属主: 其名下等待者由本线程批尾的 DrainOwnThread 结算,
         * 自我环回唤醒纯属开销。 */
        const auto self = std::this_thread::get_id();
        std::vector<std::thread::id> owners;
        std::vector<std::pair<int, uint64_t>> marked;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &waiter : waiters_) {
                if (waiter.wake_pending) {
                    continue;
                }
                waiter.wake_pending = true;
                marked.emplace_back(waiter.fd, waiter.identity);
                if (waiter.owner != self && std::find(owners.begin(), owners.end(), waiter.owner) == owners.end()) {
                    owners.push_back(waiter.owner);
                }
            }
        }
        if (owners.empty()) {
            return;
        }
        if (!wakeOwners(owners)) {
            for (const auto &entry : marked) {
                ClearWakePending(entry.first, entry.second);
            }
        }
        return;
    }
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

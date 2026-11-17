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
     * 对齐静态存储 + placement new 的泄漏式单例: C++11 全局 operator new 不兑现
     * over-alignment (本类含 alignas(64) 成员), 静态存储的对齐由编译器保证;
     * 首调用构造一次、永不析构, 避免 static destruction 阶段的 use-after-destroy。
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
        const uint32_t available = limit_ - used;
        const uint32_t take = (demandCreditCount < available) ? demandCreditCount : available;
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
        /* 下溢属于记账 bug: 打错误日志并钳到 0, 不崩溃。 */
        if (UNLIKELY(used < creditCount)) {
            UBS_VLOG_ERR("rx credit accounting underflow: used(%u) < release(%u), clamp to 0", used, creditCount);
        }
        const uint32_t next = (used >= creditCount) ? (used - creditCount) : 0;
        if (used_.compare_exchange_weak(used, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
    if (waiting_.load(std::memory_order_acquire) != 0) {
        NotifyOtherThread();
    }
}

void UrmaFcRxCreditLimiter::ParkSocket(int fd, uint64_t sockGeneration) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto &waiter = waiters_[fd];
    waiter.sockGeneration = sockGeneration;
    waiter.owner = std::this_thread::get_id();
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
    limit_ = limit;
    used_.store(0, std::memory_order_relaxed);
    drain_ = drain;
    notify_ = notify;
    wake_owners_ = wakeOwners;
    enabled_ = enabled;
    /* 装钩子即开门: 仅 enabled 时开门; disabled 时门保持关闭, 读者全部早退。 */
    active_.store(enabled, std::memory_order_release);
}

void UrmaFcRxCreditLimiter::Deactivate() noexcept
{
    /* teardown 关门: 最先执行, 所有读者立即早退; 钩子指针保持安装态不清零。 */
    active_.store(false, std::memory_order_release);
}

void UrmaFcRxCreditLimiter::DrainOwnThread() noexcept
{
    if (!active_.load(std::memory_order_acquire) || waiting_.load(std::memory_order_acquire) == 0) {
        return;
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

void UrmaFcRxCreditLimiter::NotifyOtherThread() noexcept
{
    if (!active_.load(std::memory_order_acquire)) {
        return;
    }
    if (wake_owners_) {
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
            for (auto &entry : waiters_) {
                if (entry.second.wake_pending) {
                    continue;
                }
                entry.second.wake_pending = true;
                marked.emplace_back(entry.first, entry.second.sockGeneration);
                if (entry.second.owner != self &&
                    std::find(owners.begin(), owners.end(), entry.second.owner) == owners.end()) {
                    owners.push_back(entry.second.owner);
                }
            }
        }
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
    if (!notify_) {
        return;
    }
    std::vector<int> to_wake;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto &entry : waiters_) {
            if (!entry.second.wake_pending) {
                entry.second.wake_pending = true;
                to_wake.push_back(entry.first);
            }
        }
    }
    for (int fd : to_wake) {
        if (notify_(fd) != 0) {
            /* 通知失败: 清标记, 下次释放再试。 */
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

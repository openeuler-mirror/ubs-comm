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
#ifndef UBS_COMM_URMA_FC_RX_CREDIT_LIMITER_H
#define UBS_COMM_URMA_FC_RX_CREDIT_LIMITER_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace ock {
namespace ubs {
namespace urma {

/*
 * 进程级在途 READ WR 信用限流器（最小集）。
 *
 * 全进程共享一个信用池: 接收侧为大消息发起的 RDMA READ WR 总数不超过 limit。
 * 单条消息的 READ 链超过剩余信用时按批提交: 每批以带 completion 的尾 WR 收尾,
 * 其 CQE 归还该批信用并驱动下一批/唤醒其他等待连接。
 *
 * 等待表以 (fd, identity) 为键, identity 为全进程单调递增的连接令牌, 防止 fd 复用
 * 后误删/误唤醒新连接的条目。等待表只做机制, 具体"排空某个连接"的动作经注册的回调
 * 落地 (fc_event_adapter 负责把回调接到 socket/事件层), 因此本组件不依赖任何 core 头文件。
 *
 * 回调契约:
 *  - drain(fd, identity): 校验 identity 后排空该连接 parked 的 READ 链; 返回 false 表示
 *    fd 已失效/易主, 调用方会注销该等待条目。必须在连接自身的执行线程上调用。
 *  - notify(fd): 通知读侧有新数据/信用可推进 (EPOLL 模式); 返回非 0 表示通知失败,
 *    后续释放可以重试。POLLER 模式不注册 (由 poller 自身 1ms 超时兜底)。
 */
class RxCreditLimiter {
public:
    /* 注意: 生产代码按 C++11 编译, 函数类型不能带 noexcept (C++17 才进入类型系统)。 */
    using DrainFn = bool (*)(int fd, uint64_t identity);
    using NotifyFn = int (*)(int fd);

    static RxCreditLimiter &Instance() noexcept;

    /* 全进程单调递增的连接令牌。 */
    static uint64_t NewIdentity() noexcept;

    /* startup-only: 设定开关与初始上限, 先于任何流量调用。 */
    void Configure(bool enabled, uint32_t limit) noexcept;

    bool Enabled() const noexcept
    {
        return enabled_.load(std::memory_order_relaxed);
    }

    /* 申请 want 个信用, 返回实际授予量 [0, want]; 0 表示信用耗尽。关闭时直接授予 want。 */
    uint32_t Acquire(uint32_t want) noexcept;

    /* 归还 count 个信用; 有等待者时触发唤醒。 */
    void Release(uint32_t count) noexcept;

    /* 注册/注销一个连接 (幂等; 同 fd 覆盖为新 identity 与当前线程为 owner)。 */
    void Park(int fd, uint64_t identity) noexcept;
    void Unpark(int fd, uint64_t identity) noexcept;

    /* 清除唤醒去重标记 (执行线程开始排空时调用, 使后续释放可以再次唤醒)。 */
    void ClearWakePending(int fd, uint64_t identity) noexcept;

    bool HasWaiters() const noexcept
    {
        return waiting_.load(std::memory_order_acquire) != 0;
    }

    void SetHooks(DrainFn drain, NotifyFn notify) noexcept;

    /* 在当前线程上排空"属主为本线程"的等待连接 (poller/read 线程的批尾调用)。 */
    void DrainOwnThread() noexcept;

    /* 有信用释放时唤醒等待者 (仅 notify 钩子存在时生效)。 */
    void Pump() noexcept;

private:
    struct Waiter {
        int fd;
        uint64_t identity;
        std::thread::id owner;
        bool wake_pending;
    };

    RxCreditLimiter() = default;

    /* 高频 CAS 的启用标记与计数独占一行, 避免与下面的 mutex_/waiters_ 伪共享。 */
    alignas(64) std::atomic<bool> enabled_{false};
    std::atomic<uint32_t> used_{0};
    std::atomic<uint32_t> limit_{0};
    std::atomic<uint32_t> waiting_{0};
    std::atomic<DrainFn> drain_{nullptr};
    std::atomic<NotifyFn> notify_{nullptr};
    /* Park/Unpark/DrainOwnThread 的串行化点: 与上面热计数分行, 减少 CAS 打脏。 */
    alignas(64) std::mutex mutex_;
    std::vector<Waiter> waiters_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_RX_CREDIT_LIMITER_H

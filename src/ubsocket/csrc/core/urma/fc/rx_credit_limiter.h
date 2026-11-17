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
 *    后续释放可以重试。POLLER 模式不注册 (由 poller 的周期超时兜底, 见 FcEventPollWaitMs)。
 */
class RxCreditLimiter {
public:
    /* 注意: 生产代码按 C++11 编译, 函数类型不能带 noexcept (C++17 才进入类型系统)。 */
    using DrainFn = bool (*)(int fd, uint64_t identity);
    using NotifyFn = int (*)(int fd);
    /* POLLER 模式定向唤醒: owners 已按去重聚合; 返回 false 表示至少一个未送达,
     * 调用方回滚唤醒标记待下次释放重试。 */
    using WakeOwnersFn = bool (*)(const std::vector<std::thread::id> &owners);

    static RxCreditLimiter &Instance() noexcept;

    /* 全进程单调递增的连接令牌。 */
    static uint64_t NewIdentity() noexcept;

    /* startup-only: 设定开关与初始上限 (limit 由 UrmaSetting 校验为 [64, 32K], 直接采用)。
     * 必须在所有 poller/连接线程启动前调用 (见 UrmaBackend::Init step2.5), 之后这两个值
     * 只读, 故用普通成员。 */
    void Configure(bool enabled, uint32_t limit) noexcept;

    bool Enabled() const noexcept
    {
        return enabled_;
    }

    /* 申请 want 个信用, 返回实际授予量 [0, want]; 0 表示信用耗尽。关闭时直接授予 want。 */
    uint32_t Acquire(uint32_t want) noexcept;

    /* 归还 count 个信用; 有等待者时触发唤醒。 */
    void Release(uint32_t count) noexcept;

    /* 注册/注销一个连接 (幂等; 同 fd 覆盖为新 identity 与当前线程为 owner)。
     * 契约: Park 必须在"能排空该连接的执行线程"上调用 (POLLER 模式为属主 poller
     * 线程)——定向唤醒依赖 owner 命中 poller; 在其他线程 Park 将导致唤醒永不
     * 命中, 只剩空闲节拍兜底。 */
    void Park(int fd, uint64_t identity) noexcept;
    void Unpark(int fd, uint64_t identity) noexcept;

    /* 清除唤醒去重标记 (执行线程开始排空时调用, 使后续释放可以再次唤醒)。 */
    void ClearWakePending(int fd, uint64_t identity) noexcept;

    bool HasWaiters() const noexcept
    {
        return waiting_.load(std::memory_order_acquire) != 0;
    }

    void SetHooks(DrainFn drain, NotifyFn notify, WakeOwnersFn wakeOwners) noexcept;

    /* 在当前线程上排空"属主为本线程"的等待连接 (poller/read 线程的批尾调用)。 */
    void DrainOwnThread() noexcept;

    /* 有信用释放时唤醒等待者: 注册了 wakeOwners 则按属主定向聚合唤醒
     * (POLLER 多 poller), 否则按 fd 逐个通知读侧 (EPOLL); 两者皆空为 no-op。 */
    void Pump() noexcept;

private:
    struct Waiter {
        int fd;
        uint64_t identity;
        std::thread::id owner;
        bool wake_pending;
    };

    RxCreditLimiter() = default;

    /* enabled_/limit_ 只由 Configure 在启动期写入 (早于任何 poller/连接线程), 此后只读,
     * 故用普通成员。本行与下面的 mutex_/waiters_ 分开, 避免伪共享; used_ 是唯一的跨线程
     * 记账点, waiting_ 供无锁路径判断是否需要唤醒, 两者必须 atomic。 */
    alignas(64) bool enabled_{false};
    std::atomic<uint32_t> used_{0};
    uint32_t limit_{0};
    std::atomic<uint32_t> waiting_{0};
    std::atomic<DrainFn> drain_{nullptr};
    std::atomic<NotifyFn> notify_{nullptr};
    std::atomic<WakeOwnersFn> wake_owners_{nullptr};
    /* Park/Unpark/DrainOwnThread 的串行化点: 与上面热计数分行, 减少 CAS 打脏。 */
    alignas(64) std::mutex mutex_;
    std::vector<Waiter> waiters_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_RX_CREDIT_LIMITER_H

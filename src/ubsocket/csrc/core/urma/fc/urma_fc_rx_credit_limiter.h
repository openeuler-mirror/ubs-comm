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
#ifndef UBS_COMM_URMA_FC_FLOW_CONTROL_LIMITER_H
#define UBS_COMM_URMA_FC_FLOW_CONTROL_LIMITER_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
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
 * 等待表以 fd 为键, 表项携带 sockGeneration —— 取自 UrmaSocket 的 cqe_generation_
 * 字段的 fd 世代号, 防止 fd 复用后误删/误唤醒新连接的条目。等待表只做机制,
 * 具体"排空某个连接"的动作经注册的回调落地 (flow_control_adapter 负责把回调接到
 * socket/事件层), 因此本组件不依赖任何 core 头文件。
 *
 * 回调契约:
 *  - drain(fd, sockGeneration): 校验 sockGeneration 后排空该连接 parked 的 READ 链;
 *    返回 false 表示 fd 已失效/易主, 调用方会注销该等待条目。必须在连接自身的执行
 *    线程上调用。
 *  - notify(fd): 通知读侧有新数据/信用可推进 (EPOLL 模式); 返回非 0 表示通知失败,
 *    后续释放可以重试。POLLER 模式不注册 (由 poller 的周期超时兜底, 见 FcEventPollWaitMs)。
 */
class UrmaFcRxCreditLimiter {
public:
    /* POLLER 模式定向唤醒: owners 已按去重聚合; 返回 false 表示至少一个未送达,
     * 调用方回滚唤醒标记待下次释放重试。 */
    using DrainFn = std::function<bool(int fd, uint64_t sockGeneration)>;
    using NotifyFn = std::function<int(int fd)>;
    using WakeOwnersFn = std::function<bool(const std::vector<std::thread::id> &owners)>;

    static UrmaFcRxCreditLimiter &Instance() noexcept;

    /* startup-only 一次性完成: 设定开关/上限 + 安装三个钩子并开门 (active_ 置 enabled,
     * disabled 时门保持关闭)。必须在所有 poller/连接线程启动前调用 (见 UrmaBackend::Init
     * step2.5), 此后 enabled_/limit_ 与三个钩子指针只读, 故用普通成员。 */
    void Init(bool enabled, uint32_t limit, DrainFn drain, NotifyFn notify, WakeOwnersFn wakeOwners);

    bool Enabled() const noexcept
    {
        return enabled_;
    }

    /* 申请 demandCreditCount 个信用, 返回实际授予量 [0, demandCreditCount]; 0 表示信用耗尽。
     * 关闭时直接授予 demandCreditCount。 */
    uint32_t AcquireCredit(uint32_t demandCreditCount) noexcept;

    /* 归还 creditCount 个信用; 有等待者时触发唤醒。 */
    void ReleaseCredit(uint32_t creditCount) noexcept;

    /* 注册/注销一个连接 (幂等; 同 fd 覆盖为新 sockGeneration 与当前线程为 owner)。
     * 契约: ParkSocket 必须在"能排空该连接的执行线程"上调用 (POLLER 模式为属主 poller
     * 线程)——定向唤醒依赖 owner 命中 poller; 在其他线程 Park 将导致唤醒永不
     * 命中, 只剩空闲节拍兜底。 */
    void ParkSocket(int fd, uint64_t sockGeneration) noexcept;
    void UnparkSocket(int fd, uint64_t sockGeneration) noexcept;

    /* 清除唤醒去重标记 (执行线程开始排空时调用, 使后续释放可以再次唤醒)。 */
    void ClearWakePending(int fd, uint64_t sockGeneration) noexcept;

    bool HasWaiters() const noexcept
    {
        return waiting_.load(std::memory_order_acquire) != 0;
    }

    /* teardown 关门: UnInit 最先调用, 使所有读者 (DrainOwnThread/NotifyOtherThread/
     * 适配层的 WakeOwnersHook) 立即早退; 钩子指针保持安装态不清零。 */
    void Deactivate() noexcept;

    bool Active() const noexcept
    {
        return active_.load(std::memory_order_acquire);
    }

    /* 在当前线程上排空"属主为本线程"的等待连接 (poller/read 线程的批尾调用)。 */
    void DrainOwnThread() noexcept;

    /* 有信用释放时唤醒等待者: 注册了 wakeOwners 则按属主定向聚合唤醒
     * (POLLER 多 poller), 否则按 fd 逐个通知读侧 (EPOLL); 两者皆空为 no-op。 */
    void NotifyOtherThread() noexcept;

private:
    struct Waiter {
        uint64_t sockGeneration{0};
        std::thread::id owner{};
        bool wake_pending{false};
    };

    UrmaFcRxCreditLimiter() = default;

    /* enabled_/limit_ 只由 Init 在启动期写入 (早于任何 poller/连接线程), 此后只读,
     * 故用普通成员。与下面的 mutex_/waiters_ 分行避免伪共享 (分隔由 mutex_ 上的 alignas
     * 实现); used_ 是唯一的跨线程记账点, waiting_ 供无锁路径判断是否需要唤醒, 两者必须
     * atomic。 */
    bool enabled_{false};
    std::atomic<uint32_t> used_{0};
    uint32_t limit_{0};
    std::atomic<uint32_t> waiting_{0};
    /* 三个钩子在 Init 一次性安装 (早于任何 poller/连接线程), 此后只读——普通成员
     * 即可; 摘除不再置空指针, 由下方 active_ 门闸承担 (避免 teardown 写与活读者的竞争)。 */
    DrainFn drain_{};
    NotifyFn notify_{};
    WakeOwnersFn wake_owners_{};
    /* 运行期唯一门闸: Init 装钩子时开门, UnInit 最先关门 (Deactivate)。
     * 读者 (DrainOwnThread/NotifyOtherThread/适配层的 WakeOwnersHook) 首行检查,
     * 关闭即早退——替代旧方案的钩子指针置空。 */
    std::atomic<bool> active_{false};
    /* ParkSocket/UnparkSocket/NotifyOtherThread/DrainOwnThread 的串行化点: 与上面热计数分行,
     * 减少 CAS 打脏。 */
    alignas(64) std::mutex mutex_;
    std::unordered_map<int, Waiter> waiters_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_FLOW_CONTROL_LIMITER_H

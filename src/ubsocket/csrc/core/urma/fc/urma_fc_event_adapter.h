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
#ifndef UBS_COMM_URMA_FC_FLOW_CONTROL_ADAPTER_H
#define UBS_COMM_URMA_FC_FLOW_CONTROL_ADAPTER_H

#include <cstdint>
#include <thread>
#include <vector>

#include "core/urma/urma_poller_agg.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * 流控事件适配器: fc/ 内唯一允许感知宿主 socket/事件层的组件。
 * 三类回调的落地:
 *  - drain: 按 (fd, sockGeneration) 定位 UrmaSocket 与 UrmaRxOps, 排空其 parked READ 链;
 *  - notify: 通知读侧 (EPOLL 模式);
 *  - wakeOwners: 定向唤醒属主 poller (POLLER 多 poller 模式, 经
 *    UrmaAggPollerSet::WakeOwners, 依托 poller 的环回唤醒通道)。
 * 另提供 poller 空闲节拍配置与回调: GetPollerWaitTimeoutMs 在启动时直接取值,
 * PollerWaitTimeoutTick 经启动选项注册——poller 自身不感知流控。Init 在
 * UrmaBackend::Init 的 step2.5 调用 (模式裁决 + limiter 开关/上限/钩子一次性设定,
 * 必须早于 InitPollerSet——节拍快照与普通成员写都依赖此次序); AttachPollerSet 在
 * InitPollerSet 之后调用 (强引用接管 poller set, 永不清零); UnInit 在 UnInitInner
 * 早期调用 (先于停 poller)——只关 limiter 的 active_ 门闸, 钩子与 poller set 引用
 * 保持安装/持有态不清零, 拆链期的信用归还经门闸早退, 不再回调到 socket 层。
 */

/*
 * Poller 等待超时策略 (毫秒): 流控开启的 POLLER 模式用有界兜底——跨线程归还的
 * 信用在唤醒通道送达失败时, 保证属主 poller 最迟一个超时周期醒来排空其等待者;
 * 其余场景 (EPOLL 模式有 notify 钩子 / 流控关闭无等待者) 无限期阻塞, 空闲零唤醒。
 */
int32_t FcEventPollWaitMs(bool fcEnabled) noexcept;
class UrmaFcEventAdapter {
public:
    static void Init() noexcept;
    /* 强引用接管 poller set (InitPollerSet 之后调用, 与宿主共享所有权, 永不清零)。 */
    static void AttachPollerSet(const UrmaAggPollerSetPtr &pollerSet) noexcept;
    static void UnInit() noexcept;

    static bool DrainHook(int fd, uint64_t sockGeneration) noexcept;
    static int NotifyHook(int fd) noexcept;
    static bool WakeOwnersHook(const std::vector<std::thread::id> &owners) noexcept;

    /* poller 空闲节拍: 启动时获取等待超时, 并注册超时动作 (见 urma_poller_agg.h)。 */
    static int32_t GetPollerWaitTimeoutMs() noexcept;
    static void PollerWaitTimeoutTick() noexcept;

private:
    /* poller set 的强引用持有者 (全时段): Init 时设置, 此后永不清零——与宿主共享
     * 所有权, teardown 由 limiter 的 active_ 门闸兜底 (WakeOwnersHook 首行查门闸),
     * 不再依赖宿主成员的析构顺序。 */
    static UrmaAggPollerSetPtr pollerSetKeeper_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_FLOW_CONTROL_ADAPTER_H

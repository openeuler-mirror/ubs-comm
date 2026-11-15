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
#ifndef UBS_COMM_URMA_FC_EVENT_ADAPTER_H
#define UBS_COMM_URMA_FC_EVENT_ADAPTER_H

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace ock {
namespace ubs {
namespace urma {

class UrmaAggPollerSet;

/*
 * 流控事件适配器: fc/ 内唯一允许感知宿主 socket/事件层的组件。
 * 三类回调的落地:
 *  - drain: 按 (fd, identity) 定位 UrmaSocket 与 UrmaRxOps, 排空其 parked READ 链;
 *  - notify: 通知读侧 (EPOLL 模式);
 *  - wakeOwners: 定向唤醒属主 poller (POLLER 多 poller 模式, 经
 *    UrmaAggPollerSet::WakeOwners, 依托 poller 的环回唤醒通道)。
 * 另提供 poller 空闲节拍回调 (PollerWaitTimeoutMs/PollerWaitTimeoutTick), 由宿主
 * 经启动选项注册进 poller——poller 自身不感知流控。Init 在 UrmaBackend::Init 中、
 * poller set 就绪后调用一次; UnInit 在 UnInitInner 早期调用 (先于停 poller, 摘除
 * 全部钩子, 避免拆链期的信用归还再回调到 socket 层)。
 */

/*
 * Poller 等待超时策略 (毫秒): 流控开启的 POLLER 模式用有界兜底——跨线程归还的
 * 信用在唤醒通道送达失败时, 保证属主 poller 最迟一个超时周期醒来排空其等待者;
 * 其余场景 (EPOLL 模式有 notify 钩子 / 流控关闭无等待者) 无限期阻塞, 空闲零唤醒。
 */
int32_t FcEventPollWaitMs(bool fcEnabled) noexcept;
class FcEventAdapter {
public:
    static void Init(UrmaAggPollerSet *pollerSet) noexcept;
    static void UnInit() noexcept;

    static bool DrainHook(int fd, uint64_t identity) noexcept;
    static int NotifyHook(int fd) noexcept;
    static bool WakeOwnersHook(const std::vector<std::thread::id> &owners) noexcept;

    /* poller 空闲节拍回调 (经 UrmaPollerTickHooks 注册, 见 urma_poller_agg.h)。 */
    static int32_t PollerWaitTimeoutMs() noexcept;
    static void PollerWaitTimeoutTick() noexcept;

private:
    static std::atomic<UrmaAggPollerSet *> pollerSet_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_EVENT_ADAPTER_H

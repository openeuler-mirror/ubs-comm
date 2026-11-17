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
#include "urma_fc_event_adapter.h"

#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_socket.h"
#include "core/urma/urma_data_rx_ops.h"
#include "core/urma/urma_poller_agg.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "urma_fc_rx_credit_limiter.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* fd 可能已被关闭并复用: 任何回调都只作用于"仍是当初注册的那条 URMA 连接"。 */
ALWAYS_INLINE bool IsUrmaSocket(const SocketPtr &sock) noexcept
{
    return sock != nullptr && sock->Type() == SocketType::SOCK_TYPE_URMA;
}
} // namespace

/* poller set 强引用持有者: Init 设置后永不清零 (泄漏式, 静态析构阶段不触发释放,
     * 进程退出顺序不可知也无碍); teardown 由 active_ 门闸兜底, 不再依赖此指针置空。 */
UrmaAggPollerSetPtr UrmaFcEventAdapter::pollerSetKeeper_{};

void UrmaFcEventAdapter::Init() noexcept
{
    /* 模式裁决: 仅 rx_fc 生效; tx_rx_fc 预留未支持, 按关闭处理并告警; busy_poll 不支持
     * (poller 不阻塞等待, 跨线程恢复路径不成立), 强制关闭并告警; 多 poller 线程 (多
     * device/context) 已支持: 信用跨线程归还时定向唤醒属主 poller (见 WakeOwnersHook),
     * 空闲节拍兜底见 GetPollerWaitTimeoutMs。 */
    bool fc_enabled = UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::RX_FC;
    if (UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::TX_RX_FC) {
        UBS_VLOG_WARN("flow control mode tx_rx_fc is not supported yet, run without flow control");
        fc_enabled = false;
    }
    if (fc_enabled && UrmaSetting::UBS_POLLER_BUSY_POLLING) {
        UBS_VLOG_WARN("rx read-credit flow control is disabled under busy polling");
        fc_enabled = false;
    }
    /* 一次性设定开关/上限并安装钩子开门。EPOLL 模式: 读侧驱动, notify 唤醒连接读线程;
     * POLLER 模式: poller 驱动, 多 poller 时定向唤醒属主 poller (其 parked 链只由属主
     * 线程推进)。disabled 时门保持关闭: DrainOwnThread 与 Release->NotifyOtherThread
     * 直接早退, 热路径零额外开销。 */
    if (UrmaSetting::UBS_EPOLL_MODE == EPOLL) {
        UrmaFcRxCreditLimiter::Instance().Init(fc_enabled, UrmaSetting::UBS_RX_CREDIT_READ_WRS, &DrainHook, &NotifyHook,
                                               nullptr);
    } else {
        UrmaFcRxCreditLimiter::Instance().Init(fc_enabled, UrmaSetting::UBS_RX_CREDIT_READ_WRS, &DrainHook, nullptr,
                                               &WakeOwnersHook);
    }
    if (fc_enabled) {
        UBS_VLOG_DEBUG("rx read-credit flow control enabled, limit(%u)", UrmaSetting::UBS_RX_CREDIT_READ_WRS);
    }
}

void UrmaFcEventAdapter::AttachPollerSet(const UrmaAggPollerSetPtr &pollerSet) noexcept
{
    /* 时序契约: 在 UrmaBackend::InitPollerSet 之后调用 (set 已就绪)。适配层以强引用
     * 接管 poller set, 此后永不清零; teardown 由 active_ 门闸兜底。 */
    pollerSetKeeper_ = pollerSet;
}

void UrmaFcEventAdapter::UnInit() noexcept
{
    /* teardown 退化为关一个门: 最先关门, 所有读者 (含任意线程的 WakeOwnersHook)
     * 立即早退; 三个钩子指针与 poller set 强引用保持安装/持有态不清零。 */
    UrmaFcRxCreditLimiter::Instance().Deactivate();
}

bool UrmaFcEventAdapter::DrainHook(int fd, uint64_t sockGeneration) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return false;
    }
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    auto *rx = urma_sock->GetUrmaRxOps();
    if (UNLIKELY(rx == nullptr) || urma_sock->SockGeneration() != sockGeneration) {
        return false;
    }
    rx->FcDrainParkedReads(sock);
    return true;
}

int UrmaFcEventAdapter::NotifyHook(int fd) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return -1;
    }
    return RefStaticCastToRaw<UrmaSocket>(sock)->NotifySocketReadable();
}

bool UrmaFcEventAdapter::WakeOwnersHook(const std::vector<std::thread::id> &owners) noexcept
{
    if (!UrmaFcRxCreditLimiter::Instance().Active()) {
        return false; /* 门闸已关 (teardown): 不再触达 poller set */
    }
    return pollerSetKeeper_->WakeOwners(owners);
}

int32_t FcEventPollWaitMs(bool fcEnabled) noexcept
{
    if (fcEnabled && UrmaSetting::UBS_EPOLL_MODE == POLLER) {
        return 200; /* POLLER + 流控: 有界兜底 (见头文件注释) */
    }
    return -1;
}

int32_t UrmaFcEventAdapter::GetPollerWaitTimeoutMs() noexcept
{
    /* 见 FcEventPollWaitMs: 流控开启的 POLLER 模式有界兜底, 其余无限期。 */
    return FcEventPollWaitMs(UrmaFcRxCreditLimiter::Instance().Enabled());
}

void UrmaFcEventAdapter::PollerWaitTimeoutTick() noexcept
{
    /* 超时兜底: 推进属主为本线程的等待连接, 无等待者时近零开销早退。
     * poller 经注册的钩子调用本函数, 自身不感知流控。 */
    UrmaFcRxCreditLimiter::Instance().DrainOwnThread();
}

} // namespace urma
} // namespace ubs
} // namespace ock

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
#include "fc_event_adapter.h"

#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_socket.h"
#include "core/urma/urma_data_rx_ops.h"
#include "core/urma/urma_poller_agg.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "rx_credit_limiter.h"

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

std::atomic<UrmaAggPollerSet *> FcEventAdapter::pollerSet_{nullptr};

void FcEventAdapter::Init(UrmaAggPollerSet *pollerSet) noexcept
{
    pollerSet_.store(pollerSet, std::memory_order_release);
    /* 关闭态不装钩子: DrainOwnThread 与 Release->Pump 直接早退, 热路径零额外开销。 */
    if (!RxCreditLimiter::Instance().Enabled()) {
        return;
    }
    /* EPOLL 模式: 读侧驱动, notify 唤醒连接读线程; POLLER 模式: poller 驱动,
     * 多 poller 时定向唤醒属主 poller (其 parked 链只由属主线程推进)。 */
    if (UrmaSetting::UBS_EPOLL_MODE == EPOLL) {
        RxCreditLimiter::Instance().SetHooks(&DrainHook, &NotifyHook, nullptr);
    } else {
        RxCreditLimiter::Instance().SetHooks(&DrainHook, nullptr, &WakeOwnersHook);
    }
}

void FcEventAdapter::UnInit() noexcept
{
    RxCreditLimiter::Instance().SetHooks(nullptr, nullptr, nullptr);
    pollerSet_.store(nullptr, std::memory_order_release);
}

bool FcEventAdapter::DrainHook(int fd, uint64_t identity) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return false;
    }
    auto *rx = RefStaticCastToRaw<UrmaSocket>(sock)->GetUrmaRxOps();
    if (UNLIKELY(rx == nullptr) || rx->Identity() != identity) {
        return false;
    }
    rx->DrainParkedReads(sock);
    return true;
}

int FcEventAdapter::NotifyHook(int fd) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return -1;
    }
    return RefStaticCastToRaw<UrmaSocket>(sock)->NotifySocketReadable();
}

bool FcEventAdapter::WakeOwnersHook(const std::vector<std::thread::id> &owners) noexcept
{
    UrmaAggPollerSet *set = pollerSet_.load(std::memory_order_acquire);
    if (UNLIKELY(set == nullptr)) {
        return false;
    }
    return set->WakeOwners(owners);
}

int32_t FcEventPollWaitMs(bool fcEnabled) noexcept
{
    if (fcEnabled && UrmaSetting::UBS_EPOLL_MODE == POLLER) {
        return 200; /* POLLER + 流控: 有界兜底 (见头文件注释) */
    }
    return -1;
}

int32_t FcEventAdapter::GetPollerWaitTimeoutMs() noexcept
{
    /* 见 FcEventPollWaitMs: 流控开启的 POLLER 模式有界兜底, 其余无限期。 */
    return FcEventPollWaitMs(RxCreditLimiter::Instance().Enabled());
}

void FcEventAdapter::PollerWaitTimeoutTick() noexcept
{
    /* 超时兜底: 推进属主为本线程的等待连接, 无等待者时近零开销早退。
     * poller 经注册的钩子调用本函数, 自身不感知流控。 */
    RxCreditLimiter::Instance().DrainOwnThread();
}

} // namespace urma
} // namespace ubs
} // namespace ock

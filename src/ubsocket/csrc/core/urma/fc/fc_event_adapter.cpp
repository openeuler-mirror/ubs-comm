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

void FcEventAdapter::Init() noexcept
{
    /* 关闭态不装钩子: DrainOwnThread 与 Release->Pump 直接早退, 热路径零额外开销。 */
    if (!RxCreditLimiter::Instance().Enabled()) {
        return;
    }
    /* POLLER 模式只有单个 poller 线程 (多线程时 Init 已禁用流控), parked 链由 HandleCqe 批尾
     * DrainOwnThread 推进, 不需要 notify 钩子; EPOLL 模式还需要 notify 唤醒连接读线程。 */
    if (UrmaSetting::UBS_EPOLL_MODE == EPOLL) {
        RxCreditLimiter::Instance().SetHooks(&DrainHook, &NotifyHook);
    } else {
        RxCreditLimiter::Instance().SetHooks(&DrainHook, nullptr);
    }
}

void FcEventAdapter::UnInit() noexcept
{
    RxCreditLimiter::Instance().SetHooks(nullptr, nullptr);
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

} // namespace urma
} // namespace ubs
} // namespace ock

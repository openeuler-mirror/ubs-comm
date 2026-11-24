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
/* An fd may have been closed and reused: every callback acts only on the connection that is
 * still the originally registered URMA one. */
ALWAYS_INLINE bool IsUrmaSocket(const SocketPtr &sock) noexcept
{
    return sock != nullptr && sock->Type() == SocketType::SOCK_TYPE_URMA;
}
} // namespace

/* Strong-reference holder of the poller set: set at Init and never cleared afterwards
 * (leaky - static destruction never releases it, so an exit with unknowable ordering cannot
 * destroy a poller set still referenced by an in-flight wake); teardown is covered by the
 * active_ gate, no longer relying on nulling this pointer. */
UrmaAggPollerSetPtr UrmaFcEventAdapter::pollerSetKeeper_{};

void UrmaFcEventAdapter::Init()
{
    /* Mode arbitration: only rx_fc takes effect; tx_rx_fc is reserved and unsupported,
     * treated as disabled with a warning; busy_poll is unsupported (the poller never blocks,
     * so the cross-thread resume path cannot work) - force-disable with a warning;
     * multi-poller threads (multiple devices/contexts) are supported: credits released on
     * another thread wake the owner poller directly (see WakeOwnersHook), with the bounded
     * idle tick as the fallback. */
    bool fc_enabled = UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::RX_FC;
    if (UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::TX_RX_FC) {
        UBS_VLOG_WARN("flow control mode tx_rx_fc is not supported yet, run without flow control");
        fc_enabled = false;
    }
    if (fc_enabled && UrmaSetting::UBS_POLLER_BUSY_POLLING) {
        UBS_VLOG_WARN("rx read-credit flow control is disabled under busy polling");
        fc_enabled = false;
    }
    /* One-shot setup of switch/limit plus hook installation opening the gate. EPOLL mode:
     * read-side driven, notify wakes the connection read thread; POLLER mode: poller driven,
     * multi-poller wakes the owner poller directly (its parked chains only ever advance on
     * the owner thread). When disabled the gate stays closed: DrainOwnThread and
     * ReleaseCredit->NotifyOtherThread exit early, keeping the hot path zero-overhead. */
    if (UrmaSetting::UBS_EPOLL_MODE == EPOLL) {
        UrmaFcRxCreditLimiter::Instance().Init(fc_enabled, UrmaSetting::UBS_RX_CREDIT_READ_WRS,
                                               UrmaSetting::UBS_RX_CREDIT_BYTES, &DrainHook, &NotifyHook, nullptr);
    } else {
        UrmaFcRxCreditLimiter::Instance().Init(fc_enabled, UrmaSetting::UBS_RX_CREDIT_READ_WRS,
                                               UrmaSetting::UBS_RX_CREDIT_BYTES, &DrainHook, nullptr, &WakeOwnersHook);
    }
    UrmaFcRxCreditLimiter::Instance().SetStatEnabled(UrmaSetting::UBS_FC_STAT_ENABLE);
    if (fc_enabled) {
        UBS_VLOG_INFO("rx read-credit flow control enabled, limit(%u wrs, %llu KB)",
                      UrmaSetting::UBS_RX_CREDIT_READ_WRS,
                      static_cast<unsigned long long>(UrmaSetting::UBS_RX_CREDIT_BYTES) / 1024ULL);
    }
}

void UrmaFcEventAdapter::AttachPollerSet(const UrmaAggPollerSetPtr &pollerSet) noexcept
{
    /* Timing contract: called after UrmaBackend::InitPollerSet (the set is ready). The
     * adapter takes the poller set by strong reference and never clears it afterwards;
     * teardown is covered by the active_ gate. */
    pollerSetKeeper_ = pollerSet;
}

void UrmaFcEventAdapter::UnInit() noexcept
{
    /* teardown degrades to closing one gate: it runs first, so every reader (including the
     * WakeOwnersHook on arbitrary threads) exits immediately; the three hook pointers and
     * the poller set reference stay installed/held and are never cleared. */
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
    if (!UrmaFcRxCreditLimiter::Instance().Active() || pollerSetKeeper_ == nullptr) {
        return false; /* gate closed (teardown) or poller set not attached: never touch it */
    }
    return pollerSetKeeper_->WakeOwners(owners);
}

int32_t FcEventPollWaitMs(bool fcEnabled) noexcept
{
    if (fcEnabled && UrmaSetting::UBS_EPOLL_MODE == POLLER) {
        return 200; /* POLLER + flow control: bounded fallback (see the header comment) */
    }
    return -1;
}

int32_t UrmaFcEventAdapter::GetPollerWaitTimeoutMs() noexcept
{
    /* See FcEventPollWaitMs: POLLER mode with flow control uses a bounded fallback,
     * everything else blocks indefinitely. */
    return FcEventPollWaitMs(UrmaFcRxCreditLimiter::Instance().Enabled());
}

void UrmaFcEventAdapter::PollerWaitTimeoutTick() noexcept
{
    /* Timeout fallback: return this thread's cached credits (an idle thread's shard must not
     * delay a waiter elsewhere), then drain waiting connections owned by this thread. */
    UrmaFcRxCreditLimiter::Instance().ShardFlushThread();
    UrmaFcRxCreditLimiter::Instance().DrainOwnThread();
}

} // namespace urma
} // namespace ubs
} // namespace ock

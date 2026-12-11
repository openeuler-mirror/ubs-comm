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
#include "core/urma/tx_rx/urma_data_rx_ops.h"
#include "core/urma/urma_poller_agg.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "urma_fc_rx_credit_limiter.h"
#include "urma_fc_tx_credit_limiter.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* An fd may have been closed and reused: every callback acts only on the connection that is
 * still the originally registered URMA one. */
ALWAYS_INLINE bool IsUrmaSocket(const SocketPtr &sock) noexcept
{
    return sock != nullptr && sock->Type() == SocketProtocol::URMA;
}
} // namespace

/* Strong-reference holder of the poller set: set at Init and never cleared afterwards
 * (leaky - static destruction never releases it, so an exit with unknowable ordering cannot
 * destroy a poller set still referenced by an in-flight wake); teardown is covered by the
 * active_ gate, no longer relying on nulling this pointer. */
UrmaAggPollerSetPtr UrmaFcEventAdapter::pollerSetKeeper_{};

void UrmaFcEventAdapter::Init()
{
    /* Mode arbitration: rx_fc enables the RX credit pool only; tx_fc enables the TX byte gate
     * only (the source side of a fan-in topology); tx_rx_fc enables both. Busy polling keeps the
     * RX pool off (no blocking to resume) but leaves the TX gate on: it is driven by the writing
     * thread and wakes via the socket's EPOLLOUT latch. */
    const bool txFcMode = UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::TX_FC ||
                          UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::TX_RX_FC;
    const bool txRxFc = UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::TX_RX_FC;
    bool fcEnabled = txRxFc || UrmaSetting::UBS_FLOW_CONTROL == FlowControlMode::RX_FC;
    if (fcEnabled && UrmaSetting::UBS_POLLER_BUSY_POLLING) {
        UBS_VLOG_WARN("rx credit flow control disabled under busy polling");
        fcEnabled = false;
    }
    /* One-shot setup of switch/limit plus hook installation opening the gate. EPOLL mode:
     * read-side driven, notify wakes the socket read thread; POLLER mode: poller driven,
     * multi-poller wakes the owner poller directly (its parked chains only ever advance on
     * the owner thread). When disabled the gate stays closed: DrainOwnThread and
     * ReleaseCredit->NotifyOtherThread exit early, keeping the hot path zero-overhead. */
    if (UrmaSetting::UBS_EPOLL_MODE == EPOLL) {
        UrmaFcRxCreditLimiter::Instance().Init(fcEnabled, UrmaSetting::UBS_FC_RX_CREDIT_READ_WRS,
                                               UrmaSetting::UBS_FC_RX_CREDIT_BYTES, &DrainHook, &RxNotifyHook, nullptr);
    } else {
        UrmaFcRxCreditLimiter::Instance().Init(fcEnabled, UrmaSetting::UBS_FC_RX_CREDIT_READ_WRS,
                                               UrmaSetting::UBS_FC_RX_CREDIT_BYTES, &DrainHook, nullptr, &WakeOwnersHook);
    }
    UrmaFcRxCreditLimiter::Instance().SetStatEnabled(UrmaSetting::UBS_FC_STAT_ENABLE);
    if (fcEnabled) {
        UBS_VLOG_INFO("rx credit flow control enabled, limit(%u wrs, %llu KB)",
                      UrmaSetting::UBS_FC_RX_CREDIT_READ_WRS,
                      static_cast<unsigned long long>(UrmaSetting::UBS_FC_RX_CREDIT_BYTES) / 1024ULL);
    }

    /* TX byte gate: a zero bound means unlimited, so keep the gate disabled (a zero limit
     * would deny every acquire and deadlock the writers). */
    const bool txFcEnabled = txFcMode && UrmaSetting::UBS_FC_TX_CREDIT_BYTES != 0;
    UrmaFcTxCreditLimiter::Instance().Init(txFcEnabled, UrmaSetting::UBS_FC_TX_CREDIT_BYTES, &TxNotifyHook);
    UrmaFcTxCreditLimiter::Instance().SetStatEnabled(UrmaSetting::UBS_FC_STAT_ENABLE);
    UrmaFcTxCreditLimiter::Instance().SetAcquireShardChunkBytes(UrmaSetting::UBS_FC_TX_CREDIT_SHARD_CHUNK);
    /* The release shard follows the pre-borrow shard's switch: chunk=0 forces threshold=0,
     * so the rollback path is the plain pool release exactly as designed (a release shard
     * left on alone would hide ack residuals from the pool view). */
    const uint64_t txFoldThreshold = (UrmaSetting::UBS_FC_TX_CREDIT_SHARD_CHUNK != 0) ? (64ULL * 1024ULL) : 0ULL;
    UrmaFcTxCreditLimiter::Instance().SetReleaseFoldThreshold(txFoldThreshold);
    if (txFcEnabled && UrmaSetting::UBS_FC_TX_CREDIT_SHARD_CHUNK != 0) {
        UBS_VLOG_INFO("tx credit shard enabled, chunk %llu bytes",
                      static_cast<unsigned long long>(UrmaSetting::UBS_FC_TX_CREDIT_SHARD_CHUNK));
    } else if (txFcEnabled) {
        UBS_VLOG_INFO("tx credit shard disabled (chunk=0)");
    }
    if (txFcEnabled) {
        UBS_VLOG_INFO("tx credit flow control enabled, in-flight PRE_WRITE payload limit %llu KB",
                      static_cast<unsigned long long>(UrmaSetting::UBS_FC_TX_CREDIT_BYTES) / 1024ULL);
    } else if (txFcMode) {
        UBS_VLOG_WARN("tx credit flow control skipped: UBS_FC_TX_CREDIT_BYTES=0 (unlimited)");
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
    UrmaFcTxCreditLimiter::Instance().Deactivate();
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

int UrmaFcEventAdapter::RxNotifyHook(int fd) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return -1;
    }
    return RefStaticCastToRaw<UrmaSocket>(sock)->NotifySocketReadable();
}

int UrmaFcEventAdapter::TxNotifyHook(int fd, uint64_t sockGeneration) noexcept
{
    auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (UNLIKELY(!IsUrmaSocket(sock))) {
        return -1;
    }
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (urma_sock->SockGeneration() != sockGeneration) {
        return -1; /* fd closed and reused: the parked writer is gone */
    }
    /* Latches EPOLLOUT and signals the socket's eventfd; a writer that has not registered
     * EPOLLOUT yet keeps the latch and is woken on its next epoll_ctl(MOD). */
    return urma_sock->NotifyWritable();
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
     * everything else blocks indefinitely. The TX gate joins in only while it actually has
     * parked waiters - that is exactly when the tail-rescue tick below must keep running. */
    auto &txLimiter = UrmaFcTxCreditLimiter::Instance();
    return FcEventPollWaitMs(UrmaFcRxCreditLimiter::Instance().Enabled() ||
                             (txLimiter.Enabled() && txLimiter.HasWaiters()));
}

void UrmaFcEventAdapter::PollerWaitTimeoutTick() noexcept
{
    /* Timeout fallback: return this thread's cached credits (an idle thread's shard must not
     * delay a waiter elsewhere), then drain waiting connections owned by this thread. */
    UrmaFcRxCreditLimiter::Instance().ShardFlushThread();
    UrmaFcRxCreditLimiter::Instance().DrainOwnThread();
    /* TX tail rescue (review B3-02/B3-03): ack bytes resting in a release shard below the fold
     * threshold - and writer-account chunks - are invisible to the pool; once ack traffic goes
     * quiet no fold would ever fire them, so a parked writer could wait forever. Drain both
     * tiers into the pool with the matching wake. Gated: a quiet gate pays one relaxed load. */
    auto &txLimiter = UrmaFcTxCreditLimiter::Instance();
    if (txLimiter.Enabled() && txLimiter.HasWaiters()) {
        txLimiter.ShardReclaimAll();
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

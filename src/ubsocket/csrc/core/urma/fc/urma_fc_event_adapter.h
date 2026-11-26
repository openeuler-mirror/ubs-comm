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

#include <cstdint>
#include <thread>
#include <vector>

#include "core/urma/urma_poller_agg.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Flow-control event adapter: the only component under fc/ allowed to know the host
 * socket/event layer. Where the callbacks land:
 *  - drain: locate UrmaSocket and UrmaRxOps by (fd, sockGeneration) and drain their parked
 *    READ chains;
 *  - notify: wake the read side (EPOLL mode);
 *  - txNotify: wake the writer blocked on TX credits (EPOLLOUT latch + socket eventfd);
 *  - wakeOwners: wake the owner poller directly (multi-poller POLLER mode, through
 *    UrmaAggPollerSet::WakeOwners on the poller's loopback wake-up channel).
 * It also provides the poller idle-tick configuration and callback: GetPollerWaitTimeoutMs
 * is read once at startup, PollerWaitTimeoutTick is registered through the start options -
 * the poller itself stays flow-control-agnostic. Init runs inside UrmaBackend::Init at the
 * step2.5 position (mode arbitration + one-shot limiter Init of switch/limit/hooks/gate;
 * must precede InitPollerSet - the tick snapshot and the plain-member writes both depend on
 * this order); AttachPollerSet runs after InitPollerSet (takes the poller set by strong
 * reference, never cleared); UnInit runs early in UnInitInner (before the pollers stop)
 * and only closes the limiter's active_ gate - the hooks and the poller set reference stay
 * installed/held, so credit returns during teardown early-exit at the gate instead of
 * calling back into the socket layer.
 */

/*
 * Poller wait timeout policy (milliseconds): POLLER mode with flow control enabled uses a
 * bounded fallback - when a cross-thread credit release fails to land its wake-up, this
 * guarantees the owner poller wakes within one timeout period to drain its waiters; all
 * other cases (EPOLL mode has the notify hook / flow control off has no waiters) block
 * indefinitely with zero idle wake-ups.
 */
int32_t FcEventPollWaitMs(bool fcEnabled) noexcept;
class UrmaFcEventAdapter {
public:
    static void Init();
    /* Takes the poller set by strong reference (called after InitPollerSet, sharing
     * ownership with the host, never cleared). */
    static void AttachPollerSet(const UrmaAggPollerSetPtr &pollerSet) noexcept;
    static void UnInit() noexcept;

    static bool DrainHook(int fd, uint64_t sockGeneration) noexcept;
    static int RxNotifyHook(int fd) noexcept;
    static bool WakeOwnersHook(const std::vector<std::thread::id> &owners) noexcept;
    /* TX credit wake-up: latch EPOLLOUT and signal the socket's eventfd so the blocked writer
     * re-enters writev. Validation of (fd, sockGeneration) mirrors DrainHook. */
    static int TxNotifyHook(int fd, uint64_t sockGeneration) noexcept;

    /* poller idle tick: obtain the wait timeout at startup and register the timeout action
     * (see urma_poller_agg.h). */
    static int32_t GetPollerWaitTimeoutMs() noexcept;
    static void PollerWaitTimeoutTick() noexcept;

private:
    /* Strong all-times owner of the poller set: set at Init and never cleared afterwards -
     * ownership is shared with the host, and teardown is covered by the limiter's active_
     * gate (WakeOwnersHook checks the gate first), no longer depending on the host
     * member's destruction order. */
    static UrmaAggPollerSetPtr pollerSetKeeper_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_EVENT_ADAPTER_H

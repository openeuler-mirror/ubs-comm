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
 * Process-level limiter for in-flight RDMA READ WRs issued by the receive side (minimal set).
 *
 * The whole process shares one credit pool: the total number of RDMA READ WRs that the
 * receive side issues for large messages never exceeds limit. When a single message's READ
 * chain exceeds the remaining credits it is submitted in batches: each batch ends with a
 * tail WR that requests a completion, and that batch's CQE returns the batch credits and
 * drives the next batch / wakes other waiting connections.
 *
 * The wait table is keyed by fd; each entry also carries sockGeneration - the fd generation
 * taken from UrmaSocket's cqe_generation_ field - so a closed connection's entry is never
 * mistaken for (or used to wake) a new connection that reuses the same fd. The wait table
 * only provides the mechanism: the concrete "drain a connection" action lands through the
 * registered callbacks (urma_fc_event_adapter wires them to the socket/event layer), so this
 * component does not depend on any core header.
 *
 * Callback contract:
 *  - drain(fd, sockGeneration): drain the connection's parked READ chains after validating
 *    sockGeneration; return false when fd is stale/reused, the caller then removes the wait
 *    entry. Must be called on the connection's own execution thread.
 *  - notify(fd): tell the read side that new data/credits are available (EPOLL mode); a
 *    non-zero return means the notification failed and a later release retries. Not
 *    registered in POLLER mode (the poller's bounded wait covers it, see FcEventPollWaitMs).
 */
class UrmaFcRxCreditLimiter {
public:
    /* POLLER-mode directed wake-up: owners is aggregated and de-duplicated; false means at
     * least one wake failed to land, the caller rolls the wake marks back for a later retry. */
    using WakeOwnersFn = std::function<bool(const std::vector<std::thread::id> &owners)>;
    using DrainFn = std::function<bool(int fd, uint64_t sockGeneration)>;
    using NotifyFn = std::function<int(int fd)>;

    static UrmaFcRxCreditLimiter &Instance() noexcept;

    /* startup-only one-shot: set the switch/limit and install the three hooks with the gate
     * open (active_ set to enabled; when disabled the gate stays closed). Must be called
     * before any poller/connection thread starts (see UrmaBackend::Init step2.5); afterwards
     * enabled_/limit_ and the three hook pointers are read-only, hence plain members.
     * Not noexcept: copying the std::function hooks may allocate. */
    void Init(bool enabled, uint32_t limit, DrainFn drain, NotifyFn notify, WakeOwnersFn wakeOwners);

    bool Enabled() const noexcept
    {
        return enabled_;
    }

    /* Acquire up to demandCreditCount credits, return the granted amount [0, demandCreditCount];
     * 0 means credits exhausted. Grants everything when disabled. */
    uint32_t AcquireCredit(uint32_t demandCreditCount) noexcept;

    /* Return creditCount credits; wakes waiters when any exist. */
    void ReleaseCredit(uint32_t creditCount) noexcept;

    /* Register/unregister a connection (idempotent; the same fd overwrites sockGeneration,
     * re-anchors owner to the current thread and updates the credit demand). creditBudget is the
     * remaining WR count of the current READ chain (>0); it limits wake-ups, not reservations.
     * Contract: ParkSocket must run on the thread that can drain the connection (the owner
     * poller thread in POLLER mode) - directed wake-up relies on owner matching a poller;
     * parking from any other thread leaves the idle-tick fallback as the only driver. */
    void ParkSocket(int fd, uint64_t sockGeneration, uint32_t creditBudget) noexcept;
    void UnparkSocket(int fd, uint64_t sockGeneration) noexcept;

    /* Clear the wake de-dup mark (called when the execution thread starts draining, so that
     * a later release can wake again). */
    void ClearWakePending(int fd, uint64_t sockGeneration) noexcept;

    bool HasWaiters() const noexcept
    {
        return waiting_.load(std::memory_order_acquire) != 0;
    }

    /* teardown closes the gate: UnInit calls this first, so every reader (DrainOwnThread/
     * NotifyOtherThread/the adapter's WakeOwnersHook) exits early; the hook pointers stay
     * installed and are never cleared. */
    void Deactivate() noexcept;

    bool Active() const noexcept
    {
        return active_.load(std::memory_order_acquire);
    }

    /* Drain the waiting connections owned by the current thread (batch-tail call of the
     * poller/read threads). */
    void DrainOwnThread() noexcept;

    /* Select waiters round-robin within a wakeBudget derived from availableCredit (the credits
     * still free after this release). The wakeBudget is deliberately over-committed (about
     * 1.5x + 1) because a wake-up is a hint, not a reservation: a stolen credit must not leave
     * the woken owner empty-handed until the next release. With wakeOwners registered,
     * aggregate and wake owner threads directly (multi-poller POLLER); otherwise notify read
     * sides one fd at a time (EPOLL); no-op when neither hook exists. */
    void NotifyOtherThread(uint32_t availableCredit) noexcept;

private:
    struct Waiter {
        uint64_t sockGeneration{0};
        std::thread::id owner{};
        uint32_t creditBudget{0};
        bool wake_pending{false};
    };

    UrmaFcRxCreditLimiter() = default;

    /* enabled_/limit_ are written once by Init() during startup, before any poller or
     * connection thread exists, and stay read-only afterwards - hence plain members. They sit
     * on a different cache line from mutex_/waiters_ below (the alignas on mutex_ does the
     * separation) to avoid false sharing; used_ is the only cross-thread accounting point and
     * waiting_ lets lock-free paths skip wake-ups when nobody waits, so both stay atomic. */
    bool enabled_{false};
    std::atomic<uint32_t> used_{0};
    uint32_t limit_{0};
    std::atomic<uint32_t> waiting_{0};
    /* The three hooks are installed in one go by Init() (before any poller/connection thread
     * exists) and stay read-only afterwards - plain members suffice; uninstall no longer
     * nulls them, the active_ gate below carries that (avoids a teardown write racing live
     * readers). */
    DrainFn drain_{};
    NotifyFn notify_{};
    WakeOwnersFn wake_owners_{};
    /* The only runtime gate: opened when Init() installs the hooks, closed first thing by
     * UnInit (Deactivate). Readers (DrainOwnThread/NotifyOtherThread/the adapter's
     * WakeOwnersHook) check it first and exit early when closed - replacing the old
     * hook-pointer-nulling scheme. */
    std::atomic<bool> active_{false};
    /* Serialization point for ParkSocket/UnparkSocket/NotifyOtherThread/DrainOwnThread:
     * placed on its own cache line away from the hot counters above to reduce CAS cache-line
     * bouncing. */
    alignas(64) std::mutex mutex_;
    std::unordered_map<int, Waiter> waiters_;
    int next_waiter_fd_{-1}; /* Resume round-robin selection after the previously selected fd. */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_RX_CREDIT_LIMITER_H

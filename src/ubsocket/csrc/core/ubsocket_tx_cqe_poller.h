/**
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_UBSOCKET_TX_CQE_POLLER_H
#define UBS_COMM_UBSOCKET_TX_CQE_POLLER_H

#include <atomic>
#include <vector>

#include "common/ubsocket_leaky_singleton.h"
#include "ubsocket_core_types.h"

namespace ock {
namespace ubs {
class TxCqePoller : public LeakySingleton<TxCqePoller> {
    friend LeakySingleton<TxCqePoller>;

public:
    TxCqePoller(const TxCqePoller &) = delete;
    TxCqePoller &operator=(const TxCqePoller &) = delete;

    ~TxCqePoller();

    /// @brief Start the poller: registers a 1 ms timer_fd onto the
    ///        SHARE_JFR_RX_RUNNER epoll so TX CQE polling shares the same
    ///        bthread as RX CQE processing.
    /// @return 0 if successful, -1 otherwise.
    int Start();

    /// @brief Stop the poller and unregister the timer_fd.
    void Stop();

    /// @brief Add a socket to the detection queue.
    /// @param sock The socket pointer.
    void AddSocket(const SocketPtr &sock);

    /// @brief Remove a socket from the detection queue.
    /// @param sock The socket pointer.
    void DelSocket(const SocketPtr &sock);

    /// @brief Poll TX CQEs for all registered sockets.  Called by the
    ///        SHARE_JFR_RX_RUNNER when the timer_fd fires.
    void PollAllSockets() noexcept;

    /// @brief Drain the timer_fd so epoll_wait does not immediately refire.
    ///        Must be called from the TX_CQE_TIMER branch of ProcessOneEvent
    ///        before entering RunUnifiedActiveLoop (flag=ON path), because
    ///        unlike PollAllSockets, RunUnifiedActiveLoop does not drain
    ///        the timer internally. No-op when timer_fd is invalid.
    void DrainTimerFd() noexcept;

    /// @brief Single bounded TX sweep: iterate sockets_, call ForceDrainTx
    ///        (first-empty-exit) + RetryPendingReadsForSocket on each.
    ///        Returns true if any CQE was reclaimed (progress), false if
    ///        all sockets were empty. When all sockets are empty, clears
    ///        any_inflight_ (release) so the active loop can enter idle.
    ///        Guarded by stopped_ — returns false immediately after Stop().
    ///        Used by RunUnifiedActiveLoop to interleave TX draining with
    ///        RX polling on the same thread.
    /// @param sweep_orphan When true, also poll registered orphan main UMQs
    ///        (POOL mode). Should be true only when called from a context
    ///        that also polls RX (RunUnifiedActiveLoop(main_umq)), to avoid
    ///        starving RX in TX-only contexts (RunUnifiedActiveLoop() from
    ///        TX_CQE_TIMER/TX_WAKE).
    bool TxSweepOnce(bool sweep_orphan = true, bool quick_poll = false) noexcept;

    /// @brief Mark that at least one socket has in-flight TX WRs. Called
    ///        from umq_post(TX) paths so the poller knows there is work
    ///        to drain. The flag is cleared by an all-empty sweep.
    void NotifyInflight() noexcept;

    /// @brief Query whether any socket has in-flight TX WRs.
    /// @return true if any in-flight WRs exist.
    bool AnyTxInflight() const noexcept;

    /// @brief Set the sleeping flag. Called by RunUnifiedActiveLoop before
    ///        entering DEEP_IDLE (store true, release) and by ProcessOneEvent
    ///        on wakeup (store false, release). Exposed as a public method
    ///        because the state machine lives in UmqShareJfrEpollRunnerOps.
    /// @param val new sleeping state.
    /// @param order memory ordering for the store.
    void SetSleeping(bool val, std::memory_order order) noexcept
    {
        sleeping_.store(val, order);
    }

    /// @brief Query the sleeping flag. Used by tests and the lost-wakeup
    ///        recheck logic.
    bool IsSleeping() const noexcept
    {
        return sleeping_.load(std::memory_order_acquire);
    }

    /// @brief Wake the unified poller from deep sleep when a TX WR is
    /// posted from an application thread. No-op when not sleeping
    /// or after Stop(). EBADF (close race) is downgraded to DEBUG.
    void NotifyPosted() noexcept;

    /// @brief Register a main umq for orphan CQE sweep (POOL mode only,
    /// flag=ON path). Replaces the 1ms TP_TX_TIMER round-robin poll of
    /// the main umq: when a socket closes with in-flight WRs, its logic
    /// umq is destroyed and nobody polls its borrowed jetty node; the
    /// main-umq round-robin poll (with UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
    /// tp_idx=0) acts as the scavenger. Called by UmqTransportPool::WarmUp.
    /// @param main_umqh The main umq handle to register.
    void RegisterOrphanSweep(uint64_t main_umqh);

private:
    TxCqePoller();

    /// @brief Sweep all registered main umqs for orphan CQEs (POOL mode,
    /// flag=ON). For each main umq, performs a round-robin TX poll with
    /// FLAG_TP_HANDLE_IDX (tp_idx=0) so umq dispatches to all jetty
    /// nodes. CQEs whose socket (resolved via buf_pro->umq_ctx) is gone
    /// are skipped; the freed_jettys counter from PollUmqTxInternal
    /// drives UmqTpWaitQueue::WakeUp to release EMLINK-blocked sockets.
    /// Called at the end of TxSweepOnce when the registry is non-empty.
    /// @return true if any CQE was reclaimed (progress), false otherwise.
    bool SweepOrphanPools() noexcept;

    u_mutex_t *mutex_ = nullptr;
    std::vector<SocketPtr> sockets_;
    /* orphan_main_umqs_: main umq handles registered by UmqTransportPool
     * for round-robin orphan CQE sweep (POOL mode, flag=ON). Replaces the
     * 1ms TP_TX_TIMER. Guarded by mutex_. Empty in SINGLE mode or when
     * UBS_TX_UNIFIED_POLL_ENABLED=OFF. */
    std::vector<uint64_t> orphan_main_umqs_;
    std::atomic<bool> stopped_{false};
    std::atomic<bool> started_{false};

    int timer_fd_ = -1;
    /* wake_fd_: eventfd written by NotifyPosted to wake the active loop
     * from deep sleep. Only created when UBS_TX_UNIFIED_POLL_ENABLED=ON. */
    int wake_fd_ = -1;
    /* sleeping_: true when the active loop has entered DEEP_IDLE (no
     * inflight WRs and no CQEs for several rounds). NotifyPosted reads
     * this to decide whether to pay the eventfd_write syscall. */
    std::atomic<bool> sleeping_{false};
    /* any_inflight_: global "any socket has in-flight TX WRs" flag.
     * Set by NotifyInflight on umq_post(TX); cleared by an all-empty
     * sweep. Lost-wakeup correctness does NOT depend on its precision
     * (triple fallback: sleeping_ + eventfd + 100ms timer). */
    std::atomic<bool> any_inflight_{false};
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_TX_CQE_POLLER_H

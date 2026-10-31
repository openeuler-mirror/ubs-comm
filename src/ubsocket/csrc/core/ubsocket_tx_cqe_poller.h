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
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "common/ubsocket_leaky_singleton.h"
#include "ubsocket_core_types.h"
#include "core/umq/umq_tp_tx_epoll_runner_ops.h"

namespace ock {
namespace ubs {
class SocketBase;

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

    /// @brief Remove a socket from the detection queue (unchanged: plain
    ///        removal; runs from EpollCtlDel, i.e. brpc's RemoveConsumer,
    ///        which precedes brpc's close — the socket is still live here).
    /// @param sock The socket pointer.
    void DelSocket(const SocketPtr &sock);

    /// @brief Hand a fully-closed socket to the dedicated reaper thread,
    ///        which drives its UB teardown (unbind + bounded TX/RX drain +
    ///        umq_destroy) in paced batches instead of letting the caller's
    ///        ref drop run the drain inline. Called from ubsocket close() with
    ///        the last ref that ArraySet::OverrideItem hands back: at that
    ///        point brpc has deregistered and closed the fd and the ArraySet
    ///        slot is cleared, so no new refs can be minted — the retire entry
    ///        is the sole owner (this is why the handoff is NOT in DelSocket,
    ///        where brpc may still touch the socket).
    ///        Why: the drain (up to UMQ_DESTROY_FLUSH_TIMEOUT_MS of busy CQE
    ///        polling per link when the peer left WRs in flight) used to run
    ///        inside ~UmqSocket on the brpc worker doing the close; under mass
    ///        teardown a few dozen such closes pinned the whole worker pool and
    ///        starved link establishment.
    ///        NOTE: teardown must NOT run on the poller/RX-runner thread
    ///        either — that thread is the shared-JFR RX data plane for every
    ///        link, and establishment completions flow through it (an earlier
    ///        revision hosted the sweep there and made the contention worse).
    ///        The raw fd travels WITH the socket and is closed by the reaper
    ///        only AFTER the UMQ is torn down (release point). Closing the fd
    ///        up front let the kernel recycle that number for a new link while
    ///        the old socket's UMQ (whose umq_ctx IS the fd, used by the
    ///        share-JFR runner to route completions) was still alive in the
    ///        reaper — the new link's completions were misrouted and its
    ///        handshake hung until brpc's timeout: exactly one such collision
    ///        per run at the warmup→establish boundary ("1 of N fails").
    ///        develop's inline path never had this window because
    ///        umq_destroy ran before close(fd) returned; this restores that
    ///        ordering guarantee while keeping the drain off the workers.
    /// @param fd   The raw fd (already shutdown()'d by the caller); -1 = none.
    /// @param sock The last reference (moved in).
    /// @return true if the socket was parked (the reaper now owns fd + sock);
    ///         false if the reaper is not running — the caller must close the
    ///         fd itself and let its ref drop (inline teardown as before).
    bool RetireSocket(int fd, SocketPtr &&sock);
    /// A reference was parked in ArraySet's deferred-release queue: wake the
    /// reaper so it is dropped promptly even if nothing is ever retired.
    void NotifyDeferred() noexcept;

    /// @brief One reaper round: step EVERY retired socket
    ///        (UmqSocket::RetireStep — unbind on first call; in POOL mode
    ///        that is the whole job, in SINGLE mode also ForceDrainTx of the
    ///        socket's private CQ), and release (~UmqSocket → umq_destroy,
    ///        then close the fd) at most kRetireBatch of those that are done
    ///        or past their deadline (UMQ_DESTROY_FLUSH_TIMEOUT_MS); the rest
    ///        go back on the list.
    ///        POOL mode never polls from the reaper: a logic queue's TX CQ is
    ///        the shared jetty-pool node's CQ, polled by the RX runner for
    ///        live sockets and re-borrowable by new links after unbind —
    ///        polling it from a second thread races that runner and
    ///        misdispatches other sockets' completions (field: server
    ///        segfault). umq_destroy returns the borrowed node itself and the
    ///        runner's orphan sweep reaps any residual CQEs single-threaded;
    ///        the node goes back to the (small, shared) pool at ioctl speed.
    ///        Only releases are capped: they are the driver ioctls that
    ///        serialize against create/bind. Runs on the reaper thread;
    ///        exposed for tests.
    /// @return true if any retired socket was released this round.
    bool RetireSweep() noexcept;

    /// @brief Number of sockets currently awaiting deferred teardown.
    size_t RetiredCount() const noexcept;

    /// @brief Max releases (umq_destroy + fd close) per reaper round. Bounds
    ///        how long the reaper holds the per-device verbs path (destroy
    ///        serializes against umq_create / bind of links being
    ///        established), so a mass-delete burst is interleaved with
    ///        establishment instead of monopolizing the driver. Does NOT cap
    ///        draining — see RetireSweep.
    static constexpr size_t kRetireBatch = 64;
    /// @brief Sleep between reaper rounds while work remains (pacing).
    static constexpr uint32_t kRetireRoundIntervalUs = 500;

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
    ///        all sockets were empty.
    ///        Guarded by stopped_ — returns false immediately after Stop().
    ///        Used by RunUnifiedActiveLoop to interleave TX draining with
    ///        RX polling on the same thread.
    /// @param sweep_orphan When true, also poll registered orphan main UMQs
    ///        (POOL mode). Should be true only when called from a context
    ///        that also polls RX (RunUnifiedActiveLoop(main_umq)), to avoid
    ///        starving RX in TX-only contexts (RunUnifiedActiveLoop() from
    ///        TX_CQE_TIMER/TX_WAKE).
    bool TxSweepOnce(bool sweep_orphan = true, bool quick_poll = false) noexcept;

    /// @brief 登记在途 TX WR：提交侧每把 count 个 WR 送进 SQ 就调用一次，
    ///        同时把 TX 定时器升回 FAST。
    ///        不要按 poller 模式决定是否调用：回收侧（PollUmqTxInternal）
    ///        在任何模式下都会扣减，只在某个模式下加会让计数永久偏斜。
    void NotifyInflight(uint32_t count = 1) noexcept;
    /// @brief 归还在途 TX WR：PollUmqTxInternal 收完 CQE 后按 CQE 条数扣减。
    ///        如果 CQE 比提交线程的 NotifyInflight 先到，这里会短暂减成负数，
    ///        紧接着那次 fetch_add 会补平，属于正常现象，不要在这里清零。
    void NotifyReaped(uint32_t count) noexcept;
    /// @brief 登记在途 READ WR（只统计 RDMA READ，不含 SEND）。
    ///        只在 DoReadOffer / RetryPendingReads 提交 READ 后调用，count 与
    ///        NotifyInflight 一致，同样不按 poller 模式加开关。
    ///        AnyReadInflight() 靠它决定 TX poller 要不要自旋——纯小包
    ///        （只有 SEND）时不自旋，省 CPU。
    void NotifyReadInflight(uint32_t count = 1) noexcept;
    /// @brief 归还 READ WR：只在 HandleTxCompletion 的 READ 分支调用。
    void NotifyReadReaped(uint32_t count = 1) noexcept;
    /// @brief 是否还有 RDMA READ WR 在途，供 TX poller 自旋阶段使用。
    ///        与 AnyTxInflight（含 SEND）不同，纯小包流量下返回 false，
    ///        让 TX poller 直接跳过自旋。
    bool AnyReadInflight() const noexcept;
    /// @brief Put a socket into the poller's ACTIVE set. Call it whenever
    ///        this socket starts to need per-round attention: a TX WR was
    ///        posted (SEND / ctrl / READ), a READ was queued to
    ///        pending_reads, or a pinned entry / receiver ctx got a
    ///        deadline. Idempotent and cheap (one atomic exchange on the
    ///        socket in the common already-active case; the false->true
    ///        winner takes one ref and CAS-pushes the socket onto the MPSC
    ///        pending stack — no lock on any path), safe from any thread.
    ///        The sweeps (PollAllSockets / TxSweepOnce) visit ONLY the
    ///        active set and drop a socket from it once it has no in-flight
    ///        TX WRs and no bigdata work left — so 40k idle links cost the
    ///        poller nothing per round (previously every round copied and
    ///        walked the whole registry: O(N) on the RX runner thread, which
    ///        is what made first-RPC latency grow with the number of open
    ///        links).
    /// @param sock the socket (raw pointer: the caller must hold a ref, as
    ///        every post path does; the pending stack takes its own ref
    ///        internally when the socket is enqueued).
    void MarkActive(Socket *sock) noexcept;
    void MarkActive(const SocketPtr &sock) noexcept
    {
        MarkActive(sock.Get());
    }
    /// @brief Number of sockets currently in the active set (tests / stats).
    size_t ActiveCount() const noexcept;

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

    // ==================== RX/TX Separation (UBS_TX_RX_SEPARATED=true) ====================

    /// @brief Set timer period for the adaptive TX poller timer.
    ///        1ms when active set non-empty, 100ms when idle.
    void SetTimerPeriod(int ms) noexcept;

    /// @brief Check if the active set is empty (for timer adaptation).
    bool ActiveSetEmpty() const noexcept;

    /// @brief Register a TX interrupt fd to own_epoll_fd_ with EPOLLET.
    ///        Stores the fd + event in tx_interrupt_fds_ for cleanup.
    Result RegisterTxInterruptFd(int fd, struct epoll_event &ev,
                                 umq::UmqTpTxEpollRunnerOps::TxEpollEvent *ev_obj,
                                 uint64_t main_umqh, uint32_t tp_idx);

    /// @brief Unregister a TX interrupt fd from own_epoll_fd_.
    ///        H3: marks event INVALID + moves to removed_tx_events_ for
    ///        deferred release at round end.
    void UnregisterTxInterruptFd(int fd);

    /// @brief Unregister all TX interrupt fds for a specific UMQ handle.
    ///        Per-UMQ precise — does not affect other UMQ devices.
    void UnregisterTxInterrupts(uint64_t main_umqh);

    /// @brief Check if a fd is already registered in tx_interrupt_fds_.
    bool IsTxInterruptFdRegistered(int fd) const noexcept;

    /// @brief Process a per-jetty TX interrupt: ack, poll CQEs, rearm.
    ///        K3: invalid handle check at entry.
    ///        K4: try-lock failure acks + rearms before skip.
    ///        K6: deferred RebuildTp (collect deduped pairs, unlock, then rebuild).
    void ProcessTxInterrupt(uint64_t main_umq, uint32_t tp_idx) noexcept;

    /// @brief Register a main umq for orphan CQE sweep (POOL mode only,
    /// the main umq: when a socket closes with in-flight WRs, its logic
    /// umq is destroyed and nobody polls its borrowed jetty node; the
    /// main-umq round-robin poll (with UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
    /// tp_idx=0) acts as the scavenger. Called by UmqTransportPool::WarmUp.
    /// @param main_umqh The main umq handle to register.
    void RegisterOrphanSweep(uint64_t main_umqh);

    /// @brief Expose the TX-pool serialization lock so teardown paths
    ///        (UmqSocket::UnbindAndFlushRemoteUmq / DestroyLocalUmq) can
    ///        serialize their CQ poll / umq_destroy with the TX poller sweep,
    ///        closing the double-CQE-consume (-> double umq_buf_free) and
    ///        poll-vs-destroy (SIGSEGV) races. Callers must hold
    ///        this lock only briefly (never for the full flush timeout) so
    ///        the single TX poller thread is not starved (it uses try_lock
    ///        and skips a round on contention).
    std::mutex& tx_pool_touch_mutex() noexcept { return tx_pool_touch_mutex_; }
    /// @brief Whether the CURRENT thread is inside the TX CQE reaping critical
    ///        section.
    bool TxReapingInProgress() const noexcept
    {
        return TxReapingSlot();
    }
    /// @brief Set the current thread's TX reaping flag (see
    ///        TxReapingInProgress).
    void SetTxReapingInProgress(bool reaping) noexcept
    {
        TxReapingSlot() = reaping;
    }
    /// @brief 当前线程是否真正持有 tx_pool_touch_mutex_（区别于
    ///        TxReapingInProgress：后者在 writev 的 CQE 收割路径也为 true，
    ///        但那条路径并不持池锁）。销毁路径据此判断是否需要跳过加锁，
    ///        避免在已持锁线程上再次 lock 非递归锁导致自死锁。
    bool TxPoolLockHeldByThisThread() const noexcept
    {
        return TxPoolLockHeldSlot();
    }
    void SetTxPoolLockHeldByThisThread(bool held) noexcept
    {
        TxPoolLockHeldSlot() = held;
    }
    /// @brief 内联析构路径上 umq_destroy 失败时，把独立 handle 交给 reaper 在
    ///        锁外用原「3 次 + 500ms」重试销毁，避免持池锁重试/资源泄漏。
    void DeferUmqDestroy(uint64_t umq_handle) noexcept;
    /// @brief Whether the TX poller / reaper is running. Teardown paths use
    ///        this to decide POOL-mode handling: if started, residual CQEs are
    ///        reclaimed by SweepOrphanPools (arm the orphan gate); if not
    ///        (rare init-failure path), they must be drained inline.P
    bool IsStarted() const noexcept { return started_.load(std::memory_order_acquire); }
    /// @brief Test-only seam: force IsStarted() so unit tests can exercise the
    ///        POOL×started (MarkOrphanPending) teardown arm without spinning up
    ///        the real epoll/timer poller (which needs the shared-JFR runner).
    ///        Never called from production code; reset via SetUp between cases.
    void SetStartedForTest(bool v) noexcept { started_.store(v, std::memory_order_release); }
    /// @brief Test-only seam: read the orphan-gate timestamp (`orphan_event_ms_`)
    ///        so unit tests can assert that MarkOrphanPending() was actually
    ///        armed (POOL×started teardown arm) without mocking the noexcept
    ///        member. Never called from production code.
    uint64_t OrphanEventMsForTest() const { return orphan_event_ms_.load(std::memory_order_acquire); }
    /// @brief Test-only seam: clear the orphan-gate timestamp so a case can
    ///        deterministically assert it advanced after MarkOrphanPending().
    ///        Never called from production code.
    void ResetOrphanEventForTest() noexcept { orphan_event_ms_.store(0, std::memory_order_release); }
    /// @brief Arm the orphan sweep gate. Lock-free atomic store, safe from
    ///        close (worker), reaper and deferred-release threads. Exposed
    ///        so teardown paths can reuse it instead of open-coding the gate.
    void MarkOrphanPending() noexcept;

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

    /// @brief Downgrade timer: FAST→MEDIUM (active, no in-flight WRs) or →SLOW (idle).
    void MaybeSwitchToSlow() noexcept;
    /// @brief Upgrade timer to FAST (us). No-op if already FAST.
    void MaybeSwitchToFast() noexcept;

    /// @brief 诊断用：每秒看一次两个在途计数，发现计数不降时打 WARN。
    ///        TxSweepOnce 每次都会调到这里，但只多一次时钟比较和一个 relaxed
    ///        读；真正采样的只有每秒抢到 CAS 的那个线程。
    void MaybeSampleInflightCounters() noexcept;
    /// @brief 做一次采样，并按限流规则输出告警。
    void SampleInflightCounters() noexcept;
    /// @brief Start 时复位两个在途计数和采样器状态：上一轮 Stop 之后残留的正值
    ///        会让 AnyReadInflight() 恒真、poller 一直自旋。
    ///        清零前若发现旧值非 0（Init→Uninit→Init 的二次启动），打一条 INFO
    ///        记录旧值，便于区分“重启残留”和“真泄漏”。
    void ResetInflightStateOnStart() noexcept;

    u_mutex_t *mutex_ = nullptr;
    /* sockets_: registry of every socket registered via AddSocket (used by
     * Stop and as the ground truth of membership). Guarded by mutex_. Each
     * socket's tx_poller_slot_ is its index here (-1 = not registered) so
     * AddSocket/DelSocket are O(1) — with 40k links the former linear
     * scans cost ~1 ms per call under mutex_, contending with the sweeps. */
    std::vector<SocketPtr> sockets_;
    /* The ACTIVE set (the sockets a sweep has to look at, see MarkActive) is
     * lock-free end to end:
     * pending_head_ — MPSC intrusive stack. Producers (MarkActive, any
     *   thread) CAS-push a socket right after winning its tx_poller_active_
     *   flag false->true; the stack owns one ref per stacked socket until
     *   the consumer adopts it. Single consumer (the SHARE_JFR_RX_RUNNER
     *   sweep thread) seizes the whole stack with one atomic exchange per
     *   round, so the pop side has no ABA window and producers never block
     *   each other. Kept on its own cache line together with active_count_:
     *   producer CAS traffic must not ping-pong against the sweep thread's
     *   hot read/write set.
     * active_count_ — number of active-set members (pending stack entries
     *   plus active_local_ entries). Incremented by the flag winner BEFORE
     *   the push so MaybeSwitchToSlow's authoritative emptiness check can
     *   never observe a just-marked socket as absent; decremented in bulk
     *   when a sweep compacts dropped sockets out of active_local_.
     * active_local_ — the sweep thread's private vector; no lock, no
     *   sharing, no per-round snapshot copy. Each round DrainPending()
     *   appends the seized stack entries, then the vector is compacted in
     *   place as sockets are dropped. Membership is mirrored in
     *   Socket::tx_poller_active_ so a socket has at most one entry across
     *   the stack and the vector combined. */
    alignas(64) std::atomic<Socket *> pending_head_{nullptr};
    std::atomic<size_t> active_count_{0};
    std::vector<SocketPtr> active_local_;
    /// @brief Seize the whole pending stack (one atomic exchange) and adopt
    ///        its entries into active_local_. Sweep thread only.
    void DrainPending() noexcept;
    /// @brief Drain the pending stack into active_local_, sweep every active
    ///        socket once, then compact the set in place (drop idle sockets).
    ///        Shared skeleton of PollAllSockets / TxSweepOnce; sweep thread
    ///        only, with tx_pool_touch_mutex_ held by the caller.
    /// @param quick_poll true: QuickPollTx per socket (single-shot CQE batch,
    ///        bounds per-socket latency on the RX active loop); false:
    ///        ForceDrainTx (drain all CQEs to empty).
    /// @return true if any socket reclaimed CQEs this round (avail delta).
    bool SweepActiveSet(bool quick_poll) noexcept;
    /// @brief Decide whether a swept socket stays in the active set. Drops
    ///        deregistered sockets; for the rest clears tx_poller_active_ and
    ///        re-checks (Dekker with MarkActive's fence) so a post that races
    ///        with the drop can never leave a needy socket outside the set.
    /// @return true if the socket must stay in the active set.
    bool RetainOrDrop(const SocketPtr &sock, SocketBase *sockBase) noexcept;
    /// @brief Unregistered branch of the sweep (tx_poller_slot_ < 0): forget the
    ///        socket unless AddSocket registered it concurrently. Clears
    ///        tx_poller_active_, fences, then re-checks the slot (Dekker with
    ///        AddSocket: slot store -> MarkActive fence -> flag load), so a
    ///        registration racing with the drop can never leave a socket with
    ///        work in flight registered but outside the active set.
    /// @return true if the socket was re-owned and must stay in the active set.
    bool DropUnregistered(const SocketPtr &sock, SocketBase *sockBase) noexcept;
    /* retired_: sockets handed over by DelSocket, awaiting incremental
     * teardown on the reaper thread (see RetireSweep / ReaperLoop). Guarded
     * by retire_mutex_ (a plain std::mutex + condvar: this list is touched by
     * brpc workers on close and by the reaper — never by the RX runner — so
     * it must not share mutex_ with the poller's hot sweep). Each entry
     * keeps the socket alive (SocketPtr) until its drain is complete or its
     * deadline passes; deadline is absolute ms. */
    struct RetiredSocket {
        SocketPtr sock;
        int fd;               /* closed by the reaper after UMQ teardown; -1 = none */
        uint64_t deadline_ms;
    };
    std::vector<RetiredSocket> retired_;
    mutable std::mutex retire_mutex_;
    std::condition_variable retire_cv_;
    std::thread reaper_thread_;
    std::atomic<bool> reaper_stop_{false};
    /* Serializes Start()/Stop(). started_ alone cannot: Stop() flips it at
     * entry and then tears down for milliseconds (reaper join), during which
     * a concurrent Start() from SocketBase::Create sees started_==false and
     * rebuilds the poller — including `reaper_thread_ = std::thread(...)`
     * over a still-joinable thread → std::terminate (issue #30, core 1). */
    std::mutex lifecycle_mutex_;
    /* Latched by the first Stop(). Stop() only runs at process teardown
     * (ubsocket_uninit / dtor), so once set, Start() must refuse forever:
     * a poller half-rebuilt behind the exit path dangles timer/wake fds on
     * a runner that is being dismantled. */
    std::atomic<bool> shutdown_{false};
    /* Serializes every TX-side touch of the shared transport pool between
     * the unified-loop sweeps (TxSweepOnce / SweepOrphanPools — the runner
     * event can be picked up by any dispatcher, nothing stops two entering
     * at once) and the reaper's per-socket drain/destroy (RetireStep /
     * ~UmqSocket -> umq_destroy). umq's TX poll round-robins shared
     * jetty-pool state that destroy tears down (issue #30 runtime cores:
     * SIGSEGV inside umq_ub_poll_tx on the shared umqh_tp). Sweeps
     * try-lock and skip a round on contention (the 100us timer retries);
     * the reaper locks per retired entry, never for the whole batch, so
     * active-TX drains are not starved during mass teardown. */
    std::mutex tx_pool_touch_mutex_;

    /* Single thread-local slot shared by the TxReapingInProgress /
     * SetTxReapingInProgress accessors. A function-local thread_local avoids
     * the out-of-class definition a thread_local static data member would
     * need, and is the same variable for every caller. Plain (non-atomic):
     * only the owning thread touches it. */
    static bool &TxReapingSlot()
    {
        thread_local bool reaping = false;
        return reaping;
    }

    /* 独立的 thread-local 槽位：仅表示"本线程持有 tx_pool_touch_mutex_"。
     * 与 TxReapingSlot 分开，避免 writev 收割路径（不持锁）被误判为持锁。 */
    static bool &TxPoolLockHeldSlot()
    {
        thread_local bool held = false;
        return held;
    }

    /// @brief Reaper thread body: wait for retired sockets, then run paced
    ///        RetireSweep rounds until the list is empty or stop is requested.
    void ReaperLoop() noexcept;
    void StartReaper();
    /// Drop deferred references outside tx_pool_touch_mutex_: their final
    /// release may invoke socket teardown, which acquires that lock internally.
    void DrainDeferred() noexcept;
    /// 锁外重试销毁 DeferUmqDestroy() 暂存的 umq handle。
    void DrainDeferredUmqDestroy() noexcept;
    static void DeferredNotifierThunk(void *ctx) noexcept;
    /* No periodic wake: the notify path cannot lose a wake-up (deferred_signal_ is
     * set under retire_mutex_, the same mutex the wait predicate reads), and a
     * self-waking reaper would run into static destruction in processes that never
     * call ubsocket_uninit (unit-test binaries), where the lock registry behind
     * ArraySet's mutex may already be gone. */
    static constexpr size_t kDeferredDrainReportThreshold = 1024;
    bool deferred_signal_ = false; /* guarded by retire_mutex_ */
    /* 内联析构路径 umq_destroy 失败的独立 handle（umq queue 指针，不依赖
     * UmqSocket 对象），由 reaper 在锁外按原重试策略销毁。 */
    std::mutex deferred_umq_mutex_;
    std::vector<uint64_t> deferred_umq_;
    void StopReaper();
    /* orphan_main_umqs_: main umq handles registered by UmqTransportPool
     * for round-robin orphan CQE sweep (POOL mode, flag=ON). Replaces the
     * 1ms TP_TX_TIMER. Guarded by mutex_. Empty in SINGLE mode or when
     * UBS_TX_UNIFIED_POLL_ENABLED=OFF. */
    std::vector<uint64_t> orphan_main_umqs_;
    /* orphan_event_ms_: monotonic-ms timestamp of the last orphan-producing
     * event (socket retired with in-flight WRs, or such a socket destroyed
     * by the reaper), 0 = no orphans pending. Gates SweepOrphanPools: with
     * no event the shared pools hold no residual CQEs, so the whole
     * round-robin poll is skipped (normal-load idle path; this loop was the
     * top TX-sweep hot spot, ~45.9% of the runner thread). Atomic — read
     * lock-free by the sweep, written by close/reaper threads. The value
     * also doubles as a sequence number for the CAS clear below: a
     * concurrent event during a sweep pass moves it, so the clear can never
     * erase an arm a close just wrote. */
    std::atomic<uint64_t> orphan_event_ms_{0};
    /* Sweep keeps running for at least this long after the last orphan event
     * before an empty pass may clear the gate: bounds the driver's
     * CQE-visibility tail (an empty pass right after umq_destroy could be
     * fooled by a completion that lands microseconds later). Same order as
     * the 1ms TP_TX_TIMER cadence this sweep replaced; orphan events are
     * rare (socket closes), so the extra sweep rounds are negligible. */
    static constexpr uint64_t kOrphanSettleMs = 5;
    std::atomic<bool> stopped_{false};
    std::atomic<bool> started_{false};

    int timer_fd_ = -1;
    /* wake_fd_: eventfd written by NotifyPosted to wake the active loop
     * from deep sleep. Only created when UBS_TX_UNIFIED_POLL_ENABLED=ON. */
    int wake_fd_ = -1;
    /* sleeping_: the unified runner is leaving active polling or waiting
     * for events. Pending WRs may remain after the polling budget expires.
     * NotifyPosted reads this flag to decide whether to write wake_fd_. */
    std::atomic<bool> sleeping_{false};
    /* inflight_wr_count_：所有 socket 加起来还有多少 TX WR 没被回收。
     * NotifyInflight 在 umq_post(TX) 之后加，NotifyReaped 在收割 CQE 时减。
     * AnyTxInflight() 用它决定 RX runner 要不要继续自旋（硬件完成约 15-20us），
     * 和以前那个 bool 标志不同，清空一轮扫描不会把它归零——它一直准到 CQE
     * 真正回来为止。
     * 有符号是故意的：收 CQE 的线程可能先于提交线程的 fetch_add 执行，
     * 计数会短暂为负几微秒，随后那次 fetch_add 正好补平。
     * 任何时候都不要把它清零：store(0) 不是原子的读-改-写，会把别的线程
     * 刚登记的额度一起抹掉——这正是 poller 空转、CPU 100% 的成因。 */
    std::atomic<int64_t> inflight_wr_count_{0};
    /* read_inflight_count_：只统计在途的 RDMA READ WR（不含 SEND）。
     * 提交侧 NotifyReadInflight、回收侧 NotifyReadReaped 在每种 poller 模式下
     * 都无条件执行；如果只给一侧加模式开关，计数会永久偏到负值。
     * AnyReadInflight() 用它决定 TX poller 要不要自旋：纯小包流量不自旋，省 CPU。
     * RX runner 自旋看的 AnyTxInflight() 仍用 inflight_wr_count_，不受影响。
     * 有符号的原因同上。 */
    std::atomic<int64_t> read_inflight_count_{0};
    /* ---- 在途计数异常采样（纯诊断，不影响业务）----
     * 在 TxSweepOnce 里触发，每秒由抢到 CAS 的线程采一次样，判断两类异常：
     *  1) 整秒没有任何提交，计数却一直不降——有 WR 只加不减；
     *  2) 连续几次采样都是负数——某条提交路径漏登记，或回收路径没跑。
     * 之所以用 WARN：默认日志级别会过滤 DEBUG，这两类问题以前在现场看不到。
     * 两个 *_warned_ 是防刷屏锁存：一次异常只报一次，计数恢复正常后自动复位。
     * 注意第一条判据依赖全局的 posted_since_sample_，只在“整秒无人提交”的空闲
     * 区间成立；持续发包时计数天然 >0，泄漏与合法在途无法区分，这条告警会静默。 */
    static constexpr uint64_t kInflightSampleIntervalMs = 1000;
    /* 正常的一瞬负值（CQE 早于 fetch_add 被回收）只存在几微秒，
     * 跨不过 3 次 1 秒采样，所以连续为负即可判定异常。 */
    static constexpr int32_t kInflightNegativeWarnSamples = 3;
    std::atomic<uint64_t> inflight_sample_ms_{0};
    /* posted_since_sample_：NotifyInflight 置位，采样时读取并清掉。
     * 整个区间都没人提交时，真实 WR 的 CQE（15-20us）肯定已经回来，
     * 所以这时计数不降就说明卡住了。 */
    std::atomic<bool> posted_since_sample_{false};
    std::atomic<int64_t> last_sample_wr_{0};
    std::atomic<int64_t> last_sample_read_{0};
    std::atomic<int32_t> negative_sample_streak_{0};
    std::atomic<bool> stall_warned_{false};
    std::atomic<bool> negative_warned_{false};
    /* Adaptive timer tri-state. FAST = us polling, MEDIUM = ms (active but
     * no CQEs), SLOW = 100ms (idle). Unified: FAST/SLOW only.
     * Separated: all three. Downgraded by sweeps, upgraded by MarkActive. */
    enum TimerState : uint8_t { TIMER_FAST = 0, TIMER_MEDIUM = 1, TIMER_SLOW = 2 };
    std::atomic<uint8_t> timer_state_{TIMER_FAST};

    // ==================== Separated mode members ====================
    // Only used when UBS_TX_RX_SEPARATED=true. Unified members above are
    // preserved for fallback (UBS_TX_RX_SEPARATED=false).

    /// @brief TX poller's own epoll fd (not SHARE_JFR_RX_RUNNER).
    ///        timer_fd_, stop_fd_, and per-jetty TX interrupt fds are
    ///        registered here. Created in StartSeparated().
    int own_epoll_fd_ = -1;

    /// @brief Stop eventfd: written by Stop() to wake epoll_wait so
    ///        poll_thread_ can exit and be joined (K7 join-first).
    int stop_fd_ = -1;

    /// @brief RX safe timer fd: 100us fallback timer registered to
    ///        SHARE_JFR_RX_RUNNER. Covers lost RX interrupts in POOL
    ///        mode (ack→rearm gaps). B3 fix.
    int rx_safe_timer_fd_ = -1;

    /// @brief Independent poll thread for TX CQE reaping.
    std::thread poll_thread_;

    /// @brief Timer event object (lifecycle owned by TxCqePoller).
    umq::UmqTpTxEpollRunnerOps::TxEpollEvent *timer_ev_{nullptr};

    /// @brief Stop event object (lifecycle owned by TxCqePoller).
    umq::UmqTpTxEpollRunnerOps::TxEpollEvent *stop_ev_{nullptr};

    /// @brief Wake event object (NotifyPosted → wake TX poller thread).
    umq::UmqTpTxEpollRunnerOps::TxEpollEvent *wake_ev_{nullptr};

    /// @brief Per-jetty TX interrupt fd entry. Each tp_idx gets its own
    ///        interrupt fd registered to own_epoll_fd_ with EPOLLET.
    struct TxInterruptEntry {
        int fd{-1};
        uint64_t main_umq{0};
        uint32_t tp_idx{0};
        umq::UmqTpTxEpollRunnerOps::TxEpollEvent *ev{nullptr};
    };
    std::vector<TxInterruptEntry> tx_interrupt_fds_;

    /// @brief Deferred-release queue for TxEpollEvent objects unregistered
    ///        during a round. RunInThread batch-frees at round end (H3).
    std::vector<umq::UmqTpTxEpollRunnerOps::TxEpollEvent *> removed_tx_events_;

    /// @brief Separated mode Start: creates own_epoll_fd_, timer_fd_ (100ms
    ///        adaptive), stop_fd_, rx_notify_fd_ (registered to RX runner),
    ///        rx_safe_timer_fd_ (100ms, registered to RX runner), starts
    ///        poll_thread_.
    int StartSeparated();

    /// @brief Separated mode poll thread body: epoll_wait on own_epoll_fd_,
    ///        handles TP_TX_TIMER (TxSweepOnce + adaptive period) and STOP
    ///        (break loop). Batch-frees removed_tx_events_ at round end (H3).
    void RunInThread() noexcept;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_TX_CQE_POLLER_H

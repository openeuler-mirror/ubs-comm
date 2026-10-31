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

#include "ubsocket_tx_cqe_poller.h"

#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <algorithm>
#include <iterator>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_logger.h"
#include "common/ubsocket_port_cooldown.h"
#include "common/ubsocket_scope_exit.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_socket_helper.h"
#include "core/umq/umq_socket.h"
#include "core/umq/umq_tx_helper.h"
#include "ubsocket_bigdata.h"
#include "ubsocket_data_tx.h"
#include "ubsocket_socket.h"
#include "under_api/dl_libc_api.h"
#include "under_api/dl_umq_api.h"

namespace ock {
namespace ubs {
TxCqePoller::TxCqePoller()
{
    /* mutex_ must exist before any RegisterOrphanSweep / SweepOrphanPools
     * call. In POOL mode, UmqTransportPool::WarmUp invokes
     * RegisterOrphanSweep during UmqBackend::UmqInit, which runs BEFORE
     * Start() (Start() is called from SocketBase::Create, i.e. when the
     * first UB socket is created). Without this ctor init, RegisterOrphanSweep
     * would lock a null mutex_. Lock ops are already registered by brpc
     * at this point. */
    mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
}

TxCqePoller::~TxCqePoller()
{
    Stop();
}

int TxCqePoller::Start()
{
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (shutdown_.load(std::memory_order_acquire)) {
        return -1;
    }
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return 0;
    }

    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        /* Separated mode: delegate to StartSeparated. The started_ flag is
         * already set; StartSeparated will handle the rest. On failure,
         * reset started_ so a retry is possible. */
        int ret = StartSeparated();
        if (ret != 0) {
            started_.store(false, std::memory_order_release);
        }
        return ret;
    }

    /* Unified mode (original logic, preserved for fallback) */
    auto started_restorer = MakeScopeExit([this]() { started_ = false; });

    /* mutex_ is created in the ctor so RegisterOrphanSweep (which runs
     * before Start() in POOL mode) finds it valid. Just defend against
     * a failed create (e.g. OOM) here. */
    if (mutex_ == nullptr) {
        UBS_VLOG_ERR("TxCqePoller mutex create failed.\n");
        return -1;
    }

    /* Timer period: both flag=ON and flag=OFF start at 100us (FAST) to
     * prevent SQ-full under burst. Adaptive SLOW switching (to Fallback_MS)
     * happens when active set becomes empty; MarkActive switches back to
     * FAST immediately on new post. flag=ON also relies on the eventfd
     * (NotifyPosted) for us-level wake from DEEP_IDLE. */
    const bool unifiedEnabled = GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED;
    const auto timerPeriodNs = static_cast<int64_t>(GlobalSetting::UBS_TX_POLLER_FAST_PERIOD_US) * 1000LL;

    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd_ < 0) {
        UBS_VLOG_ERR("TxCqePoller timerfd_create failed: %d.\n", errno);
        return -1;
    }
    auto timer_destroyer = MakeScopeExit([this]() {
        LibcApi::close(timer_fd_);
        timer_fd_ = -1;
    });

    struct itimerspec interval;
    interval.it_value.tv_sec = 0;
    interval.it_value.tv_nsec = timerPeriodNs;
    interval.it_interval.tv_sec = 0;
    interval.it_interval.tv_nsec = timerPeriodNs;
    if (timerfd_settime(timer_fd_, 0, &interval, nullptr) < 0) {
        UBS_VLOG_ERR("TxCqePoller timerfd_settime failed: %d.\n", errno);
        return -1;
    }

    /* flag=ON: create wake eventfd for NotifyPosted. */
    if (unifiedEnabled) {
        wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd_ < 0) {
            UBS_VLOG_ERR("TxCqePoller wake eventfd_create failed: %d.\n", errno);
            return -1;
        }
    }
    auto wake_destroyer = MakeScopeExit([this]() {
        if (wake_fd_ >= 0) {
            LibcApi::close(wake_fd_);
            wake_fd_ = -1;
        }
    });

    stopped_ = false;
    sleeping_.store(false, std::memory_order_relaxed);
    ResetInflightStateOnStart();
    /* Both flag=ON and flag=OFF start in FAST. Resetting active_local_ here
     * (instead of Stop) is race-free: the timer is not yet registered on the
     * runner epoll, so no sweep can be iterating it. Stale entries may exist
     * from before Stop() (Stop cannot touch the sweep thread's private
     * vector while the runner might be mid-sweep). */
    timer_state_.store(TimerState::TIMER_FAST, std::memory_order_relaxed);
    if (!active_local_.empty()) {
        active_count_.fetch_sub(active_local_.size(), std::memory_order_relaxed);
        active_local_.clear();
    }

    /* Register the timer_fd onto the SHARE_JFR_RX_RUNNER epoll so that TX
     * CQE polling shares the same bthread as RX CQE processing.  This
     * eliminates a separate EventDispatcher consumer and avoids bthread
     * scheduling latency between the two poll paths. */
    auto &runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);
    if (runner.Start() != 0) {
        UBS_VLOG_ERR("TxCqePoller SHARE_JFR_RX_RUNNER start failed.\n");
        return -1;
    }

    RunnerEventData event_data{};
    event_data.event_data.type = RUNNER_EVENT_TYPE_TX_CQE_TIMER;
    event_data.event_data.data = static_cast<uint64_t>(timer_fd_);
    struct epoll_event ev = {.events = EPOLLIN, .data = {.u64 = event_data.u64}};
    if (runner.AddEpollEvent(timer_fd_, &ev, nullptr) != 0) {
        UBS_VLOG_ERR("TxCqePoller AddEpollEvent to SHARE_JFR_RX_RUNNER failed: %d.\n", errno);
        return -1;
    }

    /* flag=ON: also register wake_fd_ as a TX_WAKE event. */
    if (unifiedEnabled) {
        RunnerEventData wake_data{};
        wake_data.event_data.type = RUNNER_EVENT_TYPE_TX_WAKE;
        wake_data.event_data.data = static_cast<uint64_t>(wake_fd_);
        struct epoll_event wake_ev = {.events = EPOLLIN, .data = {.u64 = wake_data.u64}};
        if (runner.AddEpollEvent(wake_fd_, &wake_ev, nullptr) != 0) {
            UBS_VLOG_ERR("TxCqePoller AddEpollEvent(wake) to SHARE_JFR_RX_RUNNER failed: %d.\n", errno);
            return -1;
        }
    }

    timer_destroyer.Deactivate();
    wake_destroyer.Deactivate();
    started_restorer.Deactivate();

    /* Dedicated teardown thread: retired sockets are drained/destroyed here,
     * off both the brpc workers and the shared-JFR RX runner. */
    StartReaper();
    /* Deferred releases (ArraySet::OverrideItem/RemoveItem) wake the reaper too;
     * without this only a successful link's close ever drained them (issue #49). */
    ArraySet<Socket>::GetInstance().SetDeferredNotifier(&TxCqePoller::DeferredNotifierThunk, this);
    return 0;
}

void TxCqePoller::DeferredNotifierThunk(void *ctx) noexcept
{
    auto *self = static_cast<TxCqePoller *>(ctx);
    if (self != nullptr) {
        self->NotifyDeferred();
    }
}

void TxCqePoller::NotifyDeferred() noexcept
{
    {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        deferred_signal_ = true;
    }
    retire_cv_.notify_one();
}

void TxCqePoller::DrainDeferred() noexcept
{
    /* Dropping the last reference runs ~UmqSocket inline. Do not hold the
     * non-recursive pool-touch mutex here: UnbindAndFlushRemoteUmq and
     * DestroyLocalUmq acquire it around their own drain/destroy operations.
     * ArraySet protects its deferred queue separately and drops references
     * after releasing that queue's lock. */
    const size_t released = ArraySet<Socket>::GetInstance().DrainDeferredRelease();
    if (released > 0) {
        /* Deferred releases also run ~UmqSocket (e.g. failed handshakes whose
         * links had in-flight WRs): their nodes can return residual CQEs to
         * the pool — re-arm the orphan gate. */
        MarkOrphanPending();
    }
    if (released >= kDeferredDrainReportThreshold) {
        UBS_VLOG_DEBUG("deferred release drained %zu sockets in one round\n", released);
    }
    /* 锁外重试销毁内联路径失败的 umq handle（原 3 次 + 500ms 策略）。 */
    DrainDeferredUmqDestroy();
}

void TxCqePoller::DeferUmqDestroy(uint64_t umq_handle) noexcept
{
    if (umq_handle == UMQ_INVALID_HANDLE) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(deferred_umq_mutex_);
        deferred_umq_.push_back(umq_handle);
    }
    UBS_VLOG_WARN("umq_destroy deferred to reaper (lock-free retry), local umq: %llu\n",
                  static_cast<unsigned long long>(umq_handle));
    NotifyDeferred();
}

void TxCqePoller::DrainDeferredUmqDestroy() noexcept
{
    std::vector<uint64_t> batch;
    {
        std::lock_guard<std::mutex> lk(deferred_umq_mutex_);
        if (deferred_umq_.empty()) {
            return;
        }
        batch.swap(deferred_umq_);
    }
    for (uint64_t umq_handle : batch) {
        int ret = UMQ_FAIL;
        for (int i = 0; i < UMQ_DESTROY_MAX_RETRIES; ++i) {
            {
                std::unique_lock<std::mutex> lk(tx_pool_touch_mutex_);
                ret = UmqApi::umq_destroy(umq_handle);
            }
            if (ret == UMQ_SUCCESS) {
                break;
            }
            UBS_VLOG_ERR("deferred umq_destroy retry %d/%d failed, local umq: %llu, ret: %d\n", i + 1,
                         UMQ_DESTROY_MAX_RETRIES, static_cast<unsigned long long>(umq_handle), ret);
            if (i < UMQ_DESTROY_MAX_RETRIES - 1) {
                usleep(UMQ_DESTROY_RETRY_INTERVAL_US);
            }
        }
        if (ret != UMQ_SUCCESS) {
            UBS_VLOG_ERR("deferred umq_destroy failed after %d retries, local umq: %llu, ret: %d, "
                         "URMA resources will leak\n",
                         UMQ_DESTROY_MAX_RETRIES, static_cast<unsigned long long>(umq_handle), ret);
        }
    }
}

// ==================== Separated mode implementation ====================

int TxCqePoller::StartSeparated()
{
    /* Idempotent: if own_epoll_fd_ already exists, Start was called before
     * (e.g. by WarmUp before first socket create). */
    if (own_epoll_fd_ >= 0) {
        return 0;
    }

    if (mutex_ == nullptr) {
        UBS_VLOG_ERR("TxCqePoller mutex is null in StartSeparated.\n");
        return -1;
    }

    stopped_ = false;
    sleeping_.store(false, std::memory_order_relaxed);
    ResetInflightStateOnStart();
    timer_state_.store(TimerState::TIMER_FAST, std::memory_order_relaxed);
    if (!active_local_.empty()) {
        active_count_.fetch_sub(active_local_.size(), std::memory_order_relaxed);
        active_local_.clear();
    }

    // 1. Create own epoll fd
    own_epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    if (own_epoll_fd_ < 0) {
        UBS_VLOG_ERR("StartSeparated epoll_create1 failed: %d.\n", errno);
        return -1;
    }
    auto epoll_destroyer = MakeScopeExit([this]() {
        LibcApi::close(own_epoll_fd_);
        own_epoll_fd_ = -1;
    });

    // 2. Create timer_fd (adaptive: FAST/MEDIUM/SLOW tri-state)
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd_ < 0) {
        UBS_VLOG_ERR("StartSeparated timerfd_create failed: %d.\n", errno);
        return -1;
    }
    auto timer_destroyer = MakeScopeExit([this]() {
        LibcApi::close(timer_fd_);
        timer_fd_ = -1;
    });
    // TX timer: tri-state adaptive — FAST (UBS_TX_TIMER_INTERVAL_US, default
    // 100us) when active + CQEs reaped; MEDIUM (UBS_TX_POLLER_MEDIUM_MS,
    // default 1ms) when active but no CQEs; SLOW (UBS_TX_POLLER_FALLBACK_MS,
    // default 100ms) when active set empty. MarkActive upgrades to FAST on
    // every post. TX interrupt is the primary CQE reaper; timer is fallback.
    const uint64_t tx_interval_ns = static_cast<uint64_t>(GlobalSetting::UBS_TX_TIMER_INTERVAL_US) * 1000ULL;
    struct itimerspec interval;
    interval.it_value.tv_sec = 0;
    interval.it_value.tv_nsec = static_cast<long>(tx_interval_ns);
    interval.it_interval.tv_sec = 0;
    interval.it_interval.tv_nsec = static_cast<long>(tx_interval_ns);
    if (timerfd_settime(timer_fd_, 0, &interval, nullptr) < 0) {
        UBS_VLOG_ERR("StartSeparated timerfd_settime failed: %d.\n", errno);
        return -1;
    }

    // Register timer_fd_ to own_epoll_fd_ with TxEpollEvent encoding
    timer_ev_ = new (std::nothrow) umq::UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_TP_TX_TIMER, 0, 0, timer_fd_};
    if (timer_ev_ == nullptr) {
        UBS_VLOG_ERR("StartSeparated alloc timer_ev_ failed.\n");
        return -1;
    }
    auto timer_ev_destroyer = MakeScopeExit([this]() {
        delete timer_ev_;
        timer_ev_ = nullptr;
    });
    struct epoll_event timer_ev_reg = {.events = EPOLLIN,
                                       .data = {.u64 = reinterpret_cast<uintptr_t>(timer_ev_)}};
    if (epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &timer_ev_reg) < 0) {
        UBS_VLOG_ERR("StartSeparated epoll_ctl(timer) failed: %d.\n", errno);
        delete timer_ev_;
        timer_ev_ = nullptr;
        return -1;
    }

    // 3. Create stop_fd (eventfd for Stop() wakeup)
    stop_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (stop_fd_ < 0) {
        UBS_VLOG_ERR("StartSeparated eventfd(stop) failed: %d.\n", errno);
        return -1;
    }
    auto stop_destroyer = MakeScopeExit([this]() {
        LibcApi::close(stop_fd_);
        stop_fd_ = -1;
    });
    stop_ev_ = new (std::nothrow) umq::UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_STOP, 0, 0, stop_fd_};
    if (stop_ev_ == nullptr) {
        UBS_VLOG_ERR("StartSeparated alloc stop_ev_ failed.\n");
        return -1;
    }
    auto stop_ev_destroyer = MakeScopeExit([this]() {
        delete stop_ev_;
        stop_ev_ = nullptr;
    });
    struct epoll_event stop_ev_reg = {.events = EPOLLIN,
                                      .data = {.u64 = reinterpret_cast<uintptr_t>(stop_ev_)}};
    if (epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, stop_fd_, &stop_ev_reg) < 0) {
        UBS_VLOG_ERR("StartSeparated epoll_ctl(stop) failed: %d.\n", errno);
        delete stop_ev_;
        stop_ev_ = nullptr;
        return -1;
    }

    // 3b. Create wake_fd_ (eventfd for NotifyPosted → wake TX poller thread).
    // Registered to own_epoll_fd_ so the independent TX poller thread
    // gets woken on user-thread PostSend (us-level response, not 1ms timer).
    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        UBS_VLOG_ERR("StartSeparated eventfd(wake) failed: %d.\n", errno);
        return -1;
    }
    auto wake_destroyer = MakeScopeExit([this]() {
        LibcApi::close(wake_fd_);
        wake_fd_ = -1;
    });
    wake_ev_ = new (std::nothrow) umq::UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_TX_WAKE, 0, 0, wake_fd_};
    if (wake_ev_ == nullptr) {
        UBS_VLOG_ERR("StartSeparated alloc wake_ev_ failed.\n");
        return -1;
    }
    auto wake_ev_destroyer = MakeScopeExit([this]() {
        delete wake_ev_;
        wake_ev_ = nullptr;
    });
    struct epoll_event wake_ev_reg = {.events = EPOLLIN,
                                      .data = {.u64 = reinterpret_cast<uintptr_t>(wake_ev_)}};
    if (epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &wake_ev_reg) < 0) {
        UBS_VLOG_ERR("StartSeparated epoll_ctl(wake) failed: %d.\n", errno);
        delete wake_ev_;
        wake_ev_ = nullptr;
        return -1;
    }

    // 4. Create rx_safe_timer_fd_ (100us, register to SHARE_JFR_RX_RUNNER)
    auto &rx_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);
    if (rx_runner.Start() != 0) {
        UBS_VLOG_ERR("StartSeparated SHARE_JFR_RX_RUNNER start failed.\n");
        return -1;
    }
    rx_safe_timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (rx_safe_timer_fd_ < 0) {
        UBS_VLOG_ERR("StartSeparated timerfd_create(rx_safe) failed: %d.\n", errno);
        return -1;
    }
    auto rx_timer_destroyer = MakeScopeExit([this]() {
        LibcApi::close(rx_safe_timer_fd_);
        rx_safe_timer_fd_ = -1;
    });
    // RX safe timer: configurable interval (default 100us) — safety-net
    // TxSweepOnce + RX CQE rearm in RX runner.
    const uint64_t rx_interval_ns = static_cast<uint64_t>(GlobalSetting::UBS_RX_SAFE_TIMER_INTERVAL_US) * 1000ULL;
    struct itimerspec rx_interval;
    rx_interval.it_value.tv_sec = 0;
    rx_interval.it_value.tv_nsec = static_cast<long>(rx_interval_ns);
    rx_interval.it_interval.tv_sec = 0;
    rx_interval.it_interval.tv_nsec = static_cast<long>(rx_interval_ns);
    if (timerfd_settime(rx_safe_timer_fd_, 0, &rx_interval, nullptr) < 0) {
        UBS_VLOG_ERR("StartSeparated timerfd_settime(rx_safe) failed: %d.\n", errno);
        return -1;
    }
    RunnerEventData rx_timer_data{};
    rx_timer_data.event_data.type = RUNNER_EVENT_TYPE_RX_SAFE_TIMER;
    rx_timer_data.event_data.data = static_cast<uint64_t>(rx_safe_timer_fd_);
    struct epoll_event rx_timer_ev = {.events = EPOLLIN, .data = {.u64 = rx_timer_data.u64}};
    if (rx_runner.AddEpollEvent(rx_safe_timer_fd_, &rx_timer_ev, nullptr) != 0) {
        UBS_VLOG_ERR("StartSeparated AddEpollEvent(rx_safe_timer) failed: %d.\n", errno);
        return -1;
    }

    // 5. Start independent poll thread
    poll_thread_ = std::thread([this]() { RunInThread(); });

    // 6. Start reaper (same as unified)
    StartReaper();
    ArraySet<Socket>::GetInstance().SetDeferredNotifier(&TxCqePoller::DeferredNotifierThunk, this);

    // Deactivate all scope-exit destroyers (success path)
    epoll_destroyer.Deactivate();
    timer_destroyer.Deactivate();
    stop_destroyer.Deactivate();
    wake_destroyer.Deactivate();
    rx_timer_destroyer.Deactivate();
    timer_ev_destroyer.Deactivate();
    stop_ev_destroyer.Deactivate();
    wake_ev_destroyer.Deactivate();

    return 0;
}

void TxCqePoller::RunInThread() noexcept
{
    pthread_setname_np(pthread_self(), "ubs_tx_poller");

    while (!stopped_.load(std::memory_order_acquire)) {
        struct epoll_event events[32];
        int nfds = epoll_wait(own_epoll_fd_, events, 32, -1);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            break; // EBADF etc: epoll closed by Stop
        }

        for (int i = 0; i < nfds; ++i) {
            auto *tx_evt = reinterpret_cast<umq::UmqTpTxEpollRunnerOps::TxEpollEvent *>(
                static_cast<uintptr_t>(events[i].data.u64));

            if (tx_evt->type == RUNNER_EVENT_TYPE_TP_TX_TIMER) {
                uint64_t expirations;
                /* drain timerfd; return value ignored by design */
                [[maybe_unused]] ssize_t rc = read(tx_evt->timer_fd, &expirations, sizeof(expirations));
                TxSweepOnce(true, true);
            } else if (tx_evt->type == RUNNER_EVENT_TYPE_TX_WAKE) {
                // NotifyPosted from user thread: TxSweepOnce for us-level
                // response. Uses umq_poll(TX) (O(CQE count)) instead of
                // SweepAllSockets (O(N=512 sockets)) to avoid READ CQE
                // stalls under high concurrency.
                uint64_t val = 0;
                /* drain eventfd; return value ignored by design */
                [[maybe_unused]] ssize_t rc = read(tx_evt->timer_fd, &val, sizeof(val));
                TxSweepOnce(true, true);
            } else if (tx_evt->type == RUNNER_EVENT_TYPE_TP_TX) {
                // Per-jetty TX interrupt: ack + poll CQEs + rearm
                ProcessTxInterrupt(tx_evt->umq_handle, tx_evt->tp_idx);
            } else if (tx_evt->type == RUNNER_EVENT_TYPE_STOP) {
                // Stop() wakeup: exit loop
                uint64_t val = 0;
                /* drain eventfd; return value ignored by design */
                [[maybe_unused]] ssize_t rc = read(tx_evt->timer_fd, &val, sizeof(val));
                break;
            }
            // TP_TX interrupt events handled by ProcessTxInterrupt (Issue 4)
        }

        if (stopped_.load(std::memory_order_acquire)) {
            break;
        }

        /* Spin-poll TX CQEs while WRs are inflight. After processing epoll
         * events (interrupt/timer/wake), if TX WRs are still on the wire,
         * spin-poll per-jetty TX CQEs to catch bigdata READ completions
         * (~20-30us after post) without waiting for the next interrupt/timer
         * wakeup. This closes the latency gap vs unified mode where the RX
         * runner spin loop harvests TX CQEs with ~0us delay.
         *
         * No mutex: TX poller thread is the sole owner of tx_pool_touch_mutex_.
         * PollUmqTxByTpIdx is O(CQE count) per jetty — same as ProcessTxInterrupt
         * (commit fe5761f2). No ack/rearm: the interrupt was already acked+rearmed
         * in the event processing loop above; new CQEs after rearm will trigger
         * the next edge-triggered interrupt.
         *
         * Bounded: SPIN_ROUNDS caps total spin (~32us at ~1us/round); SPIN_IDLE
         * exits early when no CQEs arrive for consecutive rounds. Only spins
         * when AnyReadInflight() (RDMA READ WRs in flight) — pure SEND traffic
         * never spins, so there is zero CPU overhead when idle. */
        if (GlobalSetting::UBS_TX_RX_SEPARATED && AnyReadInflight()) {
            const uint32_t spinMaxRounds = GlobalSetting::UBS_TX_POLLER_SEP_SPIN_ROUNDS;
            const uint32_t spinMaxIdle = GlobalSetting::UBS_TX_POLLER_SEP_SPIN_IDLE;
            uint32_t idleRounds = 0;
            for (uint32_t round = 0; round < spinMaxRounds; ++round) {
                bool spinProgress = false;
                for (const auto &entry : tx_interrupt_fds_) {
                    if (entry.fd < 0 || entry.main_umq == UMQ_INVALID_HANDLE) {
                        continue;
                    }
                    if (umq::UmqTxHelper::PollUmqTxByTpIdx(entry.main_umq, entry.tp_idx) > 0) {
                        spinProgress = true;
                    }
                }
                if (spinProgress) {
                    idleRounds = 0;
                } else if (++idleRounds >= spinMaxIdle) {
                    break;
                }
            }
        }

        // H3: batch-free TxEpollEvent objects unregistered this round
        for (auto *ev : removed_tx_events_) {
            delete ev;
        }
        removed_tx_events_.clear();
    }
}

void TxCqePoller::SetTimerPeriod(int ms) noexcept
{
    if (timer_fd_ < 0) {
        return;
    }
    struct itimerspec interval;
    interval.it_value.tv_sec = 0;
    interval.it_value.tv_nsec = static_cast<int64_t>(ms) * 1'000'000LL;
    interval.it_interval.tv_sec = 0;
    interval.it_interval.tv_nsec = static_cast<int64_t>(ms) * 1'000'000LL;
    (void)timerfd_settime(timer_fd_, 0, &interval, nullptr);
    timer_state_.store(TimerState::TIMER_SLOW, std::memory_order_relaxed);
}

bool TxCqePoller::ActiveSetEmpty() const noexcept
{
    return active_count_.load(std::memory_order_relaxed) == 0;
}

Result TxCqePoller::RegisterTxInterruptFd(int fd, struct epoll_event &ev,
                                          umq::UmqTpTxEpollRunnerOps::TxEpollEvent *ev_obj,
                                          uint64_t main_umqh, uint32_t tp_idx)
{
    if (own_epoll_fd_ < 0) {
        UBS_VLOG_ERR("RegisterTxInterruptFd: own_epoll_fd_ not ready\n");
        return UBS_ERROR;
    }
    if (epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        UBS_VLOG_ERR("RegisterTxInterruptFd: epoll_ctl(ADD) failed: %d\n", errno);
        return UBS_ERROR;
    }
    tx_interrupt_fds_.push_back({fd, main_umqh, tp_idx, ev_obj});
    return UBS_OK;
}

void TxCqePoller::UnregisterTxInterruptFd(int fd)
{
    if (own_epoll_fd_ < 0) {
        return;
    }
    for (auto &entry : tx_interrupt_fds_) {
        if (entry.fd == fd && entry.ev != nullptr) {
            epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
            // H3: mark INVALID for in-flight events + defer delete
            entry.ev->umq_handle = UMQ_INVALID_HANDLE;
            removed_tx_events_.push_back(entry.ev);
            entry.ev = nullptr;
            entry.fd = -1; // mark as unregistered
            break;
        }
    }
}

void TxCqePoller::UnregisterTxInterrupts(uint64_t main_umqh)
{
    if (own_epoll_fd_ < 0) {
        return;
    }
    for (auto &entry : tx_interrupt_fds_) {
        if (entry.main_umq == main_umqh && entry.fd >= 0) {
            epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, entry.fd, nullptr);
            if (entry.ev != nullptr) {
                entry.ev->umq_handle = UMQ_INVALID_HANDLE;
                removed_tx_events_.push_back(entry.ev);
                entry.ev = nullptr;
            }
            entry.fd = -1;
        }
    }
}

bool TxCqePoller::IsTxInterruptFdRegistered(int fd) const noexcept
{
    for (const auto &entry : tx_interrupt_fds_) {
        if (entry.fd == fd) {
            return true;
        }
    }
    return false;
}

void TxCqePoller::ProcessTxInterrupt(uint64_t main_umq, uint32_t tp_idx) noexcept
{
    // K3: invalid handle check — deferred-release marker from H3
    if (main_umq == UMQ_INVALID_HANDLE) {
        return;
    }

    // K4: try-lock tx_pool_touch_mutex_ to serialize with reaper's umq_destroy.
    // Lock is ONLY held for ack (umq_get_cq_event touches the pool). Sweep
    // must be outside the lock — TxSweepOnce does its own try_lock.
    {
        std::unique_lock<std::mutex> pool_lk(tx_pool_touch_mutex_, std::try_to_lock);
        if (!pool_lk.owns_lock()) {
            // K4: EPOLLET edge consumed — must ack + rearm before skip
            umq_interrupt_option_t ack_option = {
                UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
                UMQ_IO_TX, UMQ_FD_IO, tp_idx};
            UmqApi::umq_get_cq_event(main_umq, &ack_option);
            UmqApi::umq_rearm_interrupt(main_umq, false, &ack_option);
            return;
        }
        // Step 1: ack interrupt
        umq_interrupt_option_t tx_option = {
            UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX, UMQ_FD_IO, tp_idx};
        if (UmqApi::umq_get_cq_event(main_umq, &tx_option) < 0) {
            UmqApi::umq_rearm_interrupt(main_umq, false, &tx_option);
            return;
        }
    } // lock released

    // Step 2: reap TX CQEs for this specific tp_idx (per-jetty interrupt).
    // PollUmqTxByTpIdx does a single umq_poll with FLAG_TP_HANDLE_IDX —
    // O(CQE count) instead of TxSweepOnce's O(active set size). Full CQE
    // processing (ProcessTxCqe, HandleTxCompletion, NotifyReaped,
    // tx_queue_avail_num_ update, NotifyWritable) is reused via
    // PollUmqTxInternal. RetryPendingReads / SweepExpired / orphan sweep
    // are covered by the adaptive timer (20us/1ms/100ms).
    (void)umq::UmqTxHelper::PollUmqTxByTpIdx(main_umq, tp_idx);

    // Step 3: rearm (non-solicited: all TX CQEs trigger, not just SOLICITED-flagged)
    umq_interrupt_option_t tx_option = {
        UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
        UMQ_IO_TX, UMQ_FD_IO, tp_idx};
    UmqApi::umq_rearm_interrupt(main_umq, false, &tx_option);
}

void TxCqePoller::Stop()
{
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    shutdown_.store(true, std::memory_order_release);
    bool expected = true;
    if (!started_.compare_exchange_strong(expected, false)) {
        return;
    }

    stopped_ = true;

    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        // K7: join-first ordering — write stop_fd BEFORE join, cleanup AFTER join.
        // This prevents close-race: TX thread may still write rx_notify_fd_ while
        // we're cleaning up if we close first.
        if (stop_fd_ >= 0) {
            (void)eventfd_write(stop_fd_, 1);
        }

        // Join poll thread BEFORE any fd/epoll cleanup (K7)
        if (poll_thread_.joinable()) {
            poll_thread_.join();
        }

        // Now safe to cleanup: TX thread is joined, no concurrent access
        auto &rx_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);

        // Deregister rx_safe_timer_fd_ from RX runner
        if (rx_safe_timer_fd_ >= 0) {
            rx_runner.DelEpollEvent(rx_safe_timer_fd_);
            LibcApi::close(rx_safe_timer_fd_);
            rx_safe_timer_fd_ = -1;
        }

        // Deregister tx interrupt fds from own_epoll_fd_ (don't close — fd owned by pool)
        if (own_epoll_fd_ >= 0) {
            for (auto &entry : tx_interrupt_fds_) {
                if (entry.fd >= 0) {
                    epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, entry.fd, nullptr);
                }
            }
            // Close timer_fd_, stop_fd_, own_epoll_fd_
            if (timer_fd_ >= 0) {
                epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, timer_fd_, nullptr);
                LibcApi::close(timer_fd_);
                timer_fd_ = -1;
            }
            if (stop_fd_ >= 0) {
                epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, stop_fd_, nullptr);
                LibcApi::close(stop_fd_);
                stop_fd_ = -1;
            }
            if (wake_fd_ >= 0) {
                epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, wake_fd_, nullptr);
                LibcApi::close(wake_fd_);
                wake_fd_ = -1;
            }
            LibcApi::close(own_epoll_fd_);
            own_epoll_fd_ = -1;
        }

        // Free event objects
        delete timer_ev_;
        timer_ev_ = nullptr;
        delete stop_ev_;
        stop_ev_ = nullptr;
        delete wake_ev_;
        wake_ev_ = nullptr;
        for (auto &entry : tx_interrupt_fds_) {
            delete entry.ev;
            entry.ev = nullptr;
        }
        tx_interrupt_fds_.clear();
        for (auto *ev : removed_tx_events_) {
            delete ev;
        }
        removed_tx_events_.clear();

        // Common cleanup (same as unified)
        {
            Locker lock(mutex_);
            sockets_.clear();
            orphan_main_umqs_.clear();
        }
        // Seize the active-set pending stack (same as unified)
        {
            Socket *pending = pending_head_.exchange(nullptr, std::memory_order_acq_rel);
            size_t seized = 0;
            while (pending != nullptr) {
                Socket *next = pending->tx_poller_next_.load(std::memory_order_relaxed);
                pending->tx_poller_next_.store(nullptr, std::memory_order_relaxed);
                pending->DecreaseRef();
                pending = next;
                ++seized;
            }
            if (seized != 0) {
                active_count_.fetch_sub(seized, std::memory_order_relaxed);
            }
        }
        ArraySet<Socket>::GetInstance().SetDeferredNotifier(nullptr, nullptr);
        StopReaper();
        if (mutex_ != nullptr) {
            LockRegistry::LOCK_OPS.destroy(mutex_);
            mutex_ = nullptr;
        }
        return;
    }

    // Unified mode Stop (original logic, preserved for fallback)
    /* Deregister wake_fd_ first (before timer_fd_) so that any in-flight
     * NotifyPosted call observes stopped_=true and returns without writing
     * the now-closed fd. Order matters for the close-race window. */
    auto &runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);
    if (wake_fd_ >= 0) {
        runner.DelEpollEvent(wake_fd_);
        LibcApi::close(wake_fd_);
        wake_fd_ = -1;
    }

    if (timer_fd_ >= 0) {
        runner.DelEpollEvent(timer_fd_);
        LibcApi::close(timer_fd_);
        timer_fd_ = -1;
    }

    {
        Locker lock(mutex_);
        sockets_.clear();
        orphan_main_umqs_.clear();
    }
    /* Seize the pending stack and drop its stack-owned refs: the atomic
     * exchange is race-free vs both producers (MarkActive's CAS push) and a
     * mid-round sweep (DrainPending's exchange). active_local_ is
     * intentionally NOT touched here: the runner thread may still be
     * mid-sweep iterating it (it is stopped only later in the uninit
     * sequence), so clearing it would race. Start() resets it before
     * re-registering the timer. A producer that already won a socket's flag
     * but has not pushed yet leaks its stack ref — same window as the
     * pre-lock-free code losing a push_back behind Stop's clear, harmless
     * on this exit-only path. */
    {
        Socket *pending = pending_head_.exchange(nullptr, std::memory_order_acq_rel);
        size_t seized = 0;
        while (pending != nullptr) {
            Socket *next = pending->tx_poller_next_.load(std::memory_order_relaxed);
            pending->tx_poller_next_.store(nullptr, std::memory_order_relaxed);
            pending->DecreaseRef(); /* drop the stack-owned ref */
            pending = next;
            ++seized;
        }
        if (seized != 0) {
            active_count_.fetch_sub(seized, std::memory_order_relaxed);
        }
    }
    /* Stop being notified before the reaper goes away; ReleaseAll drains the rest at exit. */
    ArraySet<Socket>::GetInstance().SetDeferredNotifier(nullptr, nullptr);
    /* Join the reaper; it drains the retire list before exiting (see StopReaper). */
    StopReaper();

    if (mutex_ != nullptr) {
        LockRegistry::LOCK_OPS.destroy(mutex_);
        mutex_ = nullptr;
    }
}

void TxCqePoller::NotifyInflight(uint32_t count) noexcept
{
    if (count == 0) {
        return;
    }
    inflight_wr_count_.fetch_add(count, std::memory_order_acq_rel);
    posted_since_sample_.store(true, std::memory_order_relaxed);
    MaybeSwitchToFast();
}

void TxCqePoller::NotifyReaped(uint32_t count) noexcept
{
    if (count == 0) {
        return;
    }
    /* 直接减，不做“减成负数就清零”的保护。RX/TX 分线程时，收 CQE 的线程可能
     * 先于提交线程的 NotifyInflight 执行，计数会短暂为负几微秒，随后那次
     * fetch_add 正好补平。用 store(0) 清零是非原子的读-改-写，还会把别的线程
     * 刚登记的额度一起抹掉，反而留下永久偏差：偏正会让 poller 一直空转
     * （CPU 100%），偏负会丢掉唤醒。 */
    const int64_t prev = inflight_wr_count_.fetch_sub(static_cast<int64_t>(count), std::memory_order_acq_rel);
    if (prev < static_cast<int64_t>(count)) {
        /* 属于正常竞态，随后那次 NotifyInflight 会补平。
         * 如果计数长期回不到 >= 0，说明有提交路径漏登记，这条日志就是线索。 */
        UBS_VLOG_DEBUG("tx inflight went negative: prev=%lld, reaped=%u\n", static_cast<long long>(prev), count);
    }
}

void TxCqePoller::NotifyReadInflight(uint32_t count) noexcept
{
    if (count == 0) {
        return;
    }
    read_inflight_count_.fetch_add(count, std::memory_order_acq_rel);
}

void TxCqePoller::NotifyReadReaped(uint32_t count) noexcept
{
    if (count == 0) {
        return;
    }
    /* 与 NotifyReaped 同一套规则：允许瞬时负值，不做清零。 */
    const int64_t prev = read_inflight_count_.fetch_sub(static_cast<int64_t>(count), std::memory_order_acq_rel);
    if (prev < static_cast<int64_t>(count)) {
        UBS_VLOG_DEBUG("tx READ inflight went negative: prev=%lld, reaped=%u\n", static_cast<long long>(prev), count);
    }
}

bool TxCqePoller::AnyReadInflight() const noexcept
{
    return read_inflight_count_.load(std::memory_order_acquire) > 0;
}

void TxCqePoller::ResetInflightStateOnStart() noexcept
{
    /* 两个计数一起清零：现在每种模式下 READ 都会登记，Stop/Start 之后若残留
     * 一个正值，AnyReadInflight() 会一直为真，poller 会永远自旋下去。
     * 正常生命周期里 Start 只跑一次，此刻还没建 socket，计数必为 0；
     * 只有 Init→Uninit→Init 的二次启动才会清到非 0 值——那时上一轮可能仍有
     * READ 在途，其终态 CQE 会把清零后的计数打成负值（功能上无害，<=0 视为
     * 空闲，但可能让 stuck negative 告警误报），所以把旧值打出来便于定位。 */
    const int64_t prevWr = inflight_wr_count_.load(std::memory_order_relaxed);
    const int64_t prevRead = read_inflight_count_.load(std::memory_order_relaxed);
    if (prevWr != 0 || prevRead != 0) {
        UBS_VLOG_INFO("tx inflight reset on start, leftovers: wr=%lld, read=%lld\n",
                      static_cast<long long>(prevWr), static_cast<long long>(prevRead));
    }
    inflight_wr_count_.store(0, std::memory_order_relaxed);
    read_inflight_count_.store(0, std::memory_order_relaxed);
    /* 采样器状态也一起复位：重启后从新的统计窗口开始算。 */
    posted_since_sample_.store(false, std::memory_order_relaxed);
    last_sample_wr_.store(0, std::memory_order_relaxed);
    last_sample_read_.store(0, std::memory_order_relaxed);
    negative_sample_streak_.store(0, std::memory_order_relaxed);
    stall_warned_.store(false, std::memory_order_relaxed);
    negative_warned_.store(false, std::memory_order_relaxed);
    inflight_sample_ms_.store(0, std::memory_order_relaxed);
}

void TxCqePoller::MaybeSampleInflightCounters() noexcept
{
    const uint64_t nowMs = SocketConnHelper::GetTimeMs();
    uint64_t lastMs = inflight_sample_ms_.load(std::memory_order_relaxed);
    if (nowMs - lastMs < kInflightSampleIntervalMs) {
        return;
    }
    /* TX poller 和 RX runner 都会调到这里，用 CAS 保证每个区间只有一个线程
     * 真正采样，否则同一秒会被记两次，连续采样次数就不准了。 */
    if (!inflight_sample_ms_.compare_exchange_strong(lastMs, nowMs, std::memory_order_relaxed)) {
        return;
    }
    SampleInflightCounters();
}

void TxCqePoller::SampleInflightCounters() noexcept
{
    const int64_t wr = inflight_wr_count_.load(std::memory_order_acquire);
    const int64_t rd = read_inflight_count_.load(std::memory_order_acquire);
    const bool posted = posted_since_sample_.exchange(false, std::memory_order_acq_rel);
    const int64_t prevWr = last_sample_wr_.exchange(wr, std::memory_order_relaxed);
    const int64_t prevRd = last_sample_read_.exchange(rd, std::memory_order_relaxed);

    /* 卡住的情况：整个区间没有任何提交，计数却一点没降。
     * 真实 WR 的 CQE 15-20us 内就回来，一秒都不降只能是“只加不减”
     * （登记了却没回收，或者回收路径根本没跑）。
     * 告警只打一次，等计数重新流动后自动复位，避免刷屏。 */
    if (!posted && ((wr > 0 && wr >= prevWr) || (rd > 0 && rd >= prevRd))) {
        if (!stall_warned_.exchange(true, std::memory_order_relaxed)) {
            UBS_VLOG_WARN("tx inflight not draining: wr=%lld, read=%lld, active=%zu, separated=%d\n",
                          static_cast<long long>(wr), static_cast<long long>(rd), ActiveCount(),
                          static_cast<int>(GlobalSetting::UBS_TX_RX_SEPARATED));
        }
    } else if (wr < prevWr || rd < prevRd) {
        /* 只有计数确实在下降才复位锁存。稀疏流量下每次提交都会把 posted 置真，
         * 若无条件复位，就会变成“有提交就复位、下一个空闲区间再报一次”，
         * 最坏约每秒一条 WARN。 */
        stall_warned_.store(false, std::memory_order_relaxed);
    }

    /* 连续多次采样都是负值：正常的一瞬负值只有微秒级，跨不过 3 次采样，
     * 只能是某条提交路径漏登记（或者回收路径没跑）。 */
    if (wr < 0 || rd < 0) {
        const int32_t streak = negative_sample_streak_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (streak >= kInflightNegativeWarnSamples && !negative_warned_.exchange(true, std::memory_order_relaxed)) {
            UBS_VLOG_WARN("tx inflight stuck negative: wr=%lld, read=%lld, active=%zu, samples=%d\n",
                          static_cast<long long>(wr), static_cast<long long>(rd), ActiveCount(), streak);
        }
    } else {
        negative_sample_streak_.store(0, std::memory_order_relaxed);
        negative_warned_.store(false, std::memory_order_relaxed);
    }
}

void TxCqePoller::MarkActive(Socket *sock) noexcept
{
    if (sock == nullptr) {
        return;
    }
    /* Dekker with RetainOrDrop: the caller has just made this socket need a
     * sweep (posted a WR / queued a READ / armed a deadline); the fence
     * orders that store before the flag load below, and RetainOrDrop fences
     * between its flag clear and its re-check — so either we see the flag
     * cleared (and enqueue) or the sweep sees our work (and retains). */
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sock->tx_poller_active_.load(std::memory_order_relaxed)) {
        return; /* already in the active set (common case: 2nd+ WR on a busy link) */
    }
    if (stopped_.load(std::memory_order_acquire)) {
        return;
    }
    if (sock->tx_poller_active_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    /* Flag winner: publish the membership count BEFORE the push so
     * MaybeSwitchToSlow's authoritative ActiveCount() check can never
     * observe this socket as absent between its pre-filter and its check. */
    active_count_.fetch_add(1, std::memory_order_relaxed);
    /* Lock-free MPSC push onto the pending stack (Treiber; the single
     * consumer seizes the whole stack with one exchange, so the pop side
     * has no ABA window). The stack owns this ref until DrainPending adopts
     * it into active_local_. release publishes the link store above the
     * CAS; the sweep's acquire exchange pairs with it. */
    sock->IncreaseRef();
    Socket *head = pending_head_.load(std::memory_order_relaxed);
    do {
        sock->tx_poller_next_.store(head, std::memory_order_relaxed);
    } while (!pending_head_.compare_exchange_weak(head, sock, std::memory_order_release, std::memory_order_relaxed));
    /* Dekker with MaybeSwitchToSlow's downgrade: pairs with the seq_cst fence
     * after its timer_state_.store(SLOW). Without this fence both sides can
     * read stale (store buffering), leaving the timer stuck at SLOW while a
     * socket is active. */
    std::atomic_thread_fence(std::memory_order_seq_cst);
    MaybeSwitchToFast();
}

size_t TxCqePoller::ActiveCount() const noexcept
{
    return active_count_.load(std::memory_order_acquire);
}

void TxCqePoller::DrainPending() noexcept
{
    /* Sweep thread only, single consumer: seize the whole stack with one
     * exchange (acquire pairs with the producers' release CAS push), then
     * adopt each stack-owned ref into active_local_ (adopt_ref: no incref —
     * the membership ref moves with the entry; active_count_ unchanged). */
    Socket *head = pending_head_.exchange(nullptr, std::memory_order_acquire);
    while (head != nullptr) {
        Socket *next = head->tx_poller_next_.load(std::memory_order_relaxed);
        head->tx_poller_next_.store(nullptr, std::memory_order_relaxed);
        active_local_.emplace_back(head, SocketPtr::adopt_ref);
        head = next;
    }
}

static bool SocketNeedsSweep(const SocketPtr &sock, SocketBase *sockBase) noexcept
{
    if (sockBase != nullptr) {
        DataTxOps *txOps = sockBase->GetTxOps();
        if (txOps != nullptr &&
            txOps->tx_queue_avail_num_.load(std::memory_order_acquire) != GlobalSetting::UBS_TX_DEPTH) {
            return true; /* in-flight TX WRs: CQEs to reap */
        }
    }
    return UbsBigdata::NeedsPollerAttention(sock); /* pending/posted READs, deadline pins/ctxs */
}

bool TxCqePoller::DropUnregistered(const SocketPtr &sock, SocketBase *sockBase) noexcept
{
    /* The slot load that brought us here may predate a concurrent AddSocket: a
     * WR or READ posted before brpc registered the fd puts the socket into the
     * set while its slot is still -1. AddSocket stores the slot, then MarkActive
     * fences and loads tx_poller_active_; if that load saw the flag still set,
     * it skipped the push and relied on this entry. Clearing the flag and
     * dropping without a re-check then leaves the socket registered with work in
     * flight but outside the active set, and nothing re-marks it until it posts
     * again - which a server waiting for its READ completion never does (first
     * RPC stuck until another close opens the orphan sweep gate). Same
     * clear -> fence -> re-check as the idle branch of RetainOrDrop. */
    sock->tx_poller_active_.store(false, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sock->tx_poller_slot_.load(std::memory_order_acquire) >= 0 && SocketNeedsSweep(sock, sockBase)) {
        if (!sock->tx_poller_active_.exchange(true, std::memory_order_acq_rel)) {
            return true; /* registered meanwhile: we re-own the entry */
        }
        /* AddSocket's MarkActive won the flag and pushed a fresh entry onto the
         * pending stack - the next DrainPending picks that one up; drop ours. */
    }
    /* Still unregistered (DelSocket ran, or AddSocket has not run yet - it will
     * re-mark the socket itself): forget it without touching its ops. */
    return false;
}

bool TxCqePoller::RetainOrDrop(const SocketPtr &sock, SocketBase *sockBase) noexcept
{
    if (sock->tx_poller_slot_.load(std::memory_order_acquire) < 0) {
        /* Deregistered (DelSocket ran) or registering right now: see DropUnregistered. */
        return DropUnregistered(sock, sockBase);
    }
    if (SocketNeedsSweep(sock, sockBase)) {
        return true;
    }
    /* Looks idle: clear the flag, fence, re-check (see MarkActive). */
    sock->tx_poller_active_.store(false, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (SocketNeedsSweep(sock, sockBase)) {
        if (!sock->tx_poller_active_.exchange(true, std::memory_order_acq_rel)) {
            return true; /* no producer raced us: we re-own the entry */
        }
        /* A producer already re-marked it and pushed a fresh entry onto the
         * pending stack — the next DrainPending picks that one up; drop our
         * stale copy. */
    }
    return false;
}

bool TxCqePoller::AnyTxInflight() const noexcept
{
    return inflight_wr_count_.load(std::memory_order_acquire) > 0;
}

void TxCqePoller::NotifyPosted() noexcept
{
    if (stopped_.load(std::memory_order_acquire)) {
        return;
    }
    /* Unified mode: only write eventfd when poller is sleeping (DEEP_IDLE).
     * Separated mode: no-op — TX CQE reaping is driven by per-jetty TX
     * interrupts (us-level) + 100us timer (fallback). TX_WAKE eventfd is
     * redundant and saves ~1M syscalls/s under 512-connection load. */
    if (!GlobalSetting::UBS_TX_RX_SEPARATED && !sleeping_.load(std::memory_order_acquire)) {
        return;
    }
    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        return; /* no-op: TX interrupts + 100us timer cover all cases */
    }
    if (wake_fd_ < 0) {
        return;
    }
    /* Only pay the syscall when the poller is in deep sleep. EBADF is
     * expected during the close race window after Stop() flips stopped_
     * but before NotifyPosted observes it; downgrade to DEBUG. */
    if (eventfd_write(wake_fd_, 1) < 0 && errno != EBADF) {
        UBS_VLOG_ERR("TxCqePoller NotifyPosted eventfd_write failed: %d.\n", errno);
    }
}

void TxCqePoller::AddSocket(const SocketPtr &sock)
{
    if (sock == nullptr) {
        return;
    }

    Locker sLock(mutex_);
    /* O(1) membership via the socket's slot: a valid slot that still points
     * at this very socket means "already registered". (A stale slot — e.g.
     * after Stop() cleared the registry — is treated as not registered.) */
    const int32_t slot = sock->tx_poller_slot_.load(std::memory_order_relaxed);
    if (slot >= 0 && static_cast<size_t>(slot) < sockets_.size() && sockets_[slot].Get() == sock.Get()) {
        return;
    }
    sock->tx_poller_slot_.store(static_cast<int32_t>(sockets_.size()), std::memory_order_release);
    sockets_.push_back(sock);
    sLock.Unlock();
    /* If the socket already has work (a WR posted before registration, e.g.
     * a handshake-time send), put it into the active set now: a sweep that
     * ran in between dropped it as "not registered". */
    auto sockBase = RefDynamicCast<SocketBase>(sock);
    if (SocketNeedsSweep(sock, sockBase.Get())) {
        MarkActive(sock);
    }
}

void TxCqePoller::DelSocket(const SocketPtr &sock)
{
    if (sock == nullptr) {
        return;
    }

    Locker sLock(mutex_);
    /* O(1) swap-remove via the slot; the moved-in socket gets the vacated
     * slot. Deregistration is what makes a later sweep drop this socket
     * from the active set (see RetainOrDrop). */
    const int32_t slot = sock->tx_poller_slot_.load(std::memory_order_relaxed);
    if (slot >= 0 && static_cast<size_t>(slot) < sockets_.size() && sockets_[slot].Get() == sock.Get()) {
        const size_t last = sockets_.size() - 1;
        if (static_cast<size_t>(slot) != last) {
            sockets_[slot] = std::move(sockets_[last]);
            sockets_[slot]->tx_poller_slot_.store(slot, std::memory_order_release);
        }
        sockets_.pop_back();
    }
    sock->tx_poller_slot_.store(-1, std::memory_order_release);
    /* NOTE: no deferral here. EpollCtlDel (our caller) runs from brpc's
     * RemoveConsumer, which happens BEFORE brpc closes the fd — the socket
     * is still live in the ArraySet and brpc may still touch it. Retiring
     * at this point would race the reaper's umq_unbind against brpc's
     * final ubs_poll/close (observed as a client-side segfault). The safe
     * handoff is RetireSocket(), called from ubsocket close() with the ref
     * that OverrideItem hands back — by then brpc is done with the socket
     * and no new refs can be minted. */
}

bool TxCqePoller::RetireSocket(int fd, SocketPtr &&sock)
{
    if (sock == nullptr) {
        return false;
    }
    /* If the reaper is not running (poller stopped/never started), tell the
     * caller to close the fd and drop the ref itself → inline teardown as
     * before; nothing dangles. */
    if (!started_.load(std::memory_order_acquire) || stopped_.load(std::memory_order_acquire)) {
        return false;
    }
    /* A socket closed with in-flight TX WRs is the producer of orphan CQEs:
     * POOL mode destroys its borrowed jetty node without draining
     * (UmqSocket::RetireStep) and SINGLE mode can hit its drain deadline,
     * leaving residual CQEs in the shared pool for SweepOrphanPools to
     * reclaim. Arm the gate now as an early warning; the reaper's destroy
     * re-arms it at the authoritative moment (see RetireSweep). */
    auto sockBase = RefDynamicCast<SocketBase>(sock);
    if (sockBase != nullptr) {
        DataTxOps *txOps = sockBase->GetTxOps();
        if (txOps != nullptr &&
            txOps->tx_queue_avail_num_.load(std::memory_order_acquire) != GlobalSetting::UBS_TX_DEPTH) {
            MarkOrphanPending();
        }
    }
    {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        retired_.push_back(
            RetiredSocket{std::move(sock), fd, SocketConnHelper::GetTimeMs() + UMQ_DESTROY_FLUSH_TIMEOUT_MS});
    }
    retire_cv_.notify_one();
    return true;
}

bool TxCqePoller::RetireSweep() noexcept
{
    /* Take the WHOLE list for this round. Every retired socket gets a drain
     * step each round — draining is a cheap, non-contending CQE poll, and it
     * is what returns the socket's borrowed jetty-pool node (POOL mode: the
     * node is released by the poll path once tx_outstanding hits 0). The
     * pool is small (default 800, field 100) and establishment borrows from
     * the same pool, so retired sockets must give their nodes back as fast
     * as the hardware flushes — pacing the DRAIN starves establishment
     * (EMLINK → wait queue → brpc timeout). Only the RELEASES (~UmqSocket →
     * umq_destroy, driver ioctls that serialize against create/bind) are
     * capped per round by kRetireBatch to interleave with establishment. */
    std::vector<RetiredSocket> batch;
    {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        if (retired_.empty()) {
            return false;
        }
        batch.swap(retired_);
    }
    const uint64_t now_ms = SocketConnHelper::GetTimeMs();
    /* 退出期（fork#28）：umq 的 poll 入口恒返回 0，drain 不可能推进——继续等
     * 只是把每条链的 deadline 全额烧完，StopReaper 的 join 因此卡住十几秒，
     * 而这个窗口里仍活着的 UbsEventDispatcher 正是三份 core 的现场。退出期
     * 直接视 drain 为已完成（对端要么已死要么将收到 RST，内核会回收一切），
     * 并撤掉每轮释放上限（kRetireBatch 是为了给建链让路——退出期没有建链）。 */
    const bool exiting = GlobalSetting::IsExiting();
    std::vector<RetiredSocket> keep;
    keep.reserve(batch.size());
    size_t released = 0;
    bool progress = false;
    for (auto &entry : batch) {
        auto *umqSock = dynamic_cast<umq::UmqSocket *>(entry.sock.Get());
        /* Pool-touch serialization vs TxSweepOnce (see tx_pool_touch_mutex_):
         * drain under a SMALL critical section. Release the lock before the
         * actual release (~UmqSocket -> umq_destroy) so DestroyLocalUmq's
         * per-destroy lock (always locks, with usleep outside the lock) cannot
         * deadlock on this non-recursive mutex nor block the single-threaded TX
         * poller for up to ~1.5s during teardown-storm retries. The sole-owner
         * invariant holds because both RetireStep and umq_destroy serialize with
         * the poller; only the release path runs lock-free. */
        bool done = true;
        {
            std::lock_guard<std::mutex> pool_lk(tx_pool_touch_mutex_);
            /* RetireStep 可能收割 CQE 并内联析构（FinalizeIo -> ~UmqSocket），
             * 此刻本线程已持池锁，需让销毁路径据此跳过再次加锁。 */
            const bool prev_pool_held = TxPoolLockHeldByThisThread();
            SetTxPoolLockHeldByThisThread(true);
            auto pool_held_guard = MakeScopeExit([this, prev_pool_held]() {
                SetTxPoolLockHeldByThisThread(prev_pool_held);
            });
            if (umqSock != nullptr) {
                done = exiting || umqSock->RetireStep() || now_ms >= entry.deadline_ms;
            }
        }
        /* fd 号与对象同生共死：外部（如 brpc 健康检查）仍持引用时，此处 close(fd)
         * 会让内核立即复用号码，而对象与其数据面槽位未亡——新 accept 在同一槽位上
         * 撞 stale owner 被连环拒绝（issue#32 fd 605/704 现场，同一 owner 钉死槽位
         * 13s+）。FIN 已在 wrapper close 的 shutdown() 发出，押后 close 无对端可见
         * 影响；socket 已从 ArraySet 摘除，引用只减不增，等到独占即可。deadline
         * 兜底：drained 后先空槽再关号（访问器 owner 判空安全），号码复用无害。 */
        bool close_safe = exiting || umqSock == nullptr || entry.sock->SoleRef();
        if (done && !close_safe && now_ms >= entry.deadline_ms && umqSock->RetireDrained()) {
            umqSock->ReleaseDataPlane();
            close_safe = true;
        }
        if (done && close_safe && (released < kRetireBatch || exiting)) {
            ++released;
            progress = true;
            const int fd = entry.fd;
            if (umqSock != nullptr) {
                /* Re-arm the gate at the authoritative moment: ~UmqSocket ->
                 * umq_destroy force-returns the borrowed jetty node; any residual
                 * CQEs are now in the shared pool and only SweepOrphanPools can
                 * reap them (the arm in RetireSocket was just an early warning).
                 * Done under the pool-touch lock so the TX poller cannot reclaim
                 * this socket's CQEs concurrently with the drain above. */
                std::lock_guard<std::mutex> pool_lk(tx_pool_touch_mutex_);
                MarkOrphanPending();
            }
            entry.sock = nullptr; /* release: ~UmqSocket (umq_destroy) runs on this (reaper) thread, OUTSIDE tx_pool_touch_mutex_ */
            /* Only now may the kernel recycle the fd number: the UMQ whose
             * umq_ctx was this fd is gone, so no completion can be misrouted
             * to a new link that inherits the number. */
            if (fd >= 0) {
                LibcApi::close(fd);
            }
        } else {
            /* not drained yet, drained but ref-pinned (close deferred), or over cap */
            keep.push_back(std::move(entry));
        }
    }
    if (!keep.empty()) {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        retired_.insert(retired_.begin(), std::make_move_iterator(keep.begin()), std::make_move_iterator(keep.end()));
    }
    /* Like entry.sock above, deferred references must be released outside
     * tx_pool_touch_mutex_. Socket teardown serializes the actual UMQ
     * drain/destroy internally; an outer lock would deadlock on re-entry. */
    DrainDeferred();
    return progress;
}

size_t TxCqePoller::RetiredCount() const noexcept
{
    std::lock_guard<std::mutex> lk(retire_mutex_);
    return retired_.size();
}

void TxCqePoller::ReaperLoop() noexcept
{
    pthread_setname_np(pthread_self(), "ubs_reaper");
    while (true) {
        bool run_sweep = false;
        {
            std::unique_lock<std::mutex> lk(retire_mutex_);
            /* Wake on: stop, a retired socket, or a parked deferred release. Before
             * issue #49 the wait had no deferred term: in a process where every
             * handshake failed (each failure removes its own socket from the table,
             * so brpc's close never retires anything) the reaper slept forever and
             * no failed socket — nor the umq/id it had already created — was ever
             * released. Explicit wake-ups only: see kDeferredDrainReportThreshold's
             * neighbour in the header for why there is no periodic tick. */
            retire_cv_.wait(lk, [this] {
                return reaper_stop_.load(std::memory_order_acquire) || !retired_.empty() || deferred_signal_;
            });
            if (reaper_stop_.load(std::memory_order_acquire) && retired_.empty()) {
                return;
            }
            deferred_signal_ = false;
            run_sweep = !retired_.empty();
        }
        if (run_sweep) {
            (void)RetireSweep(); /* drains the deferred queue at its end */
        } else {
            DrainDeferred();
        }
        /* Pace: give the per-device verbs path (and everything else) room
         * between rounds while work remains. */
        if (RetiredCount() > 0) {
            usleep(kRetireRoundIntervalUs);
        }
    }
}

void TxCqePoller::StartReaper()
{
    /* Belt and braces: with Start/Stop serialized by lifecycle_mutex_ an old
     * thread here can only be one that already returned; reap it before the
     * assignment so the move-assign never sees a joinable target. */
    if (reaper_thread_.joinable()) {
        reaper_thread_.join();
    }
    reaper_stop_.store(false, std::memory_order_release);
    reaper_thread_ = std::thread([this]() { ReaperLoop(); });
}

void TxCqePoller::StopReaper()
{
    /* Set the flag UNDER retire_mutex_: ReaperLoop reads it inside its wait
     * predicate with the mutex held, so a store made outside the mutex could
     * land between that check and the atomic release-and-block — the notify
     * then finds no waiter and the join below never returns (the lost wake-up
     * behind the reaper UTs deleted in cb5cef8d). RetireSocket and
     * NotifyDeferred already publish under the same mutex. */
    {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        reaper_stop_.store(true, std::memory_order_release);
    }
    retire_cv_.notify_all();
    if (reaper_thread_.joinable()) {
        reaper_thread_.join(); /* ReaperLoop drains retired_ before returning */
    }
    /* Belt and braces: anything still parked (reaper never started) is
     * released here on the caller's thread — the pre-existing inline path. */
    std::vector<RetiredSocket> leftovers;
    {
        std::lock_guard<std::mutex> lk(retire_mutex_);
        leftovers.swap(retired_);
    }
    for (auto &entry : leftovers) {
        const int fd = entry.fd;
        /* Teardown takes the pool-touch lock internally, just as in RetireSweep.
         * Keep final reference release outside it, including this fallback. */
        entry.sock = nullptr;
        if (fd >= 0) {
            LibcApi::close(fd);
        }
    }
    leftovers.clear();
    /* 停机兜底：排空内联析构失败而暂存的 umq handle（锁外按原重试策略销毁，
     * 避免随进程退出永久泄漏）。Stop() 先于 UmqBackend::UnInit()，此处 umq
     * API 仍有效。 */
    DrainDeferredUmqDestroy();
}

void TxCqePoller::DrainTimerFd() noexcept
{
    /* Drain the timer fd so the runner does not re-fire immediately. */
    if (timer_fd_ >= 0) {
        uint64_t expirations = 0;
        ssize_t s = LibcApi::read(timer_fd_, &expirations, sizeof(expirations));
        (void)s;
    }
}

void TxCqePoller::PollAllSockets() noexcept
{
    DrainTimerFd();

    if (stopped_.load(std::memory_order_relaxed)) {
        return;
    }

    /* Pool-touch serialization vs the reaper (issue #41 review): this legacy
     * 1ms-tick path (unified poll OFF — the default) drains TX and touches
     * bigdata state exactly like TxSweepOnce, so it must take the same
     * try-lock. Contention means the reaper is running umq_destroy on the
     * shared pool; skip this tick — the 1ms timer retries. DrainTimerFd()
     * already ran above, so the skipped tick does not leave the timerfd
     * level-set and re-firing in a hot loop. */
    std::unique_lock<std::mutex> pool_lk(tx_pool_touch_mutex_, std::try_to_lock);
    if (!pool_lk.owns_lock()) {
        return;
    }
    const bool prev_pool_held = TxPoolLockHeldByThisThread();
    SetTxPoolLockHeldByThisThread(true);
    auto pool_held_guard = MakeScopeExit([this, prev_pool_held]() { SetTxPoolLockHeldByThisThread(prev_pool_held); });

    /* Legacy 1ms tick: always drain to empty (quick_poll=false). The
     * returned progress only feeds the unified active loop's backoff,
     * which this path does not use. */
    (void)SweepActiveSet(false);
    MaybeSwitchToSlow();
}

bool TxCqePoller::SweepActiveSet(bool quick_poll) noexcept
{
    /* Only the ACTIVE set is visited (see MarkActive): sockets with in-flight
     * TX WRs or bigdata work. Idle links — the vast majority at scale — are
     * not touched at all, so a round costs O(active), not O(all sockets).
     * The set lives in active_local_ (private to this runner thread — no
     * lock, no snapshot copy): newly marked sockets are drained from the
     * MPSC pending stack, then the vector is compacted in place as sockets
     * are dropped. */
    DrainPending();
    bool anyProgress = false;
    size_t w = 0;     /* compaction write cursor (survivor count) */
    size_t dropped = 0;
    size_t r = 0;
    const size_t n = active_local_.size();
    for (; r < n; ++r) {
        SocketPtr &sock = active_local_[r];
        if (stopped_.load(std::memory_order_relaxed)) {
            break;
        }
        if (sock == nullptr) {
            continue; /* defensive (never happens via MarkActive): not a counted member */
        }
        bool retain = false;
        if (sock->tx_poller_slot_.load(std::memory_order_acquire) < 0) {
            /* Not registered: DelSocket ran (brpc RemoveConsumer; the reaper may
             * already be tearing the UMQ down), or AddSocket has not run yet or
             * is running right now. DropUnregistered forgets it without touching
             * its ops unless the re-check finds it registered with work pending. */
            SocketBase *sockBase = sock->Type() == SocketType::SOCK_TYPE_UMQ
                                       ? static_cast<SocketBase *>(sock.Get())
                                       : nullptr;
            retain = DropUnregistered(sock, sockBase);
        } else {
            /* OP1: type-gated downcast instead of RefDynamicCast. The active
             * set only ever receives UmqSocket entries (all MarkActive call
             * sites are umq/bigdata paths), and a wrong type falls into the
             * same sockBase == nullptr branch a failed dynamic_cast would —
             * behavior identical, RTTI walk + temp-Ref refcount RMW pair
             * gone. Borrowed raw pointer: active_local_[r] holds the strong
             * reference for the whole round. */
            SocketBase *sockBase = sock->Type() == SocketType::SOCK_TYPE_UMQ
                                       ? static_cast<SocketBase *>(sock.Get())
                                       : nullptr;
            if (sockBase != nullptr) {
                DataTxOps *txOps = sockBase->GetTxOps();
                if (txOps != nullptr &&
                    txOps->tx_queue_avail_num_.load(std::memory_order_relaxed) != GlobalSetting::UBS_TX_DEPTH) {
                    /* quick_poll=true (RX active loop): QuickPollTx — single-shot
                     * CQE reclaim to bound per-socket TX poll latency so RX polling
                     * is not blocked by large CQE batches. Remaining CQEs are
                     * reclaimed by the TX-only active loop (TX_CQE_TIMER / TX_WAKE)
                     * which passes quick_poll=false → ForceDrainTx.
                     * quick_poll=false (TX-only active loop and the legacy 1ms
                     * tick): ForceDrainTx — drain ALL pending CQEs to completion,
                     * preventing SQ-full (status:12).
                     * Infer progress from tx_queue_avail_num_ delta. */
                    uint32_t availBefore = txOps->tx_queue_avail_num_.load(std::memory_order_relaxed);
                    if (quick_poll) {
                        txOps->QuickPollTx(sock.Get());
                    } else {
                        txOps->ForceDrainTx(sock.Get());
                    }
                    uint32_t availAfter = txOps->tx_queue_avail_num_.load(std::memory_order_relaxed);
                    if (availAfter > availBefore) {
                        anyProgress = true;
                    }
                }
                UbsBigdata::RetryPendingReadsForSocket(sock);
                UbsBigdata::SweepExpiredForSocket(sock);
            }
            retain = RetainOrDrop(sock, sockBase);
        }
        if (retain) {
            if (w != r) {
                active_local_[w] = std::move(sock);
            }
            ++w;
        } else {
            ++dropped;
        }
    }
    /* stopped_ mid-round: keep the unprocessed tail (their flags are still
     * set) so a later round continues where this one left off. */
    for (; r < n; ++r) {
        if (w != r) {
            active_local_[w] = std::move(active_local_[r]);
        }
        ++w;
    }
    active_local_.resize(w);
    if (dropped != 0) {
        active_count_.fetch_sub(dropped, std::memory_order_relaxed);
    }
    return anyProgress;
}

bool TxCqePoller::TxSweepOnce(bool sweep_orphan, bool quick_poll) noexcept
{
    if (stopped_.load(std::memory_order_acquire)) {
        return false;
    }
    /* 纯诊断：这里只多一次时钟比较；真正采样每秒最多一次，由抢到 CAS 的
     * 线程执行。放在 try_lock 之前，这样即使池锁被别的线程抢走，计数异常
     * 也不会被漏掉。 */
    MaybeSampleInflightCounters();
    std::unique_lock<std::mutex> pool_lk(tx_pool_touch_mutex_, std::try_to_lock);
    if (!pool_lk.owns_lock()) {
        return false;
    }
    const bool prev_pool_held = TxPoolLockHeldByThisThread();
    SetTxPoolLockHeldByThisThread(true);
    auto pool_held_guard = MakeScopeExit([this, prev_pool_held]() { SetTxPoolLockHeldByThisThread(prev_pool_held); });

    /* The shared sweep skeleton (drain -> sweep -> compact in place) lives
     * in SweepActiveSet; quick_poll selects QuickPollTx vs ForceDrainTx. */
    bool anyProgress = SweepActiveSet(quick_poll);

    /* POOL mode (flag=ON): sweep registered main umqs for orphan CQEs and
     * to free jetty nodes via UmqTpWaitQueue::WakeUp. This replaces the
     * 1ms TP_TX_TIMER round-robin poll, raising the jetty-release cadence
     * from 1ms to us-level (driven by the ACTIVE loop). Empty registry
     * (SINGLE mode or flag=OFF) is a zero-cost branch.
     * Only called when sweep_orphan=true (from RunUnifiedActiveLoop(main_umq)
     * which also polls RX). The TX-only RunUnifiedActiveLoop() passes
     * sweep_orphan=false to avoid starving RX with orphan polling. */
    if (sweep_orphan && !orphan_main_umqs_.empty()) {
        if (SweepOrphanPools()) {
            anyProgress = true;
        }
    }

    MaybeSwitchToSlow();
    return anyProgress;
}

void TxCqePoller::RegisterOrphanSweep(uint64_t main_umqh)
{
    if (main_umqh == UMQ_INVALID_HANDLE) {
        return;
    }
    Locker sLock(mutex_);
    for (const auto &h : orphan_main_umqs_) {
        if (h == main_umqh) {
            return;
        }
    }
    orphan_main_umqs_.push_back(main_umqh);
}

void TxCqePoller::MarkOrphanPending() noexcept
{
    /* Pure arm: the caller has just retired a socket with in-flight WRs (or
     * destroyed one whose residual CQEs entered the shared pool). GetTimeMs
     * is monotonic, so any later event overwrites with a newer value — which
     * is also what makes the sweep's CAS clear below safe: the clear can only
     * succeed when no event raced the pass. No locks taken. */
    orphan_event_ms_.store(SocketConnHelper::GetTimeMs(), std::memory_order_release);
}

bool TxCqePoller::SweepOrphanPools() noexcept
{
    if (stopped_.load(std::memory_order_acquire)) {
        return false;
    }
    /* Gate: with no orphan-producing event since the last reaped pass, the
     * shared pools hold no residual CQEs — skip the whole round-robin poll
     * (normal-load idle path; this loop was the top TX-sweep hot spot,
     * ~45.9% of the runner thread). ev0 also anchors the clear below: any
     * event during our pass moves orphan_event_ms_, failing the CAS so we
     * never erase an arm a concurrent close just wrote. */
    uint64_t ev0 = orphan_event_ms_.load(std::memory_order_acquire);
    if (ev0 == 0) {
        return false;
    }

    std::vector<uint64_t> mainUmqs;
    {
        Locker sLock(mutex_);
        mainUmqs = orphan_main_umqs_;
    }

    bool anyProgress = false;
    for (const auto &main_umqh : mainUmqs) {
        if (stopped_.load(std::memory_order_relaxed)) {
            break;
        }
        /* Round-robin poll of all jetty nodes via tp_idx=0 (umq dispatches
         * to all nodes when FLAG_TP_HANDLE_IDX is set with tp_idx=0).
         * Mirrors the TP_TX_TIMER branch (umq_tp_tx_epoll_runner_ops.cpp:65-114).
         * PollUmqTxInternal produces freed_jettys -> UmqTpWaitQueue::WakeUp,
         * releasing EMLINK-blocked sockets at us-level cadence. */
        umq_io_option_t poll_option = {
            UMQ_IO_OPTION_FLAG_DIRECTION | UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX,
            0, /* tp_idx=0: round-robin all nodes */
        };
        ops_error_code err = ops_error_code::OK;
        umq::UmqTxHelper::PollArgs args(main_umqh, poll_option, err, nullptr);

        int poll_cnt = 0;
        do {
            poll_cnt = umq::UmqTxHelper::PollUmqTx(args, [main_umqh](umq_buf_t *qbuf) {
                /* Error CQE callback: resolve socket via buf_pro->umq_ctx.
                 * Orphan CQEs (socket already destroyed) -> GetItem returns
                 * null -> skip. This is the scavenger path for sockets that
                 * closed with in-flight WRs (FlushTx timeout). */
                auto buf_pro = reinterpret_cast<umq_buf_pro_t *>(qbuf->qbuf_ext);
                if (buf_pro == nullptr) {
                    return;
                }
                auto socket_fd = static_cast<int>(buf_pro->umq_ctx);
                auto sock_ref = ArraySet<Socket>::GetInstance().GetItem(socket_fd);
                auto *socket_ptr = sock_ref.Get();
                if (socket_ptr == nullptr) {
                    UBS_VLOG_DEBUG("orphan sweep: socket %d already gone (umq %llu)\n", socket_fd,
                                   static_cast<unsigned long long>(main_umqh));
                    return;
                }
                /* Live socket hit an error CQE: async-close via shutdown(SHUT_RD)
                 * so brpc picks up EOF on the next EPOLLIN. Mirrors TP_TX_TIMER
                 * and TP_TX branches. */
                LibcApi::shutdown(socket_fd, SHUT_RD);
                UBS_VLOG_DEBUG("orphan sweep: closing socket fd=%d in TX CQE error (umq %llu)\n", socket_fd,
                               static_cast<unsigned long long>(main_umqh));
                socket_ptr->State(SOCK_STAT_CLOSE);

                /* CLOS topology: mark all used ports in cooldown on fatal CQE. */
                auto *umq_sock = static_cast<umq::UmqSocket *>(socket_ptr);
                if (umq_sock->GetTopoType() == UMQ_TOPO_TYPE_CLOS) {
                    if (qbuf->status == UMQ_BUF_LOC_LEN_ERR || qbuf->status == UMQ_BUF_LOC_ACCESS_ERR ||
                        qbuf->status == UMQ_BUF_ACK_TIMEOUT_ERR || qbuf->status == UMQ_FAKE_BUF_FC_ERR ||
                        qbuf->status == UMQ_FAKE_BUF_FC_ERR_FATAL || qbuf->status == UMQ_BUF_RNR_RETRY_CNT_EXC_ERR) {
                        auto [ports, ports_num] = umq_sock->GetUsedPorts();
                        for (std::size_t i = 0; i < ports_num; ++i) {
                            UBS_VLOG_DEBUG("orphan sweep: port down (chip=%u,die=%u,port=%u)\n", ports[i].bs.chip_id,
                                          ports[i].bs.die_id, ports[i].bs.port_idx);
                            PortCooldownManager::MarkPortInCooldown(ports[i]);
                        }
                    }
                }
            });
            if (poll_cnt > 0) {
                anyProgress = true;
            }
        } while (poll_cnt > 0 && err == ops_error_code::OK);
    }
    /* Clear the gate only when this pass reaped nothing, no new event raced
     * the pass (CAS on the entry-captured ev0), AND the settle window since
     * the last event has elapsed — bounding the driver's CQE-visibility tail
     * so an empty pass is now conclusive. A failed CAS (newer event) leaves
     * the gate armed for the next round. */
    if (!anyProgress) {
        const uint64_t now_ms = SocketConnHelper::GetTimeMs();
        if (now_ms >= ev0 + kOrphanSettleMs) {
            orphan_event_ms_.compare_exchange_strong(ev0, 0, std::memory_order_acq_rel, std::memory_order_relaxed);
        }
    }
    return anyProgress;
}

void TxCqePoller::MaybeSwitchToSlow() noexcept
{
    if (!GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED) {
        return;
    }
    if (timer_fd_ < 0) {
        return;
    }
    auto curState = timer_state_.load(std::memory_order_acquire);
    if (curState == TimerState::TIMER_SLOW) {
        return;
    }
    const bool activeEmpty =
        active_local_.empty() && pending_head_.load(std::memory_order_acquire) == nullptr;

    if (activeEmpty) {
        const uint32_t fallbackMs = GlobalSetting::UBS_TX_POLLER_FALLBACK_MS;
        if (fallbackMs == 0 || ActiveCount() != 0) {
            return;
        }
        struct itimerspec slow{};
        slow.it_value.tv_sec = static_cast<long>(fallbackMs / 1000);
        slow.it_value.tv_nsec = static_cast<long>(fallbackMs % 1000) * 1000L * 1000L;
        slow.it_interval = slow.it_value;
        if (timerfd_settime(timer_fd_, 0, &slow, nullptr) != 0) {
            return;
        }
        timer_state_.store(TimerState::TIMER_SLOW, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (ActiveCount() != 0) {
            MaybeSwitchToFast();
        }
        return;
    }

    /* 分线程模式的定时器三档：inflight_wr_count_ <= 0 表示提交出去的 WR 都收完
     * 了，没有待收的 CQE，降到 MEDIUM 让 TX poller 线程把 CPU 让出来；下次有
     * 提交时 NotifyInflight 会加计数并把定时器重新升到 FAST。
     * 判据用 <= 0 而不是 == 0：计数是有符号的，CQE 抢在登记之前被回收时会
     * 短暂为负。 */
    if (GlobalSetting::UBS_TX_RX_SEPARATED && inflight_wr_count_.load(std::memory_order_acquire) <= 0 &&
        curState == TimerState::TIMER_FAST) {
        const uint32_t mediumMs = GlobalSetting::UBS_TX_POLLER_MEDIUM_MS;
        if (mediumMs == 0) {
            return;
        }
        struct itimerspec medium{};
        medium.it_value.tv_sec = static_cast<long>(mediumMs / 1000);
        medium.it_value.tv_nsec = static_cast<long>(mediumMs % 1000) * 1000L * 1000L;
        medium.it_interval = medium.it_value;
        if (timerfd_settime(timer_fd_, 0, &medium, nullptr) != 0) {
            return;
        }
        timer_state_.store(TimerState::TIMER_MEDIUM, std::memory_order_release);
    }
}

void TxCqePoller::MaybeSwitchToFast() noexcept
{
    if (timer_fd_ < 0) {
        return;
    }
    if (timer_state_.load(std::memory_order_acquire) == TimerState::TIMER_FAST) {
        return;
    }
    const uint32_t fastUs = GlobalSetting::UBS_TX_RX_SEPARATED
                                ? GlobalSetting::UBS_TX_TIMER_INTERVAL_US
                                : GlobalSetting::UBS_TX_POLLER_FAST_PERIOD_US;
    struct itimerspec fast{};
    fast.it_value.tv_nsec = static_cast<long>(fastUs) * 1000L;
    fast.it_interval.tv_nsec = static_cast<long>(fastUs) * 1000L;
    if (timerfd_settime(timer_fd_, 0, &fast, nullptr) != 0) {
        return;
    }
    timer_state_.store(TimerState::TIMER_FAST, std::memory_order_release);
}

} // namespace ubs
} // namespace ock

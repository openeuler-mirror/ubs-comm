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

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "ubsocket_event_epoll.h"
#include "ubsocket_global_setting.h"
#include "ubsocket_lock.h"
#include "ubsocket_scope_exit.h"
#include "ubsocket_set.h"
#include "ubsocket_tx_cqe_poller.h"
#include "umq_socket.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;
using namespace ock::ubs::umq;

class TxRxSeparationPollerTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_MONITOR_ENABLE = false;
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        GlobalSetting::UBS_TX_RX_SEPARATED = true;
        GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED = false;
        GlobalSetting::UBS_TX_POLLER_FAST_PERIOD_US = 100;

        // Reset LeakySingleton state (shared across all test files)
        auto &poller = TxCqePoller::Instance();
        poller.started_.store(false, std::memory_order_release);
        poller.shutdown_.store(false, std::memory_order_release);
        poller.stopped_.store(false, std::memory_order_relaxed);
        if (poller.mutex_ == nullptr) {
            poller.mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
        }
        // LibcApi function pointers must be set — Start/Stop uses close,
        // ProcessOneEvent stub handlers use read for eventfd/timerfd clear
        LibcApi::close_ptr = ::close;
        LibcApi::read_ptr = ::read;
        // Clear active set state
        if (!poller.active_local_.empty()) {
            poller.active_count_.fetch_sub(poller.active_local_.size(),
                                           std::memory_order_relaxed);
            poller.active_local_.clear();
        }
        poller.pending_head_.store(nullptr, std::memory_order_relaxed);
    }

    void TearDown() override
    {
        auto &poller = TxCqePoller::Instance();
        if (poller.started_.load(std::memory_order_acquire)) {
            poller.Stop();
        }
        // Reset for next test
        poller.shutdown_.store(false, std::memory_order_relaxed);
        poller.started_.store(false, std::memory_order_relaxed);
        if (poller.mutex_ != nullptr) {
            LockRegistry::LOCK_OPS.destroy(poller.mutex_);
            poller.mutex_ = nullptr;
        }
        poller.stopped_.store(true, std::memory_order_relaxed);
        LibcApi::close_ptr = nullptr;
        LibcApi::read_ptr = nullptr;

        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        GlobalSetting::UBS_TX_RX_SEPARATED = true;
        errno = 0;
    }
};

// ==================== Start/Stop lifecycle ====================

TEST_F(TxRxSeparationPollerTest, StartAndStop_Succeeds)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);
    poller.Stop();
    SUCCEED();
}

TEST_F(TxRxSeparationPollerTest, StartSeparated_IdempotentSecondCallReturnsZero)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);
    EXPECT_EQ(poller.Start(), 0);
    poller.Stop();
}

TEST_F(TxRxSeparationPollerTest, Stop_CleansUpFds)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);
    poller.Stop();
    EXPECT_EQ(poller.own_epoll_fd_, -1);
    EXPECT_EQ(poller.stop_fd_, -1);
    EXPECT_EQ(poller.rx_safe_timer_fd_, -1);
    EXPECT_EQ(poller.timer_fd_, -1);
    EXPECT_EQ(poller.timer_ev_, nullptr);
    EXPECT_EQ(poller.stop_ev_, nullptr);
}

// ==================== Timer adaptation ====================

TEST_F(TxRxSeparationPollerTest, SetTimerPeriod_ChangesTimerInterval)
{
    auto &poller = TxCqePoller::Instance();
    /* Disable adaptive switching: the background RunInThread sees an empty
     * active set right after Start() and would downgrade the interval to
     * UBS_TX_POLLER_FALLBACK_MS before we read it back. */
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = false;
    ASSERT_EQ(poller.Start(), 0);
    poller.SetTimerPeriod(1);
    struct itimerspec curr;
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec, 1'000'000LL);
    poller.SetTimerPeriod(100);
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec, 100'000'000LL);
    poller.Stop();
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = true;
}

TEST_F(TxRxSeparationPollerTest, ActiveSetEmpty_NoActiveSockets_ReturnsTrue)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);
    EXPECT_TRUE(poller.ActiveSetEmpty());
    poller.Stop();
}

// ==================== Timer adaptation in RunInThread ====================

TEST_F(TxRxSeparationPollerTest, TimerStartsAtFastPeriod_NoAdaptation)
{
    auto &poller = TxCqePoller::Instance();
    /* Disable adaptive switching so background RunInThread doesn't downgrade
     * the timer to SLOW before we read it. */
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = false;
    ASSERT_EQ(poller.Start(), 0);

    struct itimerspec curr;
    // Separated mode: TX timer starts at UBS_TX_TIMER_INTERVAL_US (default 20us)
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec,
              static_cast<long>(GlobalSetting::UBS_TX_TIMER_INTERVAL_US) * 1000LL);

    poller.active_count_.fetch_add(1, std::memory_order_relaxed);
    usleep(10'000);
    timerfd_gettime(poller.timer_fd_, &curr);
    EXPECT_EQ(curr.it_interval.tv_nsec,
              static_cast<long>(GlobalSetting::UBS_TX_TIMER_INTERVAL_US) * 1000LL); // unchanged

    poller.active_count_.fetch_sub(1, std::memory_order_relaxed);
    poller.Stop();
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = true;
}

// ==================== removed_tx_events_ batch-free (H3) ====================

TEST_F(TxRxSeparationPollerTest, RemovedTxEvents_ClearedAfterTimerFire)
{
    auto &poller = TxCqePoller::Instance();
    /* Disable adaptive switching so timer stays at FAST and fires quickly. */
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = false;
    ASSERT_EQ(poller.Start(), 0);

    // Manually add a fake TxEpollEvent to removed_tx_events_
    auto *fake_ev = new umq::UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_INVALID, 0, 0, -1};
    poller.removed_tx_events_.push_back(fake_ev);
    EXPECT_EQ(poller.removed_tx_events_.size(), 1u);

    // Wait for timer to fire (100us) → RunInThread batch-frees removed_tx_events_
    usleep(10'000);

    // After timer fire, removed_tx_events_ should be cleared
    EXPECT_EQ(poller.removed_tx_events_.size(), 0u);

    poller.Stop();
    GlobalSetting::UBS_TX_POLLER_SLOW_SWITCH_ENABLED = true;
}

static int g_eventfd_call_count = 0;
static int g_saved_stop_fd = -1;

static int MockEventfdFailOnSecond(unsigned int initval, int flags)
{
    g_eventfd_call_count++;
    if (g_eventfd_call_count == 1) {
        // First call: stop_fd_ — succeed with a real eventfd via syscall
        // (bypass mock interception by using syscall directly)
        g_saved_stop_fd = static_cast<int>(::syscall(SYS_eventfd2, initval, flags));
        return g_saved_stop_fd;
    }
    // Second call: wake_fd_ — fail
    errno = EMFILE;
    return -1;
}

TEST_F(TxRxSeparationPollerTest, StartSeparated_EventfdFailure_ReturnsError)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(false, std::memory_order_release);
    g_eventfd_call_count = 0;
    g_saved_stop_fd = -1;

    MOCKER_CPP(::eventfd).expects(exactly(2)).will(invoke(&MockEventfdFailOnSecond));

    int ret = poller.Start();
    EXPECT_EQ(ret, -1);
    EXPECT_FALSE(poller.started_.load(std::memory_order_acquire));

    // Verify scope-exit destroyers cleaned up event objects (P2 fix)
    EXPECT_EQ(poller.timer_ev_, nullptr);
    EXPECT_EQ(poller.stop_ev_, nullptr);

    // Cleanup
    if (g_saved_stop_fd >= 0) {
        ::close(g_saved_stop_fd);
        g_saved_stop_fd = -1;
    }
    poller.shutdown_.store(false, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);
    poller.own_epoll_fd_ = -1;
    poller.timer_fd_ = -1;
    poller.stop_fd_ = -1;
    poller.timer_ev_ = nullptr;
    poller.stop_ev_ = nullptr;

    GlobalMockObject::verify();
}

// ==================== TX interrupt fd registration ====================

TEST_F(TxRxSeparationPollerTest, RegisterTxInterruptFd_AddsToTxInterruptFds)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);

    // Create a real eventfd to use as a fake interrupt fd
    int fake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(fake_fd, 0);

    auto *tx_ev = new umq::UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_TP_TX, 100, 0, -1};
    struct epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = reinterpret_cast<uintptr_t>(tx_ev);

    EXPECT_EQ(poller.RegisterTxInterruptFd(fake_fd, ev, tx_ev, 100, 0), UBS_OK);
    EXPECT_TRUE(poller.IsTxInterruptFdRegistered(fake_fd));
    EXPECT_EQ(poller.tx_interrupt_fds_.size(), 1u);

    // Unregister
    poller.UnregisterTxInterruptFd(fake_fd);
    EXPECT_FALSE(poller.IsTxInterruptFdRegistered(fake_fd));

    // Wait for RunInThread to batch-free the removed event
    usleep(150'000);
    EXPECT_EQ(poller.removed_tx_events_.size(), 0u);

    ::close(fake_fd);
    poller.Stop();
}

TEST_F(TxRxSeparationPollerTest, UnregisterTxInterrupts_PerUmqPrecise)
{
    auto &poller = TxCqePoller::Instance();
    ASSERT_EQ(poller.Start(), 0);

    // Register two fds with different umq handles
    int fd1 = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int fd2 = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(fd1, 0);
    ASSERT_GE(fd2, 0);

    auto *ev1 = new umq::UmqTpTxEpollRunnerOps::TxEpollEvent{RUNNER_EVENT_TYPE_TP_TX, 100, 0, -1};
    auto *ev2 = new umq::UmqTpTxEpollRunnerOps::TxEpollEvent{RUNNER_EVENT_TYPE_TP_TX, 200, 0, -1};
    struct epoll_event e1{}, e2{};
    e1.events = EPOLLIN | EPOLLET;
    e1.data.u64 = reinterpret_cast<uintptr_t>(ev1);
    e2.events = EPOLLIN | EPOLLET;
    e2.data.u64 = reinterpret_cast<uintptr_t>(ev2);

    EXPECT_EQ(poller.RegisterTxInterruptFd(fd1, e1, ev1, 100, 0), UBS_OK);
    EXPECT_EQ(poller.RegisterTxInterruptFd(fd2, e2, ev2, 200, 0), UBS_OK);

    // Unregister only umq=100
    poller.UnregisterTxInterrupts(100);
    EXPECT_FALSE(poller.IsTxInterruptFdRegistered(fd1));
    EXPECT_TRUE(poller.IsTxInterruptFdRegistered(fd2)); // umq=200 unaffected

    // Cleanup
    poller.UnregisterTxInterrupts(200);
    usleep(150'000); // batch-free
    ::close(fd1);
    ::close(fd2);
    poller.Stop();
}

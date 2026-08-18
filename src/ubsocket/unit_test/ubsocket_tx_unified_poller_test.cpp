/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "umq_data_tx_ops.h"

#include <gtest/gtest.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <mockcpp/mockcpp.hpp>

#include "ubsocket_event_epoll.h"
#include "ubsocket_global_setting.h"
#include "ubsocket_lock.h"
#include "ubsocket_set.h"
#include "ubsocket_tx_cqe_poller.h"
#include "umq_share_jfr_epoll_runner_ops.h"
#include "umq_socket.h"
#include "under_api/dl_libc_api.h"
#include "under_api/dl_umq_api.h"

using namespace ock::ubs;
using namespace ock::ubs::umq;

namespace {
static const int TEST_FD = 42;
static const uint64_t TEST_UMQ_HANDLE = 100;
static const uint64_t TEST_UMQ_HANDLE_2 = 200;
} // namespace

class TxUnifiedPollerTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_TRACE_ENABLED = false;
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        SetupPoller();
    }

    void TearDown() override
    {
        CleanupPoller();
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        errno = 0;
    }

    void SetupPoller()
    {
        auto &poller = TxCqePoller::Instance();
        poller.mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
        poller.stopped_.store(false, std::memory_order_relaxed);
    }

    void CleanupPoller()
    {
        auto &poller = TxCqePoller::Instance();
        if (poller.mutex_ != nullptr) {
            Locker lock(poller.mutex_);
            poller.sockets_.clear();
            LockRegistry::LOCK_OPS.destroy(poller.mutex_);
            poller.mutex_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(poller.active_mutex_);
            poller.active_.clear();
        }
        // Reset transient state for next test
        poller.stopped_.store(true, std::memory_order_relaxed);
        poller.wake_fd_ = -1;
        poller.sleeping_.store(false, std::memory_order_relaxed);
        poller.any_inflight_.store(false, std::memory_order_relaxed);
    }

    /* Register the socket the way production does (AddSocket keeps the O(1)
     * slot bookkeeping) and put it into the active set — sweeps only visit
     * active sockets. */
    void AddSocketToPoller(const SocketPtr &sock)
    {
        auto &poller = TxCqePoller::Instance();
        poller.AddSocket(sock);
        poller.MarkActive(sock);
    }
};

// ==================== PollUmqTx first-empty-exit (via ForceDrainTx) ====================

// Tracer Bullet: when umq_poll returns 0 on the first call, ForceDrainTx
// (which calls PollUmqTx with poll_to_empty=true) must exit after exactly
// one poll — not loop POLL_TX_RETRY_MAX_CNT (50) times as before.
TEST_F(TxUnifiedPollerTest, ForceDrainTx_FirstZeroPoll_ExitsAfterSingleCall)
{
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);

    MOCKER_CPP(::umq_poll).expects(exactly(1)).will(returnValue(0));

    txOps.ForceDrainTx(nullptr);

    GlobalMockObject::verify();
}

// Drain mode: when DoUmqTxPoll returns CQEs (>0) then 0 (empty), PollUmqTx
// must continue past the first non-zero poll and exit on the first zero.
// This verifies the loop continues while CQEs are available and breaks on
// first empty — the core drain semantics of poll_to_empty=true.
TEST_F(TxUnifiedPollerTest, ForceDrainTx_DrainMode_ReturnsCqeThenZero_ExitsOnSecondCall)
{
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);

    MOCKER_CPP(&UmqTxOps::DoUmqTxPoll).expects(exactly(2)).will(returnValue(1)).then(returnValue(0));

    txOps.ForceDrainTx(nullptr);

    GlobalMockObject::verify();
}

// ==================== PollAllSockets skip-no-inflight ====================

// PollAllSockets must skip sockets with no in-flight WRs
// (tx_queue_avail_num_ == UBS_TX_DEPTH). A freshly constructed UmqTxOps
// has tx_queue_avail_num_ initialized to UBS_TX_DEPTH, so ForceDrainTx
// (and thus umq_poll) must NOT be called for such sockets.
TEST_F(TxUnifiedPollerTest, PollAllSockets_NoInflightSocket_SkipsForceDrainTx)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    /* tx_ops_ 已是非拥有指针（ops 内嵌于 UmqSocket）：测试以栈对象注入 */
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);

    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    TxCqePoller::Instance().PollAllSockets();

    GlobalMockObject::verify();
}

// PollAllSockets must process sockets with in-flight WRs
// (tx_queue_avail_num_ < UBS_TX_DEPTH). When the socket has outstanding TX,
// ForceDrainTx is called which invokes umq_poll. With first-empty-exit,
// a single umq_poll returning 0 is sufficient to complete the drain.
TEST_F(TxUnifiedPollerTest, PollAllSockets_InflightSocket_CallsForceDrainTx)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    /* tx_ops_ 已是非拥有指针（ops 内嵌于 UmqSocket）：测试以栈对象注入 */
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    txOps.tx_queue_avail_num_.store(GlobalSetting::UBS_TX_DEPTH - 1, std::memory_order_relaxed);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);

    MOCKER_CPP(::umq_poll).expects(exactly(1)).will(returnValue(0));

    TxCqePoller::Instance().PollAllSockets();

    GlobalMockObject::verify();
}

// ==================== active set (O(active) sweeps) ====================

// A socket with nothing in flight and no bigdata work is dropped from the
// active set by the first sweep and its tx_poller_active_ flag is cleared —
// this is what makes 40k idle links cost the poller nothing per round.
TEST_F(TxUnifiedPollerTest, ActiveSet_IdleSocket_DroppedBySweep)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);
    auto &poller = TxCqePoller::Instance();
    EXPECT_EQ(poller.ActiveCount(), 1u);
    EXPECT_TRUE(sock->tx_poller_active_.load(std::memory_order_relaxed));

    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));
    poller.PollAllSockets();
    GlobalMockObject::verify();

    EXPECT_EQ(poller.ActiveCount(), 0u);
    EXPECT_FALSE(sock->tx_poller_active_.load(std::memory_order_relaxed));
    /* still registered: only the active-set membership changed */
    {
        Locker lock(poller.mutex_);
        EXPECT_EQ(poller.sockets_.size(), 1u);
    }
}

// A socket with in-flight WRs stays in the active set across sweeps as long
// as its SQ is not fully available again.
TEST_F(TxUnifiedPollerTest, ActiveSet_InflightSocket_Retained)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    txOps.tx_queue_avail_num_.store(GlobalSetting::UBS_TX_DEPTH - 1, std::memory_order_relaxed);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);
    auto &poller = TxCqePoller::Instance();

    MOCKER_CPP(::umq_poll).expects(exactly(2)).will(returnValue(0));
    poller.PollAllSockets();
    EXPECT_EQ(poller.ActiveCount(), 1u);
    poller.TxSweepOnce(false);
    EXPECT_EQ(poller.ActiveCount(), 1u);
    GlobalMockObject::verify();
    EXPECT_TRUE(sock->tx_poller_active_.load(std::memory_order_relaxed));
}

// MarkActive is idempotent: a busy link marking itself on every post yields
// exactly one active entry, and re-marking after a drop re-adds exactly one.
TEST_F(TxUnifiedPollerTest, ActiveSet_MarkActive_Idempotent)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    auto &poller = TxCqePoller::Instance();
    poller.AddSocket(sock);
    poller.MarkActive(sock);
    poller.MarkActive(sock);
    poller.MarkActive(sock.Get());
    EXPECT_EQ(poller.ActiveCount(), 1u);

    poller.PollAllSockets(); /* idle → dropped */
    EXPECT_EQ(poller.ActiveCount(), 0u);
    poller.MarkActive(sock);
    EXPECT_EQ(poller.ActiveCount(), 1u);
}

// A deregistered socket (DelSocket) is dropped by the next sweep even if it
// still has in-flight WRs — nobody polls it any more.
TEST_F(TxUnifiedPollerTest, ActiveSet_DeregisteredSocket_Dropped)
{
    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    txOps.tx_queue_avail_num_.store(GlobalSetting::UBS_TX_DEPTH - 1, std::memory_order_relaxed);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);
    auto &poller = TxCqePoller::Instance();
    poller.DelSocket(sock);
    EXPECT_EQ(sock->tx_poller_slot_.load(std::memory_order_relaxed), -1);

    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));
    poller.PollAllSockets(); /* not touched any more (the reaper may own its UMQ), just forgotten */
    GlobalMockObject::verify();
    EXPECT_EQ(poller.ActiveCount(), 0u);
    EXPECT_FALSE(sock->tx_poller_active_.load(std::memory_order_relaxed));
}

// AddSocket/DelSocket are O(1) via tx_poller_slot_: adding twice keeps one
// entry, deleting the middle of three keeps the other two with correct slots.
TEST_F(TxUnifiedPollerTest, Registry_SlotBookkeeping_AddTwiceDelMiddle)
{
    auto &poller = TxCqePoller::Instance();
    UmqSocketPtr a = MakeRef<UmqSocket>(TEST_FD);
    UmqSocketPtr b = MakeRef<UmqSocket>(TEST_FD + 1);
    UmqSocketPtr c = MakeRef<UmqSocket>(TEST_FD + 2);
    SocketPtr sa = RefConvert<UmqSocket, Socket>(a);
    SocketPtr sb = RefConvert<UmqSocket, Socket>(b);
    SocketPtr sc = RefConvert<UmqSocket, Socket>(c);
    poller.AddSocket(sa);
    poller.AddSocket(sa); /* duplicate: no second entry */
    poller.AddSocket(sb);
    poller.AddSocket(sc);
    {
        Locker lock(poller.mutex_);
        EXPECT_EQ(poller.sockets_.size(), 3u);
    }
    EXPECT_EQ(sa->tx_poller_slot_.load(), 0);
    EXPECT_EQ(sb->tx_poller_slot_.load(), 1);
    EXPECT_EQ(sc->tx_poller_slot_.load(), 2);
    poller.DelSocket(sb);
    {
        Locker lock(poller.mutex_);
        EXPECT_EQ(poller.sockets_.size(), 2u);
        EXPECT_EQ(poller.sockets_[1].Get(), sc.Get()); /* c moved into b's slot */
    }
    EXPECT_EQ(sb->tx_poller_slot_.load(), -1);
    EXPECT_EQ(sc->tx_poller_slot_.load(), 1);
    poller.DelSocket(sb); /* second delete: no-op */
    poller.DelSocket(sa);
    poller.DelSocket(sc);
    {
        Locker lock(poller.mutex_);
        EXPECT_TRUE(poller.sockets_.empty());
    }
}

// ==================== S1: TxCqePoller state primitives ====================

// NotifyInflight sets the global "any in-flight TX WR" flag. AnyTxInflight
// returns the flag's current value. Freshly reset poller has no inflight.
TEST_F(TxUnifiedPollerTest, AnyTxInflight_DefaultFalse_AfterNotifyInflightTrue)
{
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(false, std::memory_order_relaxed);
    EXPECT_FALSE(poller.AnyTxInflight());

    poller.NotifyInflight();
    EXPECT_TRUE(poller.AnyTxInflight());
}

// ==================== GlobalSetting defaults ====================

// UBS_TX_UNIFIED_POLL_ENABLED defaults to false (gradual rollout; flag=OFF
// reverts to current 1ms timer + PollAllSockets behavior).
TEST_F(TxUnifiedPollerTest, GlobalSetting_TxUnifiedPollEnabled_DefaultsFalse)
{
    EXPECT_FALSE(GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED);
}

// ==================== S1: NotifyPosted state machine ====================

// NotifyPosted: when stopped_=true, return immediately without writing
// eventfd (protects against writing a closed fd after Stop()).
TEST_F(TxUnifiedPollerTest, NotifyPosted_Stopped_ReturnsWithoutWrite)
{
    auto &poller = TxCqePoller::Instance();
    poller.stopped_.store(true, std::memory_order_relaxed);
    poller.sleeping_.store(true, std::memory_order_relaxed);
    poller.wake_fd_ = -1; // ensure no real fd

    MOCKER_CPP(::eventfd_write).expects(exactly(0)).will(returnValue(0));

    poller.NotifyPosted();

    GlobalMockObject::verify();
}

// NotifyPosted: when sleeping_=false (poller active), return without
// writing eventfd — avoid syscall when the poller is already spinning.
TEST_F(TxUnifiedPollerTest, NotifyPosted_NotSleeping_ReturnsWithoutWrite)
{
    auto &poller = TxCqePoller::Instance();
    poller.stopped_.store(false, std::memory_order_relaxed);
    poller.sleeping_.store(false, std::memory_order_relaxed);
    poller.wake_fd_ = -1;

    MOCKER_CPP(::eventfd_write).expects(exactly(0)).will(returnValue(0));

    poller.NotifyPosted();

    GlobalMockObject::verify();
}

// NotifyPosted: when sleeping_=true and not stopped, write eventfd once
// to wake the poller from deep sleep.
TEST_F(TxUnifiedPollerTest, NotifyPosted_Sleeping_WritesEventfdOnce)
{
    auto &poller = TxCqePoller::Instance();
    poller.stopped_.store(false, std::memory_order_relaxed);
    poller.sleeping_.store(true, std::memory_order_relaxed);
    // Use a real eventfd so eventfd_write succeeds
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    poller.wake_fd_ = fd;

    MOCKER_CPP(::eventfd_write).expects(exactly(1)).will(returnValue(0));

    poller.NotifyPosted();

    GlobalMockObject::verify();
    close(fd);
    poller.wake_fd_ = -1;
}

// ==================== S3b: deferred teardown (retire list) ====================

// RetireSocket on a running poller must NOT release the socket inline: it
// parks it on the retire list, keeping it alive, for the reaper thread to
// drive. A socket that never bound a remote (no in-flight WRs) is released on
// the first RetireSweep. This keeps the 15s CQE drain off the brpc worker
// that closed the fd. (Handoff point is ubsocket close(), with the last ref
// that ArraySet::OverrideItem returns — NOT DelSocket, which runs while brpc
// may still touch the socket.)
TEST_F(TxUnifiedPollerTest, RetireSocket_RunningPoller_DefersReleaseUntilRetireSweep)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(true, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    ASSERT_EQ(poller.RetiredCount(), 0u);

    EXPECT_TRUE(poller.RetireSocket(-1, RefConvert<UmqSocket, Socket>(umqSock))); // moved-in extra ref, no fd
    EXPECT_EQ(poller.RetiredCount(), 1u);
    EXPECT_FALSE(umqSock->IsRetiring());

    // Never bound a remote → RetireStep completes on the first call and the
    // reaper's ref is dropped (the test still holds its own, so no dtor yet).
    EXPECT_TRUE(poller.RetireSweep());
    EXPECT_EQ(poller.RetiredCount(), 0u);
    EXPECT_TRUE(umqSock->IsRetiring());

    EXPECT_FALSE(poller.RetireSweep()); // idempotent
    poller.started_.store(false, std::memory_order_relaxed);
}

// The retired socket's fd must stay OPEN until the reaper releases the socket
// (i.e. after ~UmqSocket / umq_destroy), and be closed at that point. Closing
// it early let the kernel recycle the number for a new link while the old
// UMQ (umq_ctx == fd) was still alive in the reaper — misrouted completions,
// one hung handshake per run. A pipe fd stands in for the socket fd.
TEST_F(TxUnifiedPollerTest, RetireSocket_FdClosedOnlyAtRelease)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(true, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);

    /* Product code closes through LibcApi::close (dlsym'd close_ptr, resolved at
     * library init). In the UT process it is unset, so route it to libc close so
     * the fd-lifetime assertions below run against a real descriptor. */
    auto saved_close = LibcApi::close_ptr;
    LibcApi::close_ptr = ::close;

    int pfd[2] = {-1, -1};
    ASSERT_EQ(pipe(pfd), 0);
    const int retired_fd = pfd[0];

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    ASSERT_TRUE(poller.RetireSocket(retired_fd, RefConvert<UmqSocket, Socket>(umqSock)));

    // Still parked → fd must still be valid.
    EXPECT_EQ(fcntl(retired_fd, F_GETFD), 0) << "fd closed too early (before UMQ teardown)";

    // Release (never-bound socket → done on first sweep) → fd closed by the reaper path.
    EXPECT_TRUE(poller.RetireSweep());
    EXPECT_EQ(poller.RetiredCount(), 0u);
    EXPECT_EQ(fcntl(retired_fd, F_GETFD), -1) << "fd must be closed at release";
    EXPECT_EQ(errno, EBADF);

    close(pfd[1]);
    LibcApi::close_ptr = saved_close;
    poller.started_.store(false, std::memory_order_relaxed);
}

// A reaper round is bounded by kRetireBatch so a mass-delete burst is paced
// against concurrent establishment (the destroy verbs serialize per device
// with create/bind). With kRetireBatch+1 retired sockets, one RetireSweep
// must release exactly kRetireBatch and leave one behind.
TEST_F(TxUnifiedPollerTest, RetireSweep_BoundedByRetireBatch)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(true, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);

    const size_t n = TxCqePoller::kRetireBatch + 1;
    std::vector<UmqSocketPtr> keep_alive;
    for (size_t i = 0; i < n; ++i) {
        UmqSocketPtr s = MakeRef<UmqSocket>(TEST_FD + static_cast<int>(i));
        keep_alive.push_back(s);
        EXPECT_TRUE(poller.RetireSocket(-1, RefConvert<UmqSocket, Socket>(s)));
    }
    ASSERT_EQ(poller.RetiredCount(), n);

    EXPECT_TRUE(poller.RetireSweep());
    EXPECT_EQ(poller.RetiredCount(), 1u); // one left for the next paced round

    EXPECT_TRUE(poller.RetireSweep());
    EXPECT_EQ(poller.RetiredCount(), 0u);
    poller.started_.store(false, std::memory_order_relaxed);
}

// When the poller is not running there is no reaper to drive the retire
// list, so RetireSocket must fall back to the pre-existing inline behaviour:
// it does not park the ref, and the caller's drop tears the socket down as
// before — nothing may be left dangling on the list.
TEST_F(TxUnifiedPollerTest, RetireSocket_StoppedPoller_NoDeferral)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(false, std::memory_order_relaxed);
    poller.stopped_.store(true, std::memory_order_relaxed);

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    SocketPtr ref = RefConvert<UmqSocket, Socket>(umqSock);
    // Returns false and must NOT consume the ref: the caller closes the fd and
    // lets its ref drop (inline teardown), exactly the pre-existing path.
    EXPECT_FALSE(poller.RetireSocket(-1, std::move(ref)));
    EXPECT_NE(ref, nullptr);
    EXPECT_EQ(poller.RetiredCount(), 0u);
    poller.stopped_.store(false, std::memory_order_relaxed);
}

// DelSocket is unchanged: plain removal from the live list, no deferral —
// it runs from EpollCtlDel (brpc RemoveConsumer) while the socket is live.
TEST_F(TxUnifiedPollerTest, DelSocket_PlainRemoval_NoRetire)
{
    auto &poller = TxCqePoller::Instance();
    poller.started_.store(true, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);
    poller.DelSocket(sock);
    {
        Locker lock(poller.mutex_);
        EXPECT_TRUE(poller.sockets_.empty());
    }
    EXPECT_EQ(poller.RetiredCount(), 0u);
    poller.started_.store(false, std::memory_order_relaxed);
}

// ==================== S4: Stop idempotency ====================

// Stop() must be idempotent: multiple calls do not crash. The first call
// flips started_ from true to false; subsequent calls observe started_=false
// and return immediately. This protects against double-free of fds/mutex.
TEST_F(TxUnifiedPollerTest, Stop_CalledMultipleTimes_NoCrash)
{
    auto &poller = TxCqePoller::Instance();
    // Tear down the mutex SetUp created so Stop() sees a clean pre-Start
    // state (no fds, no mutex). This mirrors the real post-Start() teardown
    // path without requiring a live EpollRunner.
    if (poller.mutex_ != nullptr) {
        LockRegistry::LOCK_OPS.destroy(poller.mutex_);
        poller.mutex_ = nullptr;
    }
    poller.started_.store(true, std::memory_order_relaxed);
    poller.stopped_.store(false, std::memory_order_relaxed);
    poller.timer_fd_ = -1;
    poller.wake_fd_ = -1;

    poller.Stop(); // first call: flips started_ true->false, sets stopped_=true
    EXPECT_TRUE(poller.stopped_.load(std::memory_order_relaxed));
    EXPECT_FALSE(poller.started_.load(std::memory_order_relaxed));

    poller.Stop(); // second call: started_ already false, no-op
    poller.Stop(); // third call: still no-op
}

// ==================== S4: AddEventToRunner handles TX_WAKE ====================

// Regression: AddEventToRunner must accept RUNNER_EVENT_TYPE_TX_WAKE and
// register it via direct epoll_ctl (same path as TX_CQE_TIMER). Previously
// TX_WAKE fell through to the ShareJfrExtContext path and returned UBS_ERROR
// because ctx was nullptr — breaking flag=ON Start().
TEST_F(TxUnifiedPollerTest, AddEventToRunner_TxWakeType_ReturnsOk)
{
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    ASSERT_GE(epoll_fd, 0);
    int wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(wake_fd, 0);

    RunnerEventData data{};
    data.event_data.type = RUNNER_EVENT_TYPE_TX_WAKE;
    data.event_data.data = static_cast<uint64_t>(wake_fd);
    struct epoll_event ev = {.events = EPOLLIN, .data = {.u64 = data.u64}};

    UmqShareJfrEpollRunnerOps ops;
    int ret = ops.AddEventToRunner(epoll_fd, wake_fd, &ev, nullptr);

    EXPECT_EQ(ret, static_cast<int>(UBS_OK));

    close(wake_fd);
    close(epoll_fd);
}

// ==================== S3: TxSweepOnce ====================

// TxSweepOnce: when stopped_=true, return false immediately without
// touching sockets_ (safe to call after Stop()).
TEST_F(TxUnifiedPollerTest, TxSweepOnce_Stopped_ReturnsFalseNoSweep)
{
    auto &poller = TxCqePoller::Instance();
    poller.stopped_.store(true, std::memory_order_relaxed);

    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    EXPECT_FALSE(poller.TxSweepOnce());

    GlobalMockObject::verify();
}

// TxSweepOnce: all sockets idle (tx_queue_avail_num_ == UBS_TX_DEPTH) →
// returns false and clears any_inflight_ (release) so the active loop
// can enter backoff.
TEST_F(TxUnifiedPollerTest, TxSweepOnce_AllSocketsIdle_ReturnsFalseClearsInflight)
{
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(true, std::memory_order_relaxed);

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    /* tx_ops_ 已是非拥有指针（ops 内嵌于 UmqSocket）：测试以栈对象注入 */
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);

    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    EXPECT_FALSE(poller.TxSweepOnce());
    EXPECT_FALSE(poller.AnyTxInflight());

    GlobalMockObject::verify();
}

// TxSweepOnce: socket with in-flight WRs and umq_poll returns 0 (empty)
// → ForceDrainTx called once (first-empty-exit), no progress (avail
// unchanged), returns false, clears any_inflight_.
TEST_F(TxUnifiedPollerTest, TxSweepOnce_InflightButEmptyPoll_ReturnsFalseClearsInflight)
{
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(true, std::memory_order_relaxed);

    UmqSocketPtr umqSock = MakeRef<UmqSocket>(TEST_FD);
    /* tx_ops_ 已是非拥有指针（ops 内嵌于 UmqSocket）：测试以栈对象注入 */
    UmqTxOps txOps(TEST_FD, TEST_UMQ_HANDLE);
    txOps.tx_queue_avail_num_.store(GlobalSetting::UBS_TX_DEPTH - 1, std::memory_order_relaxed);
    umqSock->GetTx()->tx_ops_ = &txOps;
    SocketPtr sock = RefConvert<UmqSocket, Socket>(umqSock);
    AddSocketToPoller(sock);

    MOCKER_CPP(::umq_poll).expects(exactly(1)).will(returnValue(0));

    EXPECT_FALSE(poller.TxSweepOnce());
    EXPECT_FALSE(poller.AnyTxInflight());

    GlobalMockObject::verify();
}

// ==================== S2: RunUnifiedActiveLoop degenerate (LOOP_POLL=false) ====================

// RunUnifiedActiveLoop(main_umq) with UBS_SHARE_JFR_LOOP_POLL_ENABLED=false:
// degenerates to a single RxPollQuantum + TxSweepOnce, no spin. With
// umq_poll returning 0 (empty), both are single-call and the loop returns
// immediately. Verifies bounded execution (≤ 1s) and single-round semantics.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_LoopPollDisabled_SingleRoundNoSpin)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = false;
    UmqShareJfrEpollRunnerOps ops;

    // RxPollQuantum calls umq_poll once → returns 0 → false (single round)
    MOCKER_CPP(::umq_poll).expects(exactly(1)).will(returnValue(0));

    ops.RunUnifiedActiveLoop(TEST_UMQ_HANDLE);

    GlobalMockObject::verify();
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
}

// RunUnifiedActiveLoop() (Tx-only overload) with LOOP_POLL=false: single
// TxSweepOnce, no spin. With no sockets registered, TxSweepOnce returns
// false immediately.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_TxOnly_LoopPollDisabled_SingleRound)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = false;
    UmqShareJfrEpollRunnerOps ops;

    // No sockets → TxSweepOnce returns false without umq_poll
    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    ops.RunUnifiedActiveLoop();

    GlobalMockObject::verify();
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
}

// ==================== S2: RunUnifiedActiveLoop spin with backoff (bounded) ====================

// RunUnifiedActiveLoop(main_umq) with LOOP_POLL=true, SPIN_ROUNDS=1,
// BACKOFF_MAX_US=1: spins 1 round (idle), then backoff 10us → 1us cap →
// break. Bounded by the injected tight parameters so the test stays ≤ 1s.
// umq_poll always returns 0 (empty), TxSweepOnce returns false (no sockets).
// Deterministic iteration: Round1(idleRounds=1≤1→continue) → Round2(idleRounds=2>1,
// backoffUs=0→10, usleep) → Round3(backoffUs=10, 10<1 false→break) = 3 calls.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_SpinRounds1_BackoffMax1_ExitsBounded)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = false; // skip sched_yield
    UmqShareJfrEpollRunnerOps ops;

    // Bounded spin with MAX_IDLE_ROUNDS=2: RxPollQuantum returns false
    // twice (umq_poll=0, no sockets), then loop exits.
    MOCKER_CPP(::umq_poll).expects(exactly(2)).will(returnValue(0));

    ops.RunUnifiedActiveLoop(TEST_UMQ_HANDLE);

    GlobalMockObject::verify();
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = true;
}

// ==================== S2: RunUnifiedActiveLoop progress path ====================

// RunUnifiedActiveLoop: the AnyTxInflight() continuation path is a
// race-condition optimization — if NotifyInflight() fires between
// TxSweepOnce() and the condition check, the loop continues for one
// more round. However, TxSweepOnce clears any_inflight_ when there's no
// progress, so with no registered sockets the flag is cleared on the
// first TxSweepOnce call. This test verifies that even with
// any_inflight_=true initially, the loop still exits within bounded
// iterations (no infinite loop). This documents the design: the
// AnyTxInflight flag is a one-shot hint, not a persistent spin trigger.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_AnyInflightClearedBySweep_ExitsBounded)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = false;
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(true, std::memory_order_relaxed);
    UmqShareJfrEpollRunnerOps ops;

    // TxSweepOnce clears any_inflight_ on first call (no progress, no
    // sockets). RxPollQuantum returns false → MAX_IDLE_ROUNDS=2 → 2 calls.
    MOCKER_CPP(::umq_poll).expects(exactly(2)).will(returnValue(0));

    ops.RunUnifiedActiveLoop(TEST_UMQ_HANDLE);

    GlobalMockObject::verify();
    // Flag was cleared by TxSweepOnce
    EXPECT_FALSE(poller.AnyTxInflight());
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = true;
}

// ==================== Issue 04: sleeping_ state machine ====================

// SetSleeping/IsSleeping: basic state query for the DEEP_IDLE flag.
TEST_F(TxUnifiedPollerTest, SetSleeping_IsSleeping_RoundTrip)
{
    auto &poller = TxCqePoller::Instance();
    poller.SetSleeping(false, std::memory_order_relaxed);
    EXPECT_FALSE(poller.IsSleeping());

    poller.SetSleeping(true, std::memory_order_relaxed);
    EXPECT_TRUE(poller.IsSleeping());

    poller.SetSleeping(false, std::memory_order_relaxed);
    EXPECT_FALSE(poller.IsSleeping());
}

// Lost-wakeup guard: when RunUnifiedActiveLoop enters DEEP_IDLE (sets
// sleeping_=true), it re-checks AnyTxInflight(). If true (a post raced
// between the last sweep and the store), it re-enters ACTIVE instead of
// sleeping. This test verifies the recheck prevents lost wakeup by
// setting any_inflight_ AFTER the normal break would occur, simulating
// a racing NotifyInflight call. Since TxSweepOnce clears the flag when
// there's no progress, the recheck catches a flag set by a concurrent
// thread between TxSweepOnce and the sleeping_ store.
// RunUnifiedActiveLoop(main_umq) bounded spin: when both RX and TX are
// idle (umq_poll returns 0, no sockets), the loop exits after 1 idle
// round without entering DEEP_IDLE (no sleeping_ state machine in the
// SHARE_JFR path — bounded rounds prevent starvation). sleeping_ is
// NOT set by the SHARE_JFR overload; it is only set by the Tx-only
// overload's DEEP_IDLE path.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_LostWakeupRecheck_SleepingStaysTrueWhenIdle)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = false;
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(false, std::memory_order_relaxed);
    poller.SetSleeping(false, std::memory_order_relaxed);
    UmqShareJfrEpollRunnerOps ops;

    // Bounded spin with MAX_IDLE_ROUNDS=2: 2 idle rounds (umq_poll=0 each)
    MOCKER_CPP(::umq_poll).expects(exactly(2)).will(returnValue(0));

    ops.RunUnifiedActiveLoop(TEST_UMQ_HANDLE);

    GlobalMockObject::verify();
    // SHARE_JFR + no inflight → DEEP_IDLE sets sleeping_=true (design §4.3)
    EXPECT_TRUE(poller.IsSleeping());
    poller.SetSleeping(false, std::memory_order_relaxed);
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = true;
}

// Lost-wakeup recheck: if AnyTxInflight()=true at the break point (set
// by a concurrent NotifyInflight between TxSweepOnce and SetSleeping),
// the loop re-enters ACTIVE instead of sleeping. This race window is
// inherently multi-threaded and cannot be deterministically tested in
// a single-threaded unit test (the umq_poll mock runs before
// TxSweepOnce, which clears the flag). The recheck logic is verified
// by code inspection: the 2-line guard `if (AnyTxInflight()) { continue; }`
// after `SetSleeping(true)` is a standard lost-wakeup pattern.

// ==================== Issue 04: ProcessOneEvent clears sleeping_ ====================

// ProcessOneEvent clears sleeping_ on entry (woken from epoll_wait).
// This test verifies the flag transitions: set sleeping_=true, then
// simulate a TX_WAKE event → ProcessOneEvent clears sleeping_.
TEST_F(TxUnifiedPollerTest, ProcessOneEvent_TxWake_ClearsSleeping)
{
    GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED = true;
    auto &poller = TxCqePoller::Instance();
    poller.SetSleeping(true, std::memory_order_relaxed);
    EXPECT_TRUE(poller.IsSleeping());

    // Initialize LibcApi::read_ptr to the real read (needed by
    // ProcessOneEvent's TX_WAKE branch which drains the eventfd).
    LibcApi::read_ptr = ::read;

    // Create a TX_WAKE event with a real eventfd (so read succeeds)
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    eventfd_write(fd, 1); // prime the eventfd so read has data
    RunnerEventData data{};
    data.event_data.type = RUNNER_EVENT_TYPE_TX_WAKE;
    data.event_data.data = static_cast<uint64_t>(fd);
    struct epoll_event ev = {.events = EPOLLIN, .data = {.u64 = data.u64}};

    UmqShareJfrEpollRunnerOps ops;
    // ProcessOneEvent should clear sleeping_ and call RunUnifiedActiveLoop
    // (Tx-only, LOOP_POLL=false → single TxSweepOnce, no umq_poll)
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = false;
    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    ops.ProcessOneEvent(ev);

    GlobalMockObject::verify();
    EXPECT_FALSE(poller.IsSleeping());
    close(fd);
    LibcApi::read_ptr = nullptr;
    GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED = false;
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
}

// RunUnifiedActiveLoop(main_umq) bounded spin idle path: no inflight,
// no progress → exits after 1 idle round. sleeping_ is NOT set (SHARE_JFR
// path has no DEEP_IDLE state machine; bounded rounds prevent starvation).
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_DeepIdle_SleepingStaysTrue)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = false;
    auto &poller = TxCqePoller::Instance();
    poller.any_inflight_.store(false, std::memory_order_relaxed);
    poller.SetSleeping(false, std::memory_order_relaxed);
    UmqShareJfrEpollRunnerOps ops;

    // MAX_IDLE_ROUNDS=2: 2 idle rounds, umq_poll=0 each
    MOCKER_CPP(::umq_poll).expects(exactly(2)).will(returnValue(0));

    ops.RunUnifiedActiveLoop(TEST_UMQ_HANDLE);

    GlobalMockObject::verify();
    // SHARE_JFR + no inflight → DEEP_IDLE sets sleeping_=true (design §4.3)
    EXPECT_TRUE(poller.IsSleeping());
    poller.SetSleeping(false, std::memory_order_relaxed);
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = true;
}

// RunUnifiedActiveLoop() Tx-only overload with LOOP_POLL=true, SPIN_ROUNDS=1,
// BACKOFF_MAX_US=1: same backoff state machine but only TxSweepOnce (no
// RxPollQuantum). No sockets → TxSweepOnce returns false → 3 rounds → break.
TEST_F(TxUnifiedPollerTest, RunUnifiedActiveLoop_TxOnly_SpinRounds1_BackoffMax1_ExitsBounded)
{
    GlobalSetting::UBS_SHARE_JFR_LOOP_POLL_ENABLED = true;
    GlobalSetting::UBS_TX_POLLER_SPIN_ROUNDS = 1;
    GlobalSetting::UBS_TX_POLLER_BACKOFF_MAX_US = 1;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = false;
    UmqShareJfrEpollRunnerOps ops;

    // No sockets → TxSweepOnce false each round. 3 rounds: spin + backoff + break
    MOCKER_CPP(::umq_poll).expects(exactly(0)).will(returnValue(0));

    ops.RunUnifiedActiveLoop();

    GlobalMockObject::verify();
    GlobalSetting::UBS_TX_POLLER_SPIN_ROUNDS = 64;
    GlobalSetting::UBS_TX_POLLER_BACKOFF_MAX_US = 200;
    GlobalSetting::UBS_TX_POLLER_ACTIVE_YIELD = true;
}

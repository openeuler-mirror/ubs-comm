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
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>

#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_lock.h"
#include "core/ubsocket_data_tx.h"
#include "core/ubsocket_raw_socket.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
constexpr int TEST_FD = 100;
constexpr int TEST_EPOLL_FD = 101;
constexpr int TEST_TIMER_FD = 102;

int g_epollCreateRet = TEST_EPOLL_FD;
int g_epollCtlRet = 0;
bool g_deliverTimerEvent = false;
bool g_waitEintr = false;
std::atomic<uint32_t> g_polledCount{0};

int MockEpollCreate1(int)
{
    return g_epollCreateRet;
}

int MockEpollCtl(int, int, int, struct epoll_event *)
{
    return g_epollCtlRet;
}

int MockEpollWait(int, struct epoll_event *events, int maxevents, int)
{
    if (g_deliverTimerEvent && events != nullptr && maxevents > 0) {
        events[0].events = EPOLLIN;
        events[0].data.fd = TEST_TIMER_FD;
        return 1;
    }
    if (g_waitEintr) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

ssize_t MockReadTimer(int, void *buf, size_t size)
{
    if (buf == nullptr || size < sizeof(uint64_t)) {
        return -1;
    }
    *static_cast<uint64_t *>(buf) = 1;
    return static_cast<ssize_t>(sizeof(uint64_t));
}

int MockClose(int)
{
    return 0;
}

int MockTimerfdCreate(int, int)
{
    return TEST_TIMER_FD;
}

int MockTimerfdSetTime(int, int, const struct itimerspec *, struct itimerspec *)
{
    return 0;
}

u_mutex_t *NullCreate(u_mutex_type_t)
{
    return nullptr;
}

int ExtDestroy(u_mutex_t *)
{
    return 0;
}

int ExtLock(u_mutex_t *)
{
    return 0;
}

int ExtUnlock(u_mutex_t *)
{
    return 0;
}

int ExtTryLock(u_mutex_t *)
{
    return 0;
}

class PollerTestSocket : public SocketBase {
public:
    PollerTestSocket(int fd, SocketType type) : SocketBase(fd, type) {}
    ock::ubs::Result Initialize() noexcept override
    {
        return UBS_OK;
    }
    void UnInitialize() noexcept override {}
    bool IsBindRemote() override
    {
        return false;
    }
};

class FakeTxOps : public DataTxOps {
public:
    ssize_t WriteV(const SocketPtr &, const struct iovec *, int, uint32_t) noexcept override
    {
        return 0;
    }
    ock::ubs::Result Flush(const SocketPtr &, uint32_t) noexcept override
    {
        return UBS_OK;
    }
    ock::ubs::Result TriggerPollOut(const SocketPtr &, uint32_t) noexcept override
    {
        return UBS_OK;
    }
    int PollTx(Socket *) noexcept override
    {
        g_polledCount.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
};

template <typename Pred>
bool WaitUntil(Pred pred)
{
    for (uint32_t i = 0; i < 200; ++i) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}
} // namespace

class UbsocketTxCqePollerTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LockRegistry::RegisterDefaultOps();
        (void)LibcApi::Load();
        savedEpollCreate1_ = LibcApi::epoll_create1_ptr;
        savedEpollCtl_ = LibcApi::epoll_ctl_ptr;
        savedEpollWait_ = LibcApi::epoll_wait_ptr;
        savedRead_ = LibcApi::read_ptr;
        savedClose_ = LibcApi::close_ptr;

        LibcApi::epoll_create1_ptr = MockEpollCreate1;
        LibcApi::epoll_ctl_ptr = MockEpollCtl;
        LibcApi::epoll_wait_ptr = MockEpollWait;
        LibcApi::read_ptr = MockReadTimer;
        LibcApi::close_ptr = MockClose;

        g_epollCreateRet = TEST_EPOLL_FD;
        g_epollCtlRet = 0;
        g_deliverTimerEvent = false;
        g_waitEintr = true;
        g_polledCount.store(0);
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        LibcApi::epoll_create1_ptr = savedEpollCreate1_;
        LibcApi::epoll_ctl_ptr = savedEpollCtl_;
        LibcApi::epoll_wait_ptr = savedEpollWait_;
        LibcApi::read_ptr = savedRead_;
        LibcApi::close_ptr = savedClose_;
        (void)LockRegistry::RegisterDefaultOps();
    }

    epoll_create1_api savedEpollCreate1_ = nullptr;
    epoll_ctl_api savedEpollCtl_ = nullptr;
    epoll_wait_api savedEpollWait_ = nullptr;
    read_api savedRead_ = nullptr;
    close_api savedClose_ = nullptr;
};

TEST_F(UbsocketTxCqePollerTest, StartTwiceAndStopIdempotent)
{
    MOCKER(::timerfd_create).stubs().will(invoke(MockTimerfdCreate));
    MOCKER(::timerfd_settime).stubs().will(invoke(MockTimerfdSetTime));

    TxCqePoller poller;
    EXPECT_EQ(0, poller.Start());
    EXPECT_EQ(0, poller.Start());
    EXPECT_TRUE(poller.started_.load());
    poller.Stop();
    poller.Stop();
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, StartMutexCreateFailure)
{
    u_external_lock_ops_t ops{
        .create = NullCreate, .destroy = ExtDestroy, .lock = ExtLock, .unlock = ExtUnlock, .try_lock = ExtTryLock};
    ASSERT_EQ(UBS_OK, LockRegistry::RegisterLockOps(&ops));

    TxCqePoller poller;
    EXPECT_EQ(-1, poller.Start());
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, StartEpollCreateFailure)
{
    g_epollCreateRet = -1;
    TxCqePoller poller;
    EXPECT_EQ(-1, poller.Start());
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, StartTimerfdCreateFailure)
{
    MOCKER(::timerfd_create).stubs().will(returnValue(-1));
    TxCqePoller poller;
    EXPECT_EQ(-1, poller.Start());
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, StartEpollCtlFailure)
{
    MOCKER(::timerfd_create).stubs().will(invoke(MockTimerfdCreate));
    g_epollCtlRet = -1;
    TxCqePoller poller;
    EXPECT_EQ(-1, poller.Start());
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, StartTimerfdSetTimeFailure)
{
    MOCKER(::timerfd_create).stubs().will(invoke(MockTimerfdCreate));
    MOCKER(::timerfd_settime).stubs().will(returnValue(-1));
    TxCqePoller poller;
    EXPECT_EQ(-1, poller.Start());
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UbsocketTxCqePollerTest, AddAndDelSocketDeduplicates)
{
    MOCKER(::timerfd_create).stubs().will(invoke(MockTimerfdCreate));
    MOCKER(::timerfd_settime).stubs().will(invoke(MockTimerfdSetTime));

    TxCqePoller poller;
    ASSERT_EQ(0, poller.Start());

    auto raw = MakeRef<RawSocket>(TEST_FD);
    SocketPtr sock = RefConvert<RawSocket, Socket>(raw);
    poller.AddSocket(SocketPtr());
    EXPECT_TRUE(poller.sockets_.empty());

    poller.AddSocket(sock);
    poller.AddSocket(sock);
    EXPECT_EQ(1U, poller.sockets_.size());

    auto otherRaw = MakeRef<RawSocket>(TEST_FD + 1);
    SocketPtr other = RefConvert<RawSocket, Socket>(otherRaw);
    poller.DelSocket(SocketPtr());
    poller.DelSocket(other);
    EXPECT_EQ(1U, poller.sockets_.size());

    poller.DelSocket(sock);
    EXPECT_TRUE(poller.sockets_.empty());
    poller.Stop();
}

TEST_F(UbsocketTxCqePollerTest, TimerEventPollsSocketsAndSkipsInvalidEntries)
{
    MOCKER(::timerfd_create).stubs().will(invoke(MockTimerfdCreate));
    MOCKER(::timerfd_settime).stubs().will(invoke(MockTimerfdSetTime));

    TxCqePoller poller;
    /* null entry and a socket without tx ops must not crash the poller thread */
    poller.sockets_.push_back(SocketPtr());
    auto noTxRaw = MakeRef<PollerTestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    poller.sockets_.push_back(RefConvert<PollerTestSocket, Socket>(noTxRaw));

    auto raw = MakeRef<PollerTestSocket>(TEST_FD + 2, SocketType::SOCK_TYPE_URMA);
    SocketPtr sock = RefConvert<PollerTestSocket, Socket>(raw);
    raw->tx_ = DataTx(sock, new FakeTxOps());
    poller.sockets_.push_back(sock);

    g_deliverTimerEvent = true;
    ASSERT_EQ(0, poller.Start());
    EXPECT_TRUE(WaitUntil([]() { return g_polledCount.load() > 0; }));
    poller.Stop();
    EXPECT_GE(g_polledCount.load(), 1U);
}

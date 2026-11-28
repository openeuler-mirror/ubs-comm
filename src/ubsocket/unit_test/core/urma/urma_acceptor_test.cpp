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
#include <netinet/in.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <memory>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_thread_pool.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_conn_reactor.h"
#include "core/ubsocket_core_types.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_acceptor.h"
#include "core/ubsocket_socket_helper.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_event_epoll.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_acceptor_ops.h"
#include "core/urma/urma_socket_types.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;
static const uint32_t TEST_VERSION = 0x00000101;

static int g_send_call_count = 0;
static int g_recv_call_count = 0;

static ock::ubs::Result MockRecvPrefixedFail(int, void *, uint32_t, uint32_t)
{
    return UBS_ERROR;
}

static ock::ubs::Result MockRecvPrefixedMajorMismatch(int, void *body, uint32_t, uint32_t)
{
    UrmaNegotiateReq *req = static_cast<UrmaNegotiateReq *>(body);
    req->peer_version = 0xFF000000;
    req->trans_mode = RM_CTP;
    req->send_buf_kb = 16;
    req->recv_buf_kb = 16;
    req->context_count = 1; /* legacy enumeration, no longer used for path selection */
    return UBS_OK;
}

static ock::ubs::Result MockRecvPrefixedCompatible(int, void *body, uint32_t, uint32_t)
{
    UrmaNegotiateReq *req = static_cast<UrmaNegotiateReq *>(body);
    req->peer_version = TEST_VERSION;
    req->trans_mode = RM_CTP;
    /* negotiate now requires both ends to agree on the default ring size */
    req->send_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req->recv_buf_kb = UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
    req->context_count = 1; /* legacy enumeration, no longer used for path selection */
    req->client_physical_cpu_id = 0;
    return UBS_OK;
}

static ock::ubs::Result MockRecvPrefixedCompatibleWithPath1Cooling(int fd, void *body, uint32_t size, uint32_t timeout)
{
    auto result = MockRecvPrefixedCompatible(fd, body, size, timeout);
    static_cast<UrmaNegotiateReq *>(body)->path_cooling_mask = 0x01;
    return result;
}

static ock::ubs::Result MockRecvPrefixedWithStaleConn(int fd, void *body, uint32_t size, uint32_t timeout)
{
    auto result = MockRecvPrefixedCompatible(fd, body, size, timeout);
    static_cast<UrmaNegotiateReq *>(body)->last_conn_id = 0x1234;
    return result;
}

/* 捕获 SendLengthPrefixed 发出的 rsp 内容，供 mismatch 用例断言 */
static UrmaNegotiateRsp g_captured_rsp = {};
static ock::ubs::Result MockSendPrefixedCaptureRsp(int, const void *body, uint32_t, uint32_t)
{
    if (body != nullptr) {
        g_captured_rsp = *static_cast<const UrmaNegotiateRsp *>(body);
    }
    return UBS_OK;
}

static ock::ubs::Result MockSendPrefixedOk(int, const void *, uint32_t, uint32_t)
{
    return UBS_OK;
}

static ock::ubs::Result MockSendPrefixedFail(int, const void *, uint32_t, uint32_t)
{
    return UBS_ERROR;
}

static char g_mock_buf[2 * 1024 * 1024];
static void *MockDirectAllocate(size_t)
{
    return g_mock_buf;
}
static void MockDirectRelease(void *) {}

/* CreateSocketResources 传播类用例不验证 eager 分配语义，不依赖进程默认值；作用域退出即恢复，断言失败也不污染后续用例 */
class ScopedLazySendAlloc {
public:
    explicit ScopedLazySendAlloc(bool enabled) : saved_(UrmaSetting::UBS_SEND_BUF_LAZY_ALLOC)
    {
        UrmaSetting::UBS_SEND_BUF_LAZY_ALLOC = enabled;
    }
    ~ScopedLazySendAlloc()
    {
        UrmaSetting::UBS_SEND_BUF_LAZY_ALLOC = saved_;
    }

private:
    bool saved_;
};
} // namespace

class UrmaAcceptorOpsTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_send_call_count = 0;
        g_recv_call_count = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        UrmaBackend::Instance().context_pool_ = MakeRef<UrmaContextPool>();
        urma_device_attr_t dev_attr = {};
        urma_eid_info_t eid_info = {};
        auto dev = MakeRef<UrmaDevice>("ut_dev", "", dev_attr);
        auto ctx = MakeRef<UrmaContext>(nullptr, dev, eid_info);
        ctx->affinity_ = false;
        auto context_pool = UrmaBackend::Instance().context_pool_;
        context_pool->contexts_by_index_[6] = ctx;
        context_pool->sorted_contexts_.push_back(ctx);
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        UrmaBackend::Instance().context_pool_ = nullptr;
    }
};

TEST_F(UrmaAcceptorOpsTest, Construct_Destruct_NoCrash)
{
    UrmaAcceptorOps ops(TEST_FD);
}

TEST_F(UrmaAcceptorOpsTest, PrepareConnect_ReturnsOk)
{
    UrmaAcceptorOps ops(TEST_FD);
    ock::ubs::Result ret = ops.PrepareConnect(TEST_FD);
    EXPECT_EQ(UBS_OK, ret);
}

TEST_F(UrmaAcceptorOpsTest, ValidateProtocol_ReturnsZero)
{
    UrmaAcceptorOps ops(TEST_FD);
    uint64_t protocol = 0;
    ssize_t recv_size = 0;
    int ret = ops.ValidateProtocol(TEST_FD, protocol, recv_size);
    EXPECT_EQ(0, ret);
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_NullSocket_ReturnsInvalidParam)
{
    UrmaAcceptorOps ops(TEST_FD);
    ock::ubs::Result ret = ops.Negotiate(nullptr);
    EXPECT_EQ(UBS_INVALID_PARAM, ret);
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_RecvPrefixedFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_NE(UBS_OK, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_VersionMajorMismatch_ReturnsDegradableTcpExchange)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedMajorMismatch));

    /* mismatch 回帧：ret_code=0，negotiated_version=本端版本，供对端判定降级 */
    g_captured_rsp = {};
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedCaptureRsp));

    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_EQ(UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK, ret);
    EXPECT_EQ(0, g_captured_rsp.ret_code);
    EXPECT_EQ(UBS_PROTOCOL_VERSION.GetWhole(), g_captured_rsp.negotiated_version);
    EXPECT_EQ(-1, g_captured_rsp.selected_context_index); /* mismatch 通知不携带 context */

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_NoContext_ReturnsTcpExchange)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    UrmaBackend::Instance().context_pool_->sorted_contexts_.clear();

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatible));

    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(returnValue(static_cast<ssize_t>(-1)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    tmp_context_pool->contexts_by_index_[6] = tmp_context;
    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_EQ(UBS_ERROR, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_MismatchSendRspFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedMajorMismatch));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_EQ(UBS_ERROR, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_SendRspFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatible));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    tmp_context_pool->contexts_by_index_[6] = tmp_context;

    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_NE(UBS_OK, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_SuccessSkipsMaskedPath)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatibleWithPath1Cooling));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    tmp_context_pool->contexts_by_index_[6] = tmp_context;
    tmp_context_pool->contexts_by_index_[7] = tmp_context;

    ock::ubs::Result ret = ops.Negotiate(sock_ptr);
    EXPECT_EQ(UBS_OK, ret);
    EXPECT_EQ(2, sock->PathId());
    EXPECT_EQ(7, sock->LocalActiveIndex());

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, CreateSocketResources_NullSocket_ReturnsInvalidParam)
{
    UrmaAcceptorOps ops(TEST_FD);
    ock::ubs::Result ret = ops.CreateSocketResources(nullptr);
    EXPECT_EQ(UBS_INVALID_PARAM, ret);
}

TEST_F(UrmaAcceptorOpsTest, CreateSocketResources_GenerateOpsFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    SocketPtr sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    /* 本用例只断言 GenerateSocketCommOps 失败传播，eager send 分配需要真实 allocator+context，超出用例范围 */
    ScopedLazySendAlloc lazy(true);
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    MOCKER_CPP(&SocketBase::GenerateSocketCommOps).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    EXPECT_EQ(UBS_ERROR, ops.CreateSocketResources(sock_ptr));
    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, CreateSocketResources_PropagatesExchangeResult)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    SocketPtr sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    /* 本用例只断言 ExchangeSocketResources 结果传播，eager send 分配需要真实 allocator+context，超出用例范围 */
    ScopedLazySendAlloc lazy(true);
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    MOCKER_CPP(&SocketBase::GenerateSocketCommOps).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    MOCKER_CPP(&UrmaSocket::ExchangeSocketResources)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_TCP_EXCHANGE)));

    EXPECT_EQ(UBS_TCP_EXCHANGE, ops.CreateSocketResources(sock_ptr));
    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, DestroySocketResources_NoCrashWhenNotCreated)
{
    UrmaAcceptorOps ops(TEST_FD);
    ops.DestroySocketResources();
}

TEST_F(UrmaAcceptorOpsTest, CleanStaleSockBreaksMatchingAcceptedSocket)
{
    constexpr int STALE_FD = 101;
    constexpr uint64_t STALE_CONN_ID = 0x1234;
    UrmaAcceptorOps ops(TEST_FD);
    auto current = MakeRef<UrmaSocket>(TEST_FD);
    auto stale = MakeRef<UrmaSocket>(STALE_FD);
    current->SetConnId(0x5678);
    stale->SetConnId(STALE_CONN_ID);
    stale->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    stale->event_fd_ = 102;
    stale->State(SOCK_STAT_ESTABLISHED);
    ArraySet<Socket>::GetInstance().OverrideItem(STALE_FD, stale.Get());

    MOCKER(eventfd_write).stubs().will(returnValue(0));

    SocketPtr currentSocket = RefConvert<UrmaSocket, Socket>(current);
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedWithStaleConn));
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    EXPECT_EQ(UBS_OK, ops.Negotiate(currentSocket));

    EXPECT_EQ(SOCK_STAT_BROKEN, stale->State());
}

/* ======================== Acceptor wakeup init (multi-port fix, issue #3) ======================== */

class UrmaAcceptorWakeupTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        ArraySet<EventPoll>::GetInstance().Init();
        UrmaSetting::Init();
        if (g_socket_epoll_lock == nullptr) {
            g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
        }
        epfd_ = epoll_create1(EPOLL_CLOEXEC);
        ASSERT_GE(epfd_, 0);
        /* poll_ is a heap MakeRef (released last) so it outlives the Acceptor teardown chain (CleanUp -> RemoveWakeupCallback) */
        poll_ = RefStaticCast<EventPoll>(MakeRef<UrmaEventPoll>(epfd_));
        ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, poll_.Get());
        listenFdA_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); /* fake listen fd: just needs to be valid */
        listenFdB_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        ASSERT_GE(listenFdA_, 0);
        ASSERT_GE(listenFdB_, 0);
    }

    void TearDown() override
    {
        errno = 0;
        ArraySet<Socket>::GetInstance().ReleaseAll();
        ArraySet<EventPoll>::GetInstance().ReleaseAll();
        CleanAllSocketEpollMappers();
        if (g_socket_epoll_lock != nullptr) {
            LockRegistry::RW_LOCK_OPS.destroy(g_socket_epoll_lock);
            g_socket_epoll_lock = nullptr;
        }
        (void)close(listenFdA_);
        (void)close(listenFdB_);
        (void)close(epfd_);
    }

    /* Map listen fd to epoll (mimics brpc-side EpollCtl ADD registration) */
    void RegisterMapper(int listen_fd)
    {
        EpollMapperPtr mapper;
        (void)CreateSocketEpollMapper(listen_fd, mapper);
        ASSERT_TRUE(mapper != nullptr);
        mapper->Add(epfd_);
    }

    int epfd_ = -1;
    int listenFdA_ = -1;
    int listenFdB_ = -1;
    EventPollPtr poll_;
};

class UrmaAsyncAcceptDrainTest
    : public UrmaAcceptorWakeupTest
    , public ::testing::WithParamInterface<ConnMode> {
protected:
    void TearDown() override
    {
        if (GetParam() == ConnMode::FULL_ASYNC) {
            ConnDispatcher::Instance().Stop();
        } else {
            ExecutorService::GetExecutorService()->Stop();
        }
        acceptor_.reset();
        GlobalMockObject::verify();
        GlobalSetting::UBS_CONNECTS_MODE = savedMode_;
        GlobalSetting::UBS_HAND_SHAKE_MODE = savedHandshake_;
        UrmaAcceptorWakeupTest::TearDown();
        if (tcpListener_ >= 0) {
            (void)close(tcpListener_);
        }
    }

    static bool QueuePeer(const sockaddr *peer, socklen_t addrLen)
    {
        const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        bool connected = connect(fd, peer, addrLen) == 0;
        if (!connected && errno == EINPROGRESS) {
            pollfd writable{fd, POLLOUT, 0};
            int socketError = 0;
            socklen_t errorLen = sizeof(socketError);
            connected = poll(&writable, 1, 100) == 1 &&
                        getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorLen) == 0 && socketError == 0;
        }
        (void)close(fd);
        return connected;
    }

    const ConnMode savedMode_ = GlobalSetting::UBS_CONNECTS_MODE;
    const UBHandshakeMode savedHandshake_ = GlobalSetting::UBS_HAND_SHAKE_MODE;
    int tcpListener_ = -1;
    std::unique_ptr<Acceptor> acceptor_;
};

TEST_P(UrmaAsyncAcceptDrainTest, DrainsListenerWithoutHandshakeWakeups)
{
    constexpr int connectionCount = 3;
    GlobalSetting::UBS_CONNECTS_MODE = GetParam();
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::TFO;
    // Peers close without sending a TFO preamble, so handshakes cannot wake the listener.
    MOCKER_CPP(&SocketConnHelper::IsUbsConnection).stubs().will(returnValue(true));
    if (GetParam() == ConnMode::FULL_ASYNC) {
        ASSERT_EQ(UBS_OK, ConnDispatcher::Instance().Start(1));
    } else {
        ASSERT_TRUE(ExecutorService::GetExecutorService()->Start());
    }

    tcpListener_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ASSERT_GE(tcpListener_, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto *peer = reinterpret_cast<sockaddr *>(&addr);
    ASSERT_EQ(0, bind(tcpListener_, peer, sizeof(addr)));
    ASSERT_EQ(0, listen(tcpListener_, connectionCount));
    socklen_t addrLen = sizeof(addr);
    ASSERT_EQ(0, getsockname(tcpListener_, peer, &addrLen));

    auto sock = MakeRef<UrmaSocket>(tcpListener_);
    sock->create_type_ = SOCK_CREATE_TYPE_LISTEN;
    SocketPtr listener = RefConvert<UrmaSocket, Socket>(sock);
    ArraySet<Socket>::GetInstance().OverrideItem(tcpListener_, listener.Get());
    acceptor_.reset(new Acceptor(listener, new UrmaAcceptorOps(tcpListener_)));
    epoll_event event{};
    event.events = EPOLLIN | EPOLLET;
    event.data.u64 = 42;
    ASSERT_EQ(0, poll_->EpollCtl(EPOLL_CTL_ADD, tcpListener_, &event));

    for (int i = 0; i < connectionCount; ++i) {
        ASSERT_TRUE(QueuePeer(peer, addrLen));
    }
    ASSERT_EQ(1, poll_->EpollWait(&event, 1, 0));
    ASSERT_EQ(42U, event.data.u64);
    ASSERT_EQ(-1, acceptor_->Accept(listener, nullptr, nullptr));
    EXPECT_EQ(EAGAIN, errno);
    pollfd backlog{tcpListener_, POLLIN, 0};
    EXPECT_EQ(0, poll(&backlog, 1, 0));
    EXPECT_EQ(0, poll_->EpollWait(&event, 1, 0));
}

INSTANTIATE_TEST_SUITE_P(AsyncModes, UrmaAsyncAcceptDrainTest,
                         ::testing::Values(ConnMode::HALF_ASYNC, ConnMode::FULL_ASYNC));

/* Per-listener init: both Acceptors register independently without clobbering (was a process-level static once_flag) */
TEST_F(UrmaAcceptorWakeupTest, InitWakeupEvent_PerListener_BothAcceptorsRegistered)
{
    RegisterMapper(listenFdA_);
    RegisterMapper(listenFdB_);

    auto sockA = MakeRef<UrmaSocket>(listenFdA_);
    SocketPtr sockBaseA = RefConvert<UrmaSocket, Socket>(sockA);
    /* new/delete instead of stack objects: A must be destroyed explicitly first to verify B is unaffected */
    std::unique_ptr<Acceptor> accA(new Acceptor(sockBaseA, new UrmaAcceptorOps(listenFdA_)));

    EXPECT_TRUE(accA->InitWakeupEvent());
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accA->ubSocket_async_accept_info.wakeup_ready.load());

    /* Construct from listenFdB_ directly, keeping the factory invariants (fd is baked into derived state in ctor) */
    auto sockB = MakeRef<UrmaSocket>(listenFdB_);
    SocketPtr sockBaseB = RefConvert<UrmaSocket, Socket>(sockB);
    std::unique_ptr<Acceptor> accB(new Acceptor(sockBaseB, new UrmaAcceptorOps(listenFdB_)));

    /* Second listener inits successfully: exactly 2 entries (before the fix B never got an eventfd) */
    EXPECT_TRUE(accB->InitWakeupEvent());
    EXPECT_EQ(2, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accB->ubSocket_async_accept_info.wakeup_ready.load());
    EXPECT_EQ(listenFdB_, accB->wakeup_event_.listen_fd_);

    /* Repeated calls are idempotent, no duplicate entries */
    EXPECT_TRUE(accA->InitWakeupEvent());
    EXPECT_TRUE(accB->InitWakeupEvent());
    EXPECT_EQ(2, poll_->WakeupCallbackCount());

    /* Teardown chain: ~Acceptor -> wakeup_event_.CleanUp -> RemoveWakeupCallback, each entry reclaimed */
    accA.reset(); /* destroy A first to verify B is unaffected */
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accB->InitWakeupEvent()); /* B's wakeup chain still usable */
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
}

/* Init failure is retriable: returns false without setting ready while EventPoll is missing, succeeds on next attempt */
TEST_F(UrmaAcceptorWakeupTest, InitWakeupEvent_EventPollMissing_FailsThenRetries)
{
    RegisterMapper(listenFdA_);
    /* EventPoll not registered yet: Initialize succeeds but the registration finds no poll */
    ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, nullptr);
    {
        auto sock = MakeRef<UrmaSocket>(listenFdA_);
        sock->raw_socket_ = listenFdA_;
        SocketPtr sockBase = RefConvert<UrmaSocket, Socket>(sock);
        std::unique_ptr<Acceptor> acc(new Acceptor(sockBase, new UrmaAcceptorOps(listenFdA_)));
        EXPECT_FALSE(acc->InitWakeupEvent());
        EXPECT_FALSE(acc->ubSocket_async_accept_info.wakeup_ready.load());
        EXPECT_EQ(0, poll_->WakeupCallbackCount());
        /* acc destroyed here: CleanUp releases its internal eventfd */
    }

    /* Retry succeeds once EventPoll is in place, with exactly one entry */
    ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, poll_.Get());
    {
        auto sock = MakeRef<UrmaSocket>(listenFdA_);
        sock->raw_socket_ = listenFdA_;
        SocketPtr sockBase = RefConvert<UrmaSocket, Socket>(sock);
        std::unique_ptr<Acceptor> acc(new Acceptor(sockBase, new UrmaAcceptorOps(listenFdA_)));
        EXPECT_TRUE(acc->InitWakeupEvent());
        EXPECT_EQ(1, poll_->WakeupCallbackCount());
    }
}

/* ProcessUBConnection returns false on protocol failure: a closed fd must not be enqueued or returned */
TEST_F(UrmaAcceptorWakeupTest, ProcessUBConnection_ProtocolMismatch_ReturnsFalseAndClosesFd)
{
    /* UrmaAcceptorOps skips protocol checks in non-TFO mode; override ValidateProtocol to hit the mismatch branch deterministically */
    class ProtocolMismatchOps : public UrmaAcceptorOps {
    public:
        explicit ProtocolMismatchOps(int listenFd) : UrmaAcceptorOps(listenFd) {}
        int ValidateProtocol(int, uint64_t &, ssize_t &recvSize) override
        {
            recvSize = 1; /* positive return: protocol mismatch, caller closes and rejects */
            return 1;
        }
    };

    static int closed_fd = -1;
    closed_fd = -1;
    int fds[2] = {-1, -1};
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    if (LibcApi::close_ptr == nullptr) {
        (void)LibcApi::Load();
    }
    auto orig_close = LibcApi::close_ptr;
    LibcApi::close_ptr = [](int fd) {
        closed_fd = fd;
        return 0;
    };

    {
        auto sock = MakeRef<UrmaSocket>(listenFdA_);
        sock->raw_socket_ = listenFdA_;
        SocketPtr sockBase = RefConvert<UrmaSocket, Socket>(sock);
        std::unique_ptr<Acceptor> acc(new Acceptor(sockBase, new ProtocolMismatchOps(listenFdA_)));
        EXPECT_FALSE(acc->ProcessUBConnection(fds[0], "127.0.0.1"));
        EXPECT_EQ(fds[0], closed_fd); /* fd closed by ProcessUBConnection */
    }

    LibcApi::close_ptr = orig_close;
    (void)orig_close(fds[1]); /* fds[0] already consumed and closed */
}

/* ValidateProtocol recv failure returns -1: fd must not be treated as deliverable after skipping DoAccept */
TEST_F(UrmaAcceptorWakeupTest, ProcessUBConnection_ProtocolReadFailure_ReturnsFalseAndClosesFd)
{
    class ProtocolReadFailureOps : public UrmaAcceptorOps {
    public:
        explicit ProtocolReadFailureOps(int listenFd) : UrmaAcceptorOps(listenFd) {}
        int ValidateProtocol(int, uint64_t &, ssize_t &recvSize) override
        {
            recvSize = -1;
            return -1;
        }
    };

    static int closed_fd = -1;
    closed_fd = -1;
    int fds[2] = {-1, -1};
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    if (LibcApi::close_ptr == nullptr) {
        (void)LibcApi::Load();
    }
    auto orig_close = LibcApi::close_ptr;
    static int (*real_close)(int) = nullptr;
    real_close = orig_close;
    LibcApi::close_ptr = [](int fd) {
        closed_fd = fd;
        return real_close(fd);
    };

    {
        auto sock = MakeRef<UrmaSocket>(listenFdA_);
        sock->raw_socket_ = listenFdA_;
        SocketPtr sockBase = RefConvert<UrmaSocket, Socket>(sock);
        std::unique_ptr<Acceptor> acc(new Acceptor(sockBase, new ProtocolReadFailureOps(listenFdA_)));
        EXPECT_FALSE(acc->ProcessUBConnection(fds[0], "127.0.0.1"));
        EXPECT_EQ(fds[0], closed_fd);
    }

    LibcApi::close_ptr = orig_close;
    (void)orig_close(fds[1]);
}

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
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <vector>

#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_set.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_raw_socket.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_acceptor.h"
#include "core/ubsocket_socket_helper.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
constexpr int TEST_LISTEN_FD = 50;
constexpr int TEST_ACCEPT_FD = 100;
constexpr int TEST_READY_FD = 101;
constexpr int TEST_EVENT_FD = 9000;
/* >= FD_CAPACITY_HARD_LIMIT(1<<18) : accept 返回的 fd 超容量上限 */
constexpr int TEST_FD_OVER_LIMIT = (1 << 18) + 1;

/* ---- LibcApi _ptr 注入状态 ---- */
int g_acceptRet = TEST_ACCEPT_FD;
int g_acceptErrno = 0;
int g_acceptCalls = 0;
int g_eventfdRet = TEST_EVENT_FD;
int g_closeCalls = 0;
int g_lastClosedFd = -1;
int g_fcntlGetFlags = 0;
int g_setsockoptRet = 0;

/* ---- FakeCreate / TestAcceptorOps 状态(全局: 握手成功路径会释放 ops 对象) ---- */
ock::ubs::Result g_createRet = UBS_OK;
ock::ubs::Result g_prepareRet = UBS_OK;
ock::ubs::Result g_negotiateRet = UBS_OK;
ock::ubs::Result g_createResourceRet = UBS_OK;
bool g_isUbsConn = true;
int g_prepareCalls = 0;
int g_negotiateCalls = 0;
int g_createResourceCalls = 0;
int g_prepareFd = -1;
int g_connTypeFd = -1;
int g_connPeerFd = -1;

/* ---- DoVersionNegotiate recv/send 脚本 ---- */
struct RecvStep {
    bool fail;
    uint32_t value;
};
std::vector<RecvStep> g_recvPlan;
size_t g_recvStep = 0;
uint32_t g_lastSent32 = 0;

sockaddr_in g_acceptedAddr;

sockaddr_in MakeSockAddrV4()
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    return addr;
}

class AcceptorTestSocket : public SocketBase {
public:
    AcceptorTestSocket(int fd, SocketProtocol type) : SocketBase(fd, type) {}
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

/* 计数与返回值全部走全局: DoAccept 成功路径会经 ReleaseConnObjects 释放 ops 实例 */
class TestAcceptorOps : public AcceptorOps {
public:
    ock::ubs::Result PrepareConnect(int newFd) override
    {
        ++g_prepareCalls;
        g_prepareFd = newFd;
        g_connTypeFd = conn_info.type_fd;
        g_connPeerFd = conn_info.peer_fd;
        return g_prepareRet;
    }
    ock::ubs::Result Negotiate(SocketPtr) override
    {
        ++g_negotiateCalls;
        return g_negotiateRet;
    }
    ock::ubs::Result CreateSocketResources(SocketPtr) override
    {
        ++g_createResourceCalls;
        return g_createResourceRet;
    }
    void DestroySocketResources() override {}
};

int MockAccept(int, struct sockaddr *address, socklen_t *address_len)
{
    ++g_acceptCalls;
    errno = g_acceptErrno;
    if (g_acceptRet >= 0 && address != nullptr && address_len != nullptr) {
        *address = *reinterpret_cast<struct sockaddr *>(&g_acceptedAddr);
        *address_len = sizeof(g_acceptedAddr);
    }
    return g_acceptRet;
}

int MockEventfd(unsigned int, int)
{
    return g_eventfdRet;
}

int MockClose(int fd)
{
    ++g_closeCalls;
    g_lastClosedFd = fd;
    return 0;
}

int MockFcntlVariadic(int, int cmd, ...)
{
    if (cmd == F_GETFL) {
        return g_fcntlGetFlags;
    }
    return 0;
}

int MockSetSockOpt(int, int, int, const void *, socklen_t)
{
    return g_setsockoptRet;
}

/* 与生产 SocketBase::Create 对齐的 fake: TCP 分支复刻 RawSocket 创建, URMA 分支挂 Acceptor+TestAcceptorOps */
ock::ubs::Result FakeCreate(int fd, SocketProtocol t, SocketPtr &outSocket)
{
    if (g_createRet != UBS_OK) {
        return g_createRet;
    }
    auto rawSock = MakeRef<AcceptorTestSocket>(fd, t);
    if (rawSock == nullptr) {
        return UBS_MALLOC_FAILED;
    }
    if (t == SocketProtocol::TCP) {
        rawSock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    } else {
        auto sock = RefStaticCast<Socket>(rawSock);
        auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
        sockBase->acceptor_ = new Acceptor(sock, new TestAcceptorOps());
    }
    outSocket = RefStaticCast<Socket>(rawSock);
    return UBS_OK;
}

bool FakeIsUbsConnection(const int &)
{
    return g_isUbsConn;
}

ssize_t FakeRecvSocketData(int, const void *buf, size_t size, uint32_t)
{
    if (g_recvStep >= g_recvPlan.size()) {
        errno = ETIMEDOUT;
        return -1;
    }
    const RecvStep &step = g_recvPlan[g_recvStep++];
    if (step.fail) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (size == sizeof(uint32_t) && buf != nullptr) {
        *static_cast<uint32_t *>(const_cast<void *>(buf)) = step.value;
    }
    return static_cast<ssize_t>(size);
}

ssize_t FakeSendSocketData(int, const void *buf, size_t size, uint32_t)
{
    if (size == sizeof(uint32_t) && buf != nullptr) {
        g_lastSent32 = *static_cast<const uint32_t *>(buf);
    }
    return static_cast<ssize_t>(size);
}
} // namespace

class UbsocketSocketAcceptorTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        (void)LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        (void)LibcApi::Load();

        savedAccept_ = LibcApi::accept_ptr;
        savedEventfd_ = LibcApi::eventfd_ptr;
        savedClose_ = LibcApi::close_ptr;
        savedFcntl_ = LibcApi::fcntl_ptr;
        savedSetsockopt_ = LibcApi::setsockopt_ptr;

        LibcApi::accept_ptr = MockAccept;
        LibcApi::eventfd_ptr = MockEventfd;
        LibcApi::close_ptr = MockClose;
        LibcApi::fcntl_ptr = MockFcntlVariadic;
        LibcApi::setsockopt_ptr = MockSetSockOpt;

        savedConnMode_ = GlobalSetting::UBS_CONNECTS_MODE;
        GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;

        g_acceptRet = TEST_ACCEPT_FD;
        g_acceptErrno = 0;
        g_acceptCalls = 0;
        g_eventfdRet = TEST_EVENT_FD;
        g_closeCalls = 0;
        g_lastClosedFd = -1;
        g_fcntlGetFlags = 0;
        g_setsockoptRet = 0;
        g_createRet = UBS_OK;
        g_prepareRet = UBS_OK;
        g_negotiateRet = UBS_OK;
        g_createResourceRet = UBS_OK;
        g_isUbsConn = true;
        g_prepareCalls = 0;
        g_negotiateCalls = 0;
        g_createResourceCalls = 0;
        g_prepareFd = -1;
        g_connTypeFd = -1;
        g_connPeerFd = -1;
        g_recvPlan.clear();
        g_recvStep = 0;
        g_lastSent32 = 0;
        g_acceptedAddr = MakeSockAddrV4();

        MOCKER_CPP(&SocketBase::Create).stubs().will(invoke(FakeCreate));
        MOCKER_CPP(&SocketConnHelper::IsUbsConnection).stubs().will(invoke(FakeIsUbsConnection));
        MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(FakeRecvSocketData));
        MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(FakeSendSocketData));
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        LibcApi::accept_ptr = savedAccept_;
        LibcApi::eventfd_ptr = savedEventfd_;
        LibcApi::close_ptr = savedClose_;
        LibcApi::fcntl_ptr = savedFcntl_;
        LibcApi::setsockopt_ptr = savedSetsockopt_;
        GlobalSetting::UBS_CONNECTS_MODE = savedConnMode_;
        ArraySet<Socket>::GetInstance().ReleaseAll();
        errno = 0;
    }

    static SocketPtr MakeListenSock(int fd = TEST_LISTEN_FD)
    {
        auto raw = MakeRef<AcceptorTestSocket>(fd, SocketProtocol::URMA);
        return RefConvert<AcceptorTestSocket, Socket>(raw);
    }

    accept_api savedAccept_ = nullptr;
    eventfd_api savedEventfd_ = nullptr;
    close_api savedClose_ = nullptr;
    fcntl_api savedFcntl_ = nullptr;
    setsockopt_api savedSetsockopt_ = nullptr;
    ConnMode savedConnMode_ = ConnMode::FULL_ASYNC;
};

/* ======================== Accept 主流程 ======================== */

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_NonUbsConn_ReturnsRawTcpFd)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    struct sockaddr_in addr {};
    socklen_t len = sizeof(addr);
    g_isUbsConn = false;

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    EXPECT_EQ(1, g_acceptCalls);
    /* 非 UB 连接走 RawSocket 注册路径 */
    EXPECT_NE(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_AcceptFdOverCapacity_ClosesAndSetsEmfile)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_acceptRet = TEST_FD_OVER_LIMIT;
    struct sockaddr_in addr {};
    socklen_t len = sizeof(addr);

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EMFILE, error);
    EXPECT_EQ(1, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_AcceptEagain_ReturnsMinusOneKeepsErrno)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_acceptRet = -1;
    g_acceptErrno = EAGAIN;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, error);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_AcceptConnaborted_PreservesErrno)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_acceptRet = -1;
    g_acceptErrno = ECONNABORTED;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNABORTED, error);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_EstablishedState_ReturnsFdWithoutUbHandshake)
{
    auto sock = MakeListenSock();
    sock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    /* 已建立状态直接 SetRawSocket, 不进 UB 握手 */
    EXPECT_EQ(0, g_createResourceCalls);
    EXPECT_NE(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
}

TEST_F(UbsocketSocketAcceptorTest, Accept_FullAsyncMode_PopsReadyFdWithoutCallingAccept)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    const struct sockaddr pushed = *reinterpret_cast<struct sockaddr *>(&g_acceptedAddr);
    acceptor.ubSocket_async_accept_info.ready_queue.push(
        std::make_tuple(TEST_READY_FD, pushed, static_cast<socklen_t>(sizeof(sockaddr_in))));
    struct sockaddr_in addr {};
    socklen_t len = 0;

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    EXPECT_EQ(TEST_READY_FD, ret);
    EXPECT_EQ(0, g_acceptCalls);
    EXPECT_EQ(sizeof(sockaddr_in), len);
    /* 队列已空, 后续 accept 走正常路径 */
    const int ret2 = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret2);
    EXPECT_EQ(1, g_acceptCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_FullAsyncMode_NullAddress_PopsReadyFd)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    const struct sockaddr pushed = *reinterpret_cast<struct sockaddr *>(&g_acceptedAddr);
    acceptor.ubSocket_async_accept_info.ready_queue.push(
        std::make_tuple(TEST_READY_FD, pushed, static_cast<socklen_t>(sizeof(sockaddr_in))));

    EXPECT_EQ(TEST_READY_FD, acceptor.Accept(sock, nullptr, nullptr));
    EXPECT_EQ(0, g_acceptCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_FullAsyncMode_WakeupInitFails_FallsBackToSyncHandshake)
{
    /* listen fd 未注册在任何 epoll 上: InitWakeupEvent 失败, 回退同步握手 */
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    struct sockaddr_in addr {};
    socklen_t len = 0;

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    /* 回退路径完成完整 UB 握手 */
    EXPECT_EQ(1, g_createResourceCalls);
    /* Accept 循环把 AcceptOne 收集的对端地址拷回调用方 */
    EXPECT_EQ(sizeof(sockaddr_in), len);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_FullAsyncMode_WakeupInitFails_HandshakeFail_Econnreset)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_negotiateRet = UBS_ERROR;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNRESET, error);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_HalfAsyncMode_WakeupInitFails_FallsBackToSyncHandshake)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::HALF_ASYNC;
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    EXPECT_EQ(1, g_createResourceCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_NonUbsConn_SetRawSocketFails_ClosesAndReturnsMinusOne)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_isUbsConn = false;
    g_createRet = UBS_MALLOC_FAILED;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(1, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_SetTcpNoDelayFail_WarnsAndProceeds)
{
    auto sock = MakeListenSock();
    sock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_setsockoptRet = -1;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_EstablishedStateSetRawSocketFails_ClosesFd)
{
    auto sock = MakeListenSock();
    sock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_createRet = UBS_MALLOC_FAILED;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(1, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, SetAcceptorOps_ReplacesOpsAndGetterReturnsNewOps)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    auto otherOps = MakeRef<TestAcceptorOps>();

    acceptor.SetAcceptorOps(RefConvert<TestAcceptorOps, AcceptorOps>(otherOps));
    EXPECT_EQ(otherOps.Get(), acceptor.GetAcceptorOps().Get());
}

TEST_F(UbsocketSocketAcceptorTest, Listen_ReturnsZeroWithoutError)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());

    EXPECT_EQ(0, acceptor.Listen(128));
}

TEST_F(UbsocketSocketAcceptorTest, AcceptorDtor_ClosesUndeliveredPendingFds)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    {
        Acceptor acceptor(sock, ops.Get());
        const struct sockaddr pushed = *reinterpret_cast<struct sockaddr *>(&g_acceptedAddr);
        acceptor.ubSocket_async_accept_info.ready_queue.push(
            std::make_tuple(TEST_READY_FD, pushed, static_cast<socklen_t>(sizeof(sockaddr_in))));
    }
    /* 析构时 ready_queue 中未投递的 fd 走 ubsocket_close 语义关闭 */
    EXPECT_EQ(TEST_READY_FD, g_lastClosedFd);
}

/* ======================== DoAccept 握手各阶段 ======================== */

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_UbHandshakeSuccess_RunsAllPhasesAndRegistersSocket)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    struct sockaddr_in addr {};
    socklen_t len = sizeof(addr);

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    EXPECT_EQ(1, g_prepareCalls);
    EXPECT_EQ(1, g_negotiateCalls);
    EXPECT_EQ(1, g_createResourceCalls);
    EXPECT_EQ(TEST_ACCEPT_FD, g_prepareFd);
    /* acceptor 侧 conn_info: type_fd=0, peer_fd 为新连接 fd */
    EXPECT_EQ(0, g_connTypeFd);
    EXPECT_EQ(TEST_ACCEPT_FD, g_connPeerFd);
    EXPECT_NE(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
    EXPECT_EQ(0, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_EventfdCreateFailed_ClosesNewFdAndReportsReset)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_eventfdRet = -1;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNRESET, error);
    EXPECT_EQ(0, g_prepareCalls);
    /* 仅关闭 new_fd, event_fd 创建失败不触发 close(event_fd) */
    EXPECT_EQ(1, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_SocketCreateFailed_ClosesEventFdAndNewFd)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_createRet = UBS_MALLOC_FAILED;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNRESET, error);
    EXPECT_EQ(0, g_prepareCalls);
    EXPECT_EQ(2, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_PrepareConnectFails_SkipsLaterPhasesAndCloses)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_prepareRet = UBS_ERROR;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(1, g_prepareCalls);
    EXPECT_EQ(0, g_negotiateCalls);
    EXPECT_EQ(0, g_createResourceCalls);
    EXPECT_EQ(2, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_NegotiateFailsNonDegradable_UnregistersAndCloses)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_negotiateRet = UBS_ERROR;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(1, g_negotiateCalls);
    EXPECT_EQ(0, g_createResourceCalls);
    /* 非 degradable: 注销 ArraySet 并关闭 event_fd + new_fd */
    EXPECT_EQ(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
    EXPECT_EQ(2, g_closeCalls);
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_NegotiateFailsDegradable_DegradesToRawTcp)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_negotiateRet = UBS_ERROR | UBS_DEGRADABLE_MASK;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    EXPECT_EQ(1, g_negotiateCalls);
    /* degradable 降级为 TCP: 不关闭 fd, 降级 socket 注册进 ArraySet */
    EXPECT_EQ(0, g_closeCalls);
    EXPECT_NE(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_CreateResourcesFailDegradable_DegradesToRawTcp)
{
    auto sock = MakeListenSock();
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    g_createResourceRet = UBS_ERROR | UBS_DEGRADABLE_MASK;

    const int ret = acceptor.Accept(sock, nullptr, nullptr);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    EXPECT_EQ(1, g_createResourceCalls);
    EXPECT_EQ(0, g_closeCalls);
    EXPECT_NE(nullptr, ArraySet<Socket>::GetInstance().GetItem(TEST_ACCEPT_FD).Get());
}

TEST_F(UbsocketSocketAcceptorTest, Accept_SyncMode_ExistingArraySetSocket_UpdatesPeerConnInfo)
{
    auto sock = MakeListenSock();
    sock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestAcceptorOps>();
    Acceptor acceptor(sock, ops.Get());
    /* 预注册一个带 acceptor_ 的 URMA socket, 验证 conn_info 回填 */
    auto existed = MakeRef<AcceptorTestSocket>(TEST_ACCEPT_FD, SocketProtocol::URMA);
    auto existedSock = RefConvert<AcceptorTestSocket, Socket>(existed);
    auto existedBase = RefStaticCastToRaw<SocketBase>(existedSock);
    existedBase->acceptor_ = new Acceptor(existedSock, ops.Get());
    (void)ArraySet<Socket>::GetInstance().OverrideItem(TEST_ACCEPT_FD, existedSock.Get());
    struct sockaddr_in addr {};
    socklen_t len = sizeof(addr);

    const int ret = acceptor.Accept(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
    EXPECT_EQ(TEST_ACCEPT_FD, ret);
    /* conn_info 直接回填到已注册 socket 的 acceptor_ops_ 上 */
    EXPECT_EQ(TEST_ACCEPT_FD, ops->conn_info.peer_fd);
    EXPECT_EQ(std::string("127.0.0.1"), ops->conn_info.peer_ip);
    /* established 状态握手被跳过 */
    EXPECT_EQ(0, g_createResourceCalls);
}

/* ======================== DoVersionNegotiate ======================== */

TEST_F(UbsocketSocketAcceptorTest, DoVersionNegotiate_RecvVersionFailed_ReturnsTcpExchange)
{
    TestAcceptorOps ops;
    g_recvPlan = {{true, 0U}};
    uint32_t negotiated = 0;
    uint32_t peer = 0;

    const ock::ubs::Result ret = ops.DoVersionNegotiate(TEST_ACCEPT_FD, negotiated, peer);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    EXPECT_EQ(1U, g_recvStep);
}

TEST_F(UbsocketSocketAcceptorTest, DoVersionNegotiate_MajorMismatch_SendsLocalVersionAndDiscardsBody)
{
    TestAcceptorOps ops;
    UBSVersion mismatchVer;
    mismatchVer.major = UBS_PROTOCOL_VERSION.major + 1;
    mismatchVer.minor = 0;
    mismatchVer.patch = 0;
    g_recvPlan = {{false, mismatchVer.GetWhole()}, {false, 0U}, {false, 0U}};
    uint32_t negotiated = 0;
    uint32_t peer = 0;

    const ock::ubs::Result ret = ops.DoVersionNegotiate(TEST_ACCEPT_FD, negotiated, peer);
    EXPECT_EQ(UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK, ret);
    /* 通知对端降级: 发送本地版本号 */
    EXPECT_EQ(UBS_PROTOCOL_VERSION.GetWhole(), g_lastSent32);
    /* mismatch 时 negotiated 未写入, 保持默认 UINT32_MAX */
    EXPECT_EQ(UINT32_MAX, negotiated);
    EXPECT_EQ(mismatchVer.GetWhole(), peer);
    EXPECT_EQ(3U, g_recvStep);
}

TEST_F(UbsocketSocketAcceptorTest, DoVersionNegotiate_CompatibleVersion_ReturnsOk)
{
    TestAcceptorOps ops;
    g_recvPlan = {{false, UBS_PROTOCOL_VERSION.GetWhole()}};
    uint32_t negotiated = 0;
    uint32_t peer = 0;

    const ock::ubs::Result ret = ops.DoVersionNegotiate(TEST_ACCEPT_FD, negotiated, peer);
    EXPECT_EQ(UBS_OK, ret);
    EXPECT_EQ(UBS_PROTOCOL_VERSION.GetWhole(), negotiated);
    EXPECT_EQ(UBS_PROTOCOL_VERSION.GetWhole(), peer);
    EXPECT_EQ(1U, g_recvStep);
}

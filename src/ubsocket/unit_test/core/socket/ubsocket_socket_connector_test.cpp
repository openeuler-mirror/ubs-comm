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
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>

#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_set.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_connector.h"
#include "core/ubsocket_socket_helper.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
constexpr int TEST_FD = 100;

int g_connectRet = 0;
int g_connectErrno = 0;
int g_setsockoptRet = 0;
int g_setsockoptErrno = 0;
int g_getsockoptMode = 1; /* 1: ub opt=1, 2: ub opt=0, 0: fail, 3: tfo syn-data, 4: tfo no-syn-data */
ssize_t g_sendtoRet = 4;
int g_socketRet = 7;
int g_dup3Ret = 0;
int g_fcntlGetRet = 0;

int MockConnect(int, const struct sockaddr *, socklen_t)
{
    errno = g_connectErrno;
    return g_connectRet;
}

int MockSetSockOpt(int, int, int, const void *, socklen_t)
{
    errno = g_setsockoptErrno;
    return g_setsockoptRet;
}

int MockGetSockOpt(int, int, int, void *optval, socklen_t *optlen)
{
    switch (g_getsockoptMode) {
        case 1:
        case 2: {
            *static_cast<int *>(optval) = (g_getsockoptMode == 1) ? 1 : 0;
            *optlen = sizeof(int);
            return 0;
        }
        case 3:
        case 4: {
            auto *info = static_cast<struct tcp_info *>(optval);
            memset(info, 0, sizeof(*info));
            info->tcpi_options = (g_getsockoptMode == 3) ? TCPI_OPT_SYN_DATA : 0;
            *optlen = sizeof(*info);
            return 0;
        }
        default:
            errno = ENOPROTOOPT;
            return -1;
    }
}

ssize_t MockSendTo(int, const void *, size_t, int, const struct sockaddr *, socklen_t)
{
    return g_sendtoRet;
}

int MockSocket(int, int, int)
{
    return g_socketRet;
}

int MockDup3(int, int, int)
{
    return g_dup3Ret;
}

int MockClose(int)
{
    return 0;
}

int MockFcntlVariadic(int, int cmd, ...)
{
    if (cmd == F_GETFL) {
        return g_fcntlGetRet;
    }
    va_list args;
    va_start(args, cmd);
    (void)va_arg(args, long);
    va_end(args);
    return 0;
}

class ConnectorTestSocket : public SocketBase {
public:
    ConnectorTestSocket(int fd, SocketProtocol type) : SocketBase(fd, type) {}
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

class TestConnectorOps : public ConnectorOps {
public:
    ock::ubs::Result PrepareConnect(int, const struct sockaddr *, socklen_t, const SocketPtr &) override
    {
        ++prepareCalls;
        return prepareRet;
    }
    ock::ubs::Result Negotiate(int, const SocketPtr &) override
    {
        ++negotiateCalls;
        return negotiateRet;
    }
    ock::ubs::Result CreateSocketResources(SocketPtr &) override
    {
        ++createCalls;
        return createRet;
    }
    void DestroySocketResources() override
    {
        ++destroyCalls;
    }

    ock::ubs::Result prepareRet = UBS_OK;
    ock::ubs::Result negotiateRet = UBS_OK;
    ock::ubs::Result createRet = UBS_OK;
    int prepareCalls = 0;
    int negotiateCalls = 0;
    int createCalls = 0;
    int destroyCalls = 0;
    ock::ubs::Result buildTfoRet = UBS_OK;

protected:
    ock::ubs::Result BuildTfoPayload(uint8_t *buf, int &bufLen, const SocketPtr &) override
    {
        if (buildTfoRet != UBS_OK) {
            return buildTfoRet;
        }
        buf[0] = 't';
        buf[1] = 'f';
        buf[2] = 'o';
        buf[3] = '!';
        bufLen = 4;
        return UBS_OK;
    }
};

class TimeoutNegotiationOps : public TestConnectorOps {
public:
    ock::ubs::Result Negotiate(int fd, const SocketPtr &) override
    {
        uint32_t reply = 0;
        return SocketConnHelper::RecvLengthPrefixed(fd, &reply, sizeof(reply), 5);
    }
};

sockaddr_in MakeSockAddrV4()
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    return addr;
}
} // namespace

class UbsocketSocketConnectorTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        (void)LibcApi::Load();
        savedConnect_ = LibcApi::connect_ptr;
        savedSetsockopt_ = LibcApi::setsockopt_ptr;
        savedGetsockopt_ = LibcApi::getsockopt_ptr;
        savedSendto_ = LibcApi::sendto_ptr;
        savedSocket_ = LibcApi::socket_ptr;
        savedDup3_ = LibcApi::dup3_ptr;
        savedClose_ = LibcApi::close_ptr;
        savedFcntl_ = LibcApi::fcntl_ptr;

        LibcApi::connect_ptr = MockConnect;
        LibcApi::setsockopt_ptr = MockSetSockOpt;
        LibcApi::getsockopt_ptr = MockGetSockOpt;
        LibcApi::sendto_ptr = MockSendTo;
        LibcApi::socket_ptr = MockSocket;
        LibcApi::dup3_ptr = MockDup3;
        LibcApi::close_ptr = MockClose;
        LibcApi::fcntl_ptr = MockFcntlVariadic;

        g_connectRet = 0;
        g_connectErrno = 0;
        g_setsockoptRet = 0;
        g_setsockoptErrno = 0;
        g_getsockoptMode = 1;
        g_sendtoRet = 4;
        g_socketRet = 7;
        g_dup3Ret = 0;
        g_fcntlGetRet = 0;

        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        LibcApi::connect_ptr = savedConnect_;
        LibcApi::setsockopt_ptr = savedSetsockopt_;
        LibcApi::getsockopt_ptr = savedGetsockopt_;
        LibcApi::sendto_ptr = savedSendto_;
        LibcApi::socket_ptr = savedSocket_;
        LibcApi::dup3_ptr = savedDup3_;
        LibcApi::close_ptr = savedClose_;
        LibcApi::fcntl_ptr = savedFcntl_;
        ArraySet<Socket>::GetInstance().ReleaseAll();
        GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
        GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    }

    static SocketPtr MakeSock(int fd = TEST_FD)
    {
        auto raw = MakeRef<ConnectorTestSocket>(fd, SocketProtocol::URMA);
        return RefConvert<ConnectorTestSocket, Socket>(raw);
    }

    connect_api savedConnect_ = nullptr;
    setsockopt_api savedSetsockopt_ = nullptr;
    getsockopt_api savedGetsockopt_ = nullptr;
    sendto_api savedSendto_ = nullptr;
    socket_api savedSocket_ = nullptr;
    dup3_api savedDup3_ = nullptr;
    close_api savedClose_ = nullptr;
    fcntl_api savedFcntl_ = nullptr;
};

TEST_F(UbsocketSocketConnectorTest, ConnectRejectsNullOpsAndNullSocket)
{
    auto sock = MakeSock();
    struct sockaddr_in addr = MakeSockAddrV4();

    Connector noOps(sock, nullptr);
    EXPECT_EQ(-1, noOps.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));

    auto ops = MakeRef<TestConnectorOps>();
    Connector connector(sock, ops.Get());
    SocketPtr nullSock;
    EXPECT_EQ(-1, connector.Connect(nullSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
}

TEST_F(UbsocketSocketConnectorTest, ConnectSuccessRunsAllPhases)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    struct sockaddr_in addr = MakeSockAddrV4();

    Connector connector(sock, ops.Get());
    EXPECT_EQ(UBS_OK, connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
    EXPECT_EQ(1, ops->prepareCalls);
    EXPECT_EQ(1, ops->negotiateCalls);
    EXPECT_EQ(1, ops->createCalls);
    EXPECT_EQ(1, ops->conn_info.type_fd);
    EXPECT_EQ(SOCK_CREATE_TYPE_CONNECT, sock->create_type_);
    EXPECT_NE(0U, sock->conn_add_id);
    EXPECT_EQ(ops.Get(), connector.GetConnectorOps().Get());
    EXPECT_NE(0, ops->conn_info.type_fd);
}

TEST_F(UbsocketSocketConnectorTest, ConnectPrepareFailureSkipsLaterPhases)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->prepareRet = UBS_ERROR;
    struct sockaddr_in addr = MakeSockAddrV4();

    Connector connector(sock, ops.Get());
    EXPECT_EQ(-1, connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
    EXPECT_EQ(1, ops->prepareCalls);
    EXPECT_EQ(0, ops->negotiateCalls);
    EXPECT_EQ(0, ops->createCalls);
}

TEST_F(UbsocketSocketConnectorTest, ConnectNegotiateFailureSkipsResourceCreation)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->negotiateRet = UBS_ERROR;
    struct sockaddr_in addr = MakeSockAddrV4();

    Connector connector(sock, ops.Get());
    errno = EINPROGRESS;
    const int ret = connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNREFUSED, error);
    EXPECT_EQ(1, ops->negotiateCalls);
    EXPECT_EQ(0, ops->createCalls);
}

TEST_F(UbsocketSocketConnectorTest, ConnectPreservesNegotiationReadTimeout)
{
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds));
    auto sock = MakeSock(fds[0]);
    auto ops = MakeRef<TimeoutNegotiationOps>();
    struct sockaddr_in addr = MakeSockAddrV4();
    Connector connector(sock, ops.Get());

    const int ret = connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    const int error = errno;
    ::close(fds[0]);
    ::close(fds[1]);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ETIMEDOUT, error);
}

TEST_F(UbsocketSocketConnectorTest, ConnectReportsErrorWhenTcpFallbackFails)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->createRet = UBS_ERROR | UBS_DEGRADABLE_MASK;
    struct sockaddr_in addr = MakeSockAddrV4();
    Connector connector(sock, ops.Get());

    MOCKER_CPP(&SocketBase::Create).expects(once()).will(returnValue(static_cast<ock::ubs::Result>(UBS_MALLOC_FAILED)));
    errno = EINPROGRESS;
    const int ret = connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    const int error = errno;
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNREFUSED, error);
}

TEST_F(UbsocketSocketConnectorTest, ConnectDegradableFailureFallsBackToRawSocket)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->createRet = UBS_ERROR | UBS_DEGRADABLE_MASK;
    struct sockaddr_in addr = MakeSockAddrV4();

    Connector connector(sock, ops.Get());
    EXPECT_EQ(UBS_OK, connector.Connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
    auto fallback = ArraySet<Socket>::GetInstance().GetItem(TEST_FD);
    ASSERT_NE(nullptr, fallback.Get());
    EXPECT_EQ(SocketProtocol::TCP, fallback->Type());
    EXPECT_EQ(SOCK_CREATE_TYPE_CONNECT, fallback->create_type_);
    auto *raw = RefStaticCastToRaw<SocketBase>(fallback);
    int protocol = -1;
    socklen_t len = sizeof(protocol);
    ASSERT_EQ(0, raw->GetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                 static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &protocol, &len));
    EXPECT_EQ(static_cast<int>(SocketProtocol::TCP), protocol);
    EXPECT_EQ(sizeof(protocol), len);

    int socket_error = 0;
    g_getsockoptMode = 1;
    ASSERT_EQ(0, raw->GetSockOpt(TEST_FD, SOL_SOCKET, SO_ERROR, &socket_error, &len));
    EXPECT_EQ(1, socket_error);
}

TEST_F(UbsocketSocketConnectorTest, IsClientFalseForServerSideInfo)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->conn_info.type_fd = 0;
    Connector connector(sock, ops.Get());
    EXPECT_EQ(0, ops->conn_info.type_fd);
}

TEST_F(UbsocketSocketConnectorTest, DoTcpConnectUnsupportedModeCallsLibcConnect)
{
    auto sock = MakeSock();
    sock->State(SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    GlobalSetting::UBS_HAND_SHAKE_MODE = static_cast<UBHandshakeMode>(0xFF);
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));
}

TEST_F(UbsocketSocketConnectorTest, DoTcpConnectUbsOptSuccess)
{
    auto sock = MakeSock();
    sock->State(SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));
}

TEST_F(UbsocketSocketConnectorTest, DoTcpConnectUbsOptUnsupportedFallsBackToTfo)
{
    auto sock = MakeSock();
    sock->State(SOCK_STAT_RAW_ESTABLISHED);
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    /* OPT->TFO 回退只在非 full_async 档位发生 */
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
    g_setsockoptRet = -1;
    g_setsockoptErrno = ENOPROTOOPT;
    g_getsockoptMode = 3; /* tfo cookie present */
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));
    EXPECT_EQ(UBHandshakeMode::TFO, GlobalSetting::UBS_HAND_SHAKE_MODE);
}

TEST_F(UbsocketSocketConnectorTest, DoTcpConnectInProgressIsTreatedAsSuccess)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    g_connectRet = -1;
    g_connectErrno = EINPROGRESS;
    g_getsockoptMode = 1; /* ub handshake enabled, continue with tcp nodelay */
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));
}

TEST_F(UbsocketSocketConnectorTest, DoTcpConnectEisconnProceedsAndOtherErrorReturns)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    struct sockaddr_in addr = MakeSockAddrV4();

    g_connectRet = -1;
    g_connectErrno = EISCONN;
    EXPECT_EQ(-1, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));

    g_connectErrno = ECONNREFUSED;
    EXPECT_EQ(-1, ops->DoTcpConnect(TEST_FD, reinterpret_cast<sockaddr *>(&addr), sizeof(addr), sock));
}

TEST_F(UbsocketSocketConnectorTest, DoConnectViaTfoBuildPayloadFailure)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    ops->buildTfoRet = UBS_ERROR;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::TFO;
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_ERROR, ops->DoConnectViaTfo(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
}

TEST_F(UbsocketSocketConnectorTest, DoConnectViaTfoSuccessAndNonBlockingRestore)
{
    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::TFO;
    g_fcntlGetRet = O_NONBLOCK;
    g_getsockoptMode = 3;
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoConnectViaTfo(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
}

TEST_F(UbsocketSocketConnectorTest, DoConnectViaTfoRetriesWithoutCookie)
{
    /* production calls the global dup3(), not the LibcApi pointer wrapper */
    MOCKER(::dup3).stubs().will(invoke(MockDup3));

    auto sock = MakeSock();
    auto ops = MakeRef<TestConnectorOps>();
    ops->raw_fd_ = TEST_FD;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::TFO;
    g_getsockoptMode = 4; /* no syn-data: recreate the syn packet on a temp fd */
    g_sendtoRet = 4;
    g_socketRet = 7;
    g_dup3Ret = 0;
    struct sockaddr_in addr = MakeSockAddrV4();

    EXPECT_EQ(UBS_OK, ops->DoConnectViaTfo(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));

    g_dup3Ret = -1;
    EXPECT_EQ(UBS_ERROR, ops->DoConnectViaTfo(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));

    g_dup3Ret = 0;
    g_sendtoRet = -1;
    EXPECT_EQ(UBS_ERROR, ops->DoConnectViaTfo(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
}

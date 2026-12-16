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
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <mockcpp/mockcpp.hpp>

#include <cerrno>
#include <cstring>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_raw_socket.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_connector.h"
#include "core/ubsocket_socket_helper.h"
#include "ubsocket_sock.h"

using namespace ock::ubs;

namespace {
static const int TEST_FD = 100;

static int QueryProtocol(int fd, void *value, socklen_t *len)
{
    return UB_API_WRAP(getsockopt)(fd, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), value, len);
}

static int g_closeCallCount = 0;

static int MockCloseSuccess(int fd)
{
    (void)fd;
    ++g_closeCallCount;
    return 0;
}

/* fcntl 是 variadic，mockcpp 无法 mock，只能 _ptr 替换。返回"阻塞"标志（无 O_NONBLOCK），
 * 使 connect 的 nonblocking 判定为 false（async 分支被 ClientAsyncConnectEnabled 短路，此处仅防真实 libc 污染 errno） */
static int MockFcntlBlocking(int fd, int cmd, ...)
{
    (void)fd;
    (void)cmd;
    return 0;
}

/* SocketBase 抽象类双实现：仅覆盖被测 POSIX 出口调用的虚函数 */
class TestSocket : public SocketBase {
public:
    TestSocket(int fd, SocketProtocol type) : SocketBase(fd, type) {}

    ock::ubs::Result Initialize() noexcept override
    {
        return UBS_OK;
    }
    void UnInitialize() noexcept override {}
    bool IsBindRemote() override
    {
        return false;
    }
    bool FdDuplicated() const noexcept override
    {
        return fd_duplicated;
    }
    bool fd_duplicated = false;

    /* connect 出口：返回可配置 Result；失败时按 connect_errno 模拟"内层已设置 errno"
     * （0 = 内层未设置，由出口层兜底 EIO） */
    ock::ubs::Result connect_result = UBS_OK;
    int connect_errno = 0;
    int Connect(SocketPtr &, const struct sockaddr *, socklen_t) override
    {
        if (connect_result != UBS_OK && connect_errno != 0) {
            errno = connect_errno;
        }
        return static_cast<int>(connect_result);
    }

    /* accept 出口：返回可配置 int */
    int accept_ret = -1;
    int accept_errno = 0;
    int Accept(const SocketPtr &, struct sockaddr *, socklen_t *) override
    {
        if (accept_errno != 0) {
            errno = accept_errno;
        }
        return accept_ret;
    }
};

/* 记录握手相关 syscall 的调用次数 */
static int g_handshakeOptSetsockoptCalls = 0;
static int g_connectCalls = 0;

/* TCP_UB_SOCKET_HANDSHAKE 返回 ENOPROTOOPT（内核不支持），其余 sockopt 成功 */
static int MockSetsockoptHandshakeUnsupported(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
    (void)fd;
    (void)optval;
    (void)optlen;
    if (level == IPPROTO_TCP && optname == TCP_UB_SOCKET_HANDSHAKE) {
        ++g_handshakeOptSetsockoptCalls;
        errno = ENOPROTOOPT;
        return -1;
    }
    return 0;
}

static int MockConnectSuccess(int fd, const struct sockaddr *address, socklen_t address_len)
{
    (void)fd;
    (void)address;
    (void)address_len;
    ++g_connectCalls;
    return 0;
}

static int MockListenSuccess(int fd, int backlog)
{
    (void)fd;
    (void)backlog;
    return 0;
}

/* 非托管 fd 透传验证：记录 LibcApi 对应接口被调用次数，返回可区分的成功值 */
static int g_acceptCalls = 0;
static int g_readvCalls = 0;
static int g_writevCalls = 0;
static int g_getsockoptCalls = 0;
static int g_listenCalls = 0;

static int MockAcceptSuccess(int socket, struct sockaddr *address, socklen_t *address_len)
{
    (void)socket;
    (void)address;
    (void)address_len;
    ++g_acceptCalls;
    return TEST_FD + 1;
}

static int MockListenCount(int fd, int backlog)
{
    (void)fd;
    (void)backlog;
    ++g_listenCalls;
    return 0;
}

static ssize_t MockReadvSuccess(int fildes, const struct iovec *iov, int iovcnt)
{
    (void)fildes;
    (void)iov;
    (void)iovcnt;
    ++g_readvCalls;
    return 1;
}

static ssize_t MockWritevSuccess(int fildes, const struct iovec *iov, int iovcnt)
{
    (void)fildes;
    (void)iov;
    (void)iovcnt;
    ++g_writevCalls;
    return 1;
}

static int MockGetsockoptSuccess(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    (void)fd;
    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    ++g_getsockoptCalls;
    return 0;
}

/* getpeername 无快照时的 libc 回退：记录调用并模拟内核 ENOTCONN */
static int g_peerNameFallbackCalls = 0;
static int MockGetpeernameEnotconn(int, struct sockaddr *, socklen_t *)
{
    ++g_peerNameFallbackCalls;
    errno = ENOTCONN;
    return -1;
}

/* 拦截层透传探针：未托管 fd 必须原样交给 libc，且第三参数（variadic）要被完整转发 */
static int g_socknamePassthroughCalls = 0;
static int MockGetsocknamePassthrough(int, struct sockaddr *, socklen_t *)
{
    ++g_socknamePassthroughCalls;
    return 0;
}

static int g_peerNamePassthroughCalls = 0;
static int MockGetpeernamePassthrough(int, struct sockaddr *, socklen_t *)
{
    ++g_peerNamePassthroughCalls;
    return 0;
}

/* setsockopt 影子应答探针：URMA+dup3 的 TCP 四项不应打到内核，这里记「被调用次数」 */
static int g_shadowSetsockoptCalls = 0;
static int MockSetsockoptCount(int, int, int, const void *, socklen_t)
{
    ++g_shadowSetsockoptCalls;
    return 0;
}

/* ConnectorOps 派生实现：暴露受保护的 DoConnectViaHandshakeOpt 供 UT 直接驱动 */
class TestConnectorOps : public ConnectorOps {
public:
    explicit TestConnectorOps(int fd)
    {
        raw_fd_ = fd;
    }

    ock::ubs::Result PrepareConnect(int, const struct sockaddr *, socklen_t, const SocketPtr &) override
    {
        return UBS_OK;
    }
    ock::ubs::Result Negotiate(int, const SocketPtr &) override
    {
        return UBS_OK;
    }
    ock::ubs::Result CreateSocketResources(SocketPtr &) override
    {
        return UBS_OK;
    }
    void DestroySocketResources() override {}

    ock::ubs::Result CallDoConnectViaHandshakeOpt(const SocketPtr &sock, const struct sockaddr *address,
                                                  socklen_t address_len)
    {
        return DoConnectViaHandshakeOpt(sock, address, address_len);
    }
};
static ssize_t MockSendSuccess(int, const void *, size_t, int)
{
    return 5;
}

static ssize_t MockRecvSuccess(int, void *, size_t, int)
{
    return 7;
}

static ssize_t MockReadSuccess(int, void *, size_t)
{
    return 9;
}

static ssize_t MockWriteSuccess(int, const void *, size_t)
{
    return 11;
}

static ssize_t MockSendtoSuccess(int, const void *, size_t, int, const struct sockaddr *, socklen_t)
{
    return 13;
}

static ssize_t MockRecvfromSuccess(int, void *, size_t, int, struct sockaddr *, socklen_t *)
{
    return 15;
}

static ssize_t MockSendmsgSuccess(int, const struct msghdr *, int)
{
    return 5;
}

static ssize_t MockRecvmsgSuccess(int, struct msghdr *, int)
{
    return 7;
}
} // namespace

/* 受管模式 I/O 出口专用双实现: Send/Recv/ReadV/WriteV 返回固定值, 不依赖 comm ops */
class IoTestSocket : public TestSocket {
public:
    IoTestSocket(int fd, SocketProtocol type) : TestSocket(fd, type) {}

    ssize_t Send(const SocketPtr &, const void *, size_t, int) override
    {
        return 128;
    }
    ssize_t Recv(const SocketPtr &, void *buf, size_t, int) override
    {
        if (buf != nullptr) {
            static_cast<char *>(buf)[0] = 'R';
        }
        return 64;
    }
    ssize_t ReadV(const SocketPtr &, const struct iovec *, int) override
    {
        return 32;
    }
    ssize_t WriteV(const SocketPtr &, const struct iovec *, int) override
    {
        return 48;
    }
};

class UbsocketSockPosixTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_closeCallCount = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_NATIVE_TCP_MODE = false;
        /* UT 不经过 ubsocket_init, 但 socket/close/connect 等守卫含 !UBS_INITED 透传; 置 true 覆盖受管路径 */
        GlobalSetting::UBS_INITED = true;
        GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
        /* 同步建链：绕过 async 分支（其内部依赖 LibcApi::fcntl，variadic 不可 mock） */
        GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
        LockRegistry::RegisterDefaultOps();
        ASSERT_EQ(0, ArraySet<Socket>::GetInstance().Init());
        ASSERT_EQ(UBS_OK, LibcApi::Load());
        saved_close_ptr_ = LibcApi::close_ptr;
        saved_fcntl_ptr_ = LibcApi::fcntl_ptr;
        LibcApi::close_ptr = MockCloseSuccess;
        LibcApi::fcntl_ptr = MockFcntlBlocking;
        /* 保存真实入口：LibcApi::Load() 在 LOADED=true 时是空操作，TearDown 必须显式还原 */
        saved_setsockopt_ptr_ = LibcApi::setsockopt_ptr;
        saved_getsockopt_ptr_ = LibcApi::getsockopt_ptr;
        saved_connect_ptr_ = LibcApi::connect_ptr;
        saved_listen_ptr_ = LibcApi::listen_ptr;
        saved_accept_ptr_ = LibcApi::accept_ptr;
        saved_readv_ptr_ = LibcApi::readv_ptr;
        saved_writev_ptr_ = LibcApi::writev_ptr;
        saved_getsockname_ptr_ = LibcApi::getsockname_ptr;
        saved_getpeername_ptr_ = LibcApi::getpeername_ptr;
        saved_send_ptr_ = LibcApi::send_ptr;
        saved_recv_ptr_ = LibcApi::recv_ptr;
        saved_read_ptr_ = LibcApi::read_ptr;
        saved_write_ptr_ = LibcApi::write_ptr;
        saved_sendto_ptr_ = LibcApi::sendto_ptr;
        saved_recvfrom_ptr_ = LibcApi::recvfrom_ptr;
    }

    void TearDown() override
    {
        errno = 0;
        GlobalSetting::UBS_NATIVE_TCP_MODE = savedNativeMode;
        GlobalSetting::UBS_DIRECT_IO_ENABLE = savedDirectIo;
        GlobalSetting::UBS_INITED = savedInited;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        LibcApi::close_ptr = saved_close_ptr_;
        LibcApi::fcntl_ptr = saved_fcntl_ptr_;
        LibcApi::setsockopt_ptr = saved_setsockopt_ptr_;
        LibcApi::getsockopt_ptr = saved_getsockopt_ptr_;
        LibcApi::connect_ptr = saved_connect_ptr_;
        LibcApi::listen_ptr = saved_listen_ptr_;
        LibcApi::accept_ptr = saved_accept_ptr_;
        LibcApi::readv_ptr = saved_readv_ptr_;
        LibcApi::writev_ptr = saved_writev_ptr_;
        LibcApi::getsockname_ptr = saved_getsockname_ptr_;
        LibcApi::getpeername_ptr = saved_getpeername_ptr_;
        LibcApi::send_ptr = saved_send_ptr_;
        LibcApi::recv_ptr = saved_recv_ptr_;
        LibcApi::read_ptr = saved_read_ptr_;
        LibcApi::write_ptr = saved_write_ptr_;
        LibcApi::sendto_ptr = saved_sendto_ptr_;
        LibcApi::recvfrom_ptr = saved_recvfrom_ptr_;
    }

protected:
    const bool savedNativeMode = GlobalSetting::UBS_NATIVE_TCP_MODE;
    const bool savedDirectIo = GlobalSetting::UBS_DIRECT_IO_ENABLE;
    const bool savedInited = GlobalSetting::UBS_INITED;
    close_api saved_close_ptr_ = nullptr;
    fcntl_api saved_fcntl_ptr_ = nullptr;
    setsockopt_api saved_setsockopt_ptr_ = nullptr;
    getsockopt_api saved_getsockopt_ptr_ = nullptr;
    connect_api saved_connect_ptr_ = nullptr;
    listen_api saved_listen_ptr_ = nullptr;
    accept_api saved_accept_ptr_ = nullptr;
    readv_api saved_readv_ptr_ = nullptr;
    writev_api saved_writev_ptr_ = nullptr;
    getsockname_api saved_getsockname_ptr_ = nullptr;
    getpeername_api saved_getpeername_ptr_ = nullptr;
    send_api saved_send_ptr_ = nullptr;
    recv_api saved_recv_ptr_ = nullptr;
    read_api saved_read_ptr_ = nullptr;
    write_api saved_write_ptr_ = nullptr;
    sendto_api saved_sendto_ptr_ = nullptr;
    recvfrom_api saved_recvfrom_ptr_ = nullptr;
};

TEST_F(UbsocketSockPosixTest, Protocol_UnregisteredTcp_ReportsTcpInEveryIoMode)
{
    for (int family : {AF_INET, AF_INET6}) {
        const int fd = LibcApi::socket(family, SOCK_STREAM, 0);
        if (family == AF_INET6 && fd < 0 && errno == EAFNOSUPPORT) {
            continue;
        }
        ASSERT_GE(fd, 0);
        struct Mode {
            bool nativeTcp;
            bool directIo;
            bool initialized;
        };
        const Mode nativeIoModes[] = {
            {false, false, true}, {false, true, true}, {true, false, true}, {false, false, false}};
        for (const Mode &mode : nativeIoModes) {
            GlobalSetting::UBS_NATIVE_TCP_MODE = mode.nativeTcp;
            GlobalSetting::UBS_DIRECT_IO_ENABLE = mode.directIo;
            GlobalSetting::UBS_INITED = mode.initialized;
            int value = -1;
            socklen_t len = sizeof(value);
            EXPECT_EQ(0, QueryProtocol(fd, &value, &len));
            EXPECT_EQ(static_cast<int>(UbsocketProtocol::TCP), value);
            EXPECT_EQ(sizeof(value), len);
            EXPECT_EQ(nullptr, ArraySet<Socket>::GetInstance().GetItem(fd).Get());
            EXPECT_EQ(0, UB_API_WRAP(getsockopt)(fd, SOL_SOCKET, SO_TYPE, &value, &len));
            EXPECT_EQ(SOCK_STREAM, value);
        }
        EXPECT_EQ(0, saved_close_ptr_(fd));
    }
}

TEST_F(UbsocketSockPosixTest, Protocol_RegisteredSocket_UsesNegotiatedTransportAfterTcpFallback)
{
    auto urma = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, urma.Get());
    LibcApi::getsockopt_ptr = MockGetsockoptSuccess;
    g_getsockoptCalls = 0;
    for (auto expected : {SocketProtocol::URMA, SocketProtocol::TCP}) {
        if (expected == SocketProtocol::TCP) {
            ASSERT_EQ(UBS_OK, RawSocket::SetRawSocket(TEST_FD, SOCK_CREATE_TYPE_CONNECT));
        }
        for (bool directIo : {false, true}) {
            GlobalSetting::UBS_DIRECT_IO_ENABLE = directIo;
            int protocol = -1;
            socklen_t len = sizeof(protocol);
            EXPECT_EQ(0, QueryProtocol(TEST_FD, &protocol, &len));
            EXPECT_EQ(static_cast<int>(expected), protocol);
            EXPECT_EQ(sizeof(protocol), len);
        }
    }
    EXPECT_EQ(0, g_getsockoptCalls);
}

TEST_F(UbsocketSockPosixTest, Protocol_UnregisteredNonTcp_RejectsUnsupportedFdsAndPreservesErrors)
{
    int value = -1;
    socklen_t len = sizeof(value);
    for (int family : {AF_UNIX, AF_INET}) {
        const int fd = LibcApi::socket(family, family == AF_UNIX ? SOCK_STREAM : SOCK_DGRAM, 0);
        ASSERT_GE(fd, 0);
        EXPECT_EQ(-1, QueryProtocol(fd, &value, &len));
        EXPECT_EQ(EOPNOTSUPP, errno);
        EXPECT_EQ(0, saved_close_ptr_(fd));
    }
    const int file = ::open("/dev/null", O_RDONLY);
    ASSERT_GE(file, 0);
    EXPECT_EQ(-1, QueryProtocol(file, &value, &len));
    EXPECT_EQ(ENOTSOCK, errno);
    EXPECT_EQ(0, saved_close_ptr_(file));
    EXPECT_EQ(-1, QueryProtocol(-1, &value, &len));
    EXPECT_EQ(EBADF, errno);
    EXPECT_EQ(-1, value);
}

TEST_F(UbsocketSockPosixTest, Protocol_DirectIo_ChecksOutputArguments)
{
    GlobalSetting::UBS_DIRECT_IO_ENABLE = true;
    const int fd = LibcApi::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    int value = -1;
    socklen_t len = sizeof(value) - 1;
    EXPECT_EQ(-1, QueryProtocol(fd, &value, &len));
    EXPECT_EQ(EINVAL, errno);
    len = sizeof(value);
    EXPECT_EQ(-1, QueryProtocol(fd, nullptr, &len));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, QueryProtocol(fd, &value, nullptr));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, value);
    int output[2] = {-1, -1};
    len = sizeof(output);
    EXPECT_EQ(0, QueryProtocol(fd, output, &len));
    EXPECT_EQ(sizeof(int), len);
    EXPECT_EQ(static_cast<int>(UbsocketProtocol::TCP), output[0]);
    EXPECT_EQ(-1, output[1]);
    EXPECT_EQ(0, saved_close_ptr_(fd));
}

/* connect：内层返回 UBS_ERROR 且已设置 errno（如 urma 转换层 Convert 产物）→ 对外层返回 -1，errno 保留内层设置值 */
TEST_F(UbsocketSockPosixTest, Connect_InnerError_ReturnsMinusOneKeepsErrno)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = ECONNREFUSED; /* 模拟内层已设置的 errno */
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(12345);

    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ECONNREFUSED, errno);
}

/* connect：内层返回非 0 Result 且未设置 errno（errno==0）→ 兜底 EIO */
TEST_F(UbsocketSockPosixTest, Connect_InnerErrorNoErrno_FallsBackEio)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = 0; /* 内层未设置 errno */
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EIO, errno);
}

/* connect：调用前残留陈旧 errno，内层失败且未设置 errno → 必须兜底 EIO，不得透传陈旧值 */
TEST_F(UbsocketSockPosixTest, Connect_StaleErrnoBeforeCall_DoesNotLeak)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = 0;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    errno = EINVAL; /* 模拟此前某 syscall 残留的陈旧 errno */
    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EIO, errno);
}

/* connect：内层成功（UBS_OK=0）→ 对外层返回 0 */
TEST_F(UbsocketSockPosixTest, Connect_InnerOk_ReturnsZero)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_OK;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(0, ret);
}

/* connect：fd 未注册 → 无条件透传 LibcApi::connect，返回 libc 结果（不再受 UBS_DIRECT_IO_ENABLE 门控） */
TEST_F(UbsocketSockPosixTest, Connect_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::connect_ptr = MockConnectSuccess;
    g_connectCalls = 0;

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    errno = 0;
    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_connectCalls);
}

/* socket：SocketBase::Create 返回 UBS_MALLOC_FAILED → -1 + ENOMEM */
TEST_F(UbsocketSockPosixTest, Socket_CreateMallocFailed_ReturnsMinusOneEnomem)
{
    MOCKER(&SocketBase::Create).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_MALLOC_FAILED)));
    int ret = UB_API_WRAP(socket)(AF_SMC, SOCK_STREAM, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(1, g_closeCallCount);
}

/* socket：SocketBase::Create 返回其它错误 → -1 + EIO */
TEST_F(UbsocketSockPosixTest, Socket_CreateOtherError_ReturnsMinusOneEio)
{
    MOCKER(&SocketBase::Create).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    int ret = UB_API_WRAP(socket)(AF_SMC, SOCK_STREAM, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ(1, g_closeCallCount);
}

/* accept：内层返回 UBS_ERROR → 对外层规范化为 -1（errno 由内层设置） */
TEST_F(UbsocketSockPosixTest, Accept_InnerUbsError_ReturnsMinusOne)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->accept_ret = static_cast<int>(UBS_ERROR);
    raw->accept_errno = EINVAL;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

/* accept：内层返回正常 fd → 透传 fd */
TEST_F(UbsocketSockPosixTest, Accept_InnerOk_ReturnsFd)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->accept_ret = TEST_FD + 1;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(TEST_FD + 1, ret);
}

/* accept：fd 未注册 → 无条件透传 LibcApi::accept */
TEST_F(UbsocketSockPosixTest, Accept_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::accept_ptr = MockAcceptSuccess;
    g_acceptCalls = 0;

    errno = 0;
    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(TEST_FD + 1, ret);
    EXPECT_EQ(1, g_acceptCalls);
}

/* server listen：OPT 不可用时仍正常 listen */
TEST_F(UbsocketSockPosixTest, Listen_OptUnsupported_StillListens)
{
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::listen_ptr = MockListenSuccess;
    g_handshakeOptSetsockoptCalls = 0;

    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_INIT);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    EXPECT_EQ(0, UB_API_WRAP(listen)(TEST_FD, 128));
    EXPECT_EQ(1, g_handshakeOptSetsockoptCalls);
}

/* client：OPT 不可用时继续普通 TCP connect */
TEST_F(UbsocketSockPosixTest, HandshakeOpt_OptUnsupported_ContinuesTcp)
{
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::connect_ptr = MockConnectSuccess;
    g_connectCalls = 0;

    auto sock = RefStaticCast<Socket>(MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA));
    TestConnectorOps ops(TEST_FD);
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    EXPECT_EQ(static_cast<int>(UBS_OK),
              static_cast<int>(ops.CallDoConnectViaHandshakeOpt(
                  RefStaticCast<Socket>(sock), reinterpret_cast<const struct sockaddr *>(&address), sizeof(address))));
    EXPECT_EQ(1, g_connectCalls); /* 只 connect 一次，禁止 DOUBLE-CONNECT */
}

/* listen：fd 未注册 → 无条件透传 LibcApi::listen */
TEST_F(UbsocketSockPosixTest, Listen_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::listen_ptr = MockListenCount;
    g_listenCalls = 0;

    errno = 0;
    int ret = UB_API_WRAP(listen)(TEST_FD, 128);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_listenCalls);
}

/* readv：fd 未注册 → 无条件透传 LibcApi::readv */
TEST_F(UbsocketSockPosixTest, Readv_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::readv_ptr = MockReadvSuccess;
    g_readvCalls = 0;

    struct iovec iov[1];
    iov[0].iov_base = nullptr;
    iov[0].iov_len = 0;

    errno = 0;
    ssize_t ret = UB_API_WRAP(readv)(TEST_FD, iov, 1);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(1, g_readvCalls);
}

/* writev：fd 未注册 → 无条件透传 LibcApi::writev */
TEST_F(UbsocketSockPosixTest, Writev_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::writev_ptr = MockWritevSuccess;
    g_writevCalls = 0;

    struct iovec iov[1];
    iov[0].iov_base = nullptr;
    iov[0].iov_len = 0;

    errno = 0;
    ssize_t ret = UB_API_WRAP(writev)(TEST_FD, iov, 1);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(1, g_writevCalls);
}

/* getsockopt：fd 未注册 → 无条件透传 LibcApi::getsockopt */
TEST_F(UbsocketSockPosixTest, Getsockopt_NotRegisteredFd_PassesThroughLibc)
{
    LibcApi::getsockopt_ptr = MockGetsockoptSuccess;
    g_getsockoptCalls = 0;

    int optval = 0;
    socklen_t optlen = sizeof(optval);

    errno = 0;
    int ret = UB_API_WRAP(getsockopt)(TEST_FD, SOL_SOCKET, SO_ERROR, &optval, &optlen);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_getsockoptCalls);
}

/* ==================== dup3 适配：getsockname / getpeername / SO_ERROR ==================== */

/* 有快照：按 POSIX 拷贝并按 *namelen 回写真实长度 */
TEST_F(UbsocketSockPosixTest, Getsockname_Snapshot_FillsAddrAndLength)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(23456);
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    memcpy(&raw->local_addr_, &local, sizeof(local));
    raw->local_addr_len_ = sizeof(local);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    EXPECT_EQ(0, UB_API_WRAP(getsockname)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(sizeof(local), len);
    EXPECT_EQ(AF_INET, out.sin_family);
    EXPECT_EQ(htons(23456), out.sin_port);
}

/* 截断语义：*namelen 小于快照长度时只拷这么多，但仍回写真实长度 */
TEST_F(UbsocketSockPosixTest, Getsockname_Snapshot_TruncatesButReportsFullLength)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    memcpy(&raw->local_addr_, &local, sizeof(local));
    raw->local_addr_len_ = sizeof(local);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_storage out;
    memset(&out, 0, sizeof(out));
    socklen_t len = 4; /* 只够 family */
    EXPECT_EQ(0, UB_API_WRAP(getsockname)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(sizeof(local), len) << "回写的应是完整长度";
    EXPECT_EQ(AF_INET, reinterpret_cast<struct sockaddr_in *>(&out)->sin_family);
}

/* 有对端快照：getpeername 直接命中 */
TEST_F(UbsocketSockPosixTest, Getpeername_Snapshot_FillsAddr)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons(34567);
    memcpy(&raw->peer_addr_, &peer, sizeof(peer));
    raw->peer_addr_len_ = sizeof(peer);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    EXPECT_EQ(0, UB_API_WRAP(getpeername)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(htons(34567), out.sin_port);
}

/* 无快照（未 dup3/未建链）：回退 libc，内核给 ENOTCONN */
TEST_F(UbsocketSockPosixTest, Getpeername_NoSnapshot_FallsBackToLibc)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    auto saved = LibcApi::getpeername_ptr;
    LibcApi::getpeername_ptr = MockGetpeernameEnotconn;
    g_peerNameFallbackCalls = 0;

    struct sockaddr_in out;
    socklen_t len = sizeof(out);
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(getpeername)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(ENOTCONN, errno);
    EXPECT_EQ(1, g_peerNameFallbackCalls);

    LibcApi::getpeername_ptr = saved;
}

/* 空指针：POSIX 语义 EFAULT */
TEST_F(UbsocketSockPosixTest, Getsockname_NullArgs_ReturnsEfault)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    socklen_t len = sizeof(struct sockaddr_in);
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(getsockname)(TEST_FD, nullptr, &len));
    EXPECT_EQ(EFAULT, errno);
}

/* 未托管 fd：保持上游语义 —— 未开 UBS_DIRECT_IO_ENABLE 时返回 EBADF */
TEST_F(UbsocketSockPosixTest, Getsockname_UnmanagedFd_DefaultReturnsEbadf)
{
    LibcApi::getsockname_ptr = MockGetsocknamePassthrough;
    g_socknamePassthroughCalls = 0;

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(getsockname)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(EBADF, errno);
    EXPECT_EQ(0, g_socknamePassthroughCalls);
}

/* 未托管 fd：开了 UBS_DIRECT_IO_ENABLE 才透传 libc（与其它既有入口一致） */
TEST_F(UbsocketSockPosixTest, Getsockname_UnmanagedFd_DirectIoEnabled_PassesThroughLibc)
{
    GlobalSetting::UBS_DIRECT_IO_ENABLE = true; /* 对应环境变量 UBS_DIRECT_IO_ENABLE=true */
    LibcApi::getsockname_ptr = MockGetsocknamePassthrough;
    g_socknamePassthroughCalls = 0;

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    errno = 0;
    EXPECT_EQ(0, UB_API_WRAP(getsockname)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(1, g_socknamePassthroughCalls);
}

/* 未托管 fd：getpeername 未开 UBS_DIRECT_IO_ENABLE 时返回 EBADF */
TEST_F(UbsocketSockPosixTest, Getpeername_UnmanagedFd_DefaultReturnsEbadf)
{
    LibcApi::getpeername_ptr = MockGetpeernamePassthrough;
    g_peerNamePassthroughCalls = 0;

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(getpeername)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(EBADF, errno);
    EXPECT_EQ(0, g_peerNamePassthroughCalls);
}

/* 未托管 fd：getpeername 开了 UBS_DIRECT_IO_ENABLE 才透传 libc */
TEST_F(UbsocketSockPosixTest, Getpeername_UnmanagedFd_DirectIoEnabled_PassesThroughLibc)
{
    GlobalSetting::UBS_DIRECT_IO_ENABLE = true; /* 对应环境变量 UBS_DIRECT_IO_ENABLE=true */
    LibcApi::getpeername_ptr = MockGetpeernamePassthrough;
    g_peerNamePassthroughCalls = 0;

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    errno = 0;
    EXPECT_EQ(0, UB_API_WRAP(getpeername)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(1, g_peerNamePassthroughCalls);
}

/* setsockopt：URMA socket 的 fd 已被 dup3 顶成 /dev/null → TCP 四项影子应答 0，绝不打到内核 */
TEST_F(UbsocketSockPosixTest, Setsockopt_TcpNoDelay_DuplicatedFd_ShadowAnswersZero)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->fd_duplicated = true;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    LibcApi::setsockopt_ptr = MockSetsockoptCount;
    g_shadowSetsockoptCalls = 0;

    const int on = 1;
    errno = 0;
    EXPECT_EQ(0, UB_API_WRAP(setsockopt)(TEST_FD, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)));
    EXPECT_EQ(0, errno);
    EXPECT_EQ(0, g_shadowSetsockoptCalls);
}

/* setsockopt：尚未 dup3（建链中真实 fd 仍是 TCP socket）→ 选项照旧打到内核 */
TEST_F(UbsocketSockPosixTest, Setsockopt_TcpNoDelay_NotDuplicated_PassesThroughLibc)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->fd_duplicated = false;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    LibcApi::setsockopt_ptr = MockSetsockoptCount;
    g_shadowSetsockoptCalls = 0;

    const int on = 1;
    EXPECT_EQ(0, UB_API_WRAP(setsockopt)(TEST_FD, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)));
    EXPECT_EQ(1, g_shadowSetsockoptCalls);
}

/* setsockopt：非 TCP 项（如 SO_REUSEADDR）不受影子逻辑影响，直接透传 */
TEST_F(UbsocketSockPosixTest, Setsockopt_ReuseAddr_DuplicatedFd_PassesThroughLibc)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->fd_duplicated = true;
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    LibcApi::setsockopt_ptr = MockSetsockoptCount;
    g_shadowSetsockoptCalls = 0;

    const int on = 1;
    EXPECT_EQ(0, UB_API_WRAP(setsockopt)(TEST_FD, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)));
    EXPECT_EQ(1, g_shadowSetsockoptCalls);
}

/* 未初始化（未接管）时所有新入口一律透传：拦截层不得改动原生语义 */
TEST_F(UbsocketSockPosixTest, Uninited_NewEntries_PassThroughLibc)
{
    GlobalSetting::UBS_INITED = false;

    LibcApi::getsockname_ptr = MockGetsocknamePassthrough;
    LibcApi::getpeername_ptr = MockGetpeernamePassthrough;
    g_socknamePassthroughCalls = 0;
    g_peerNamePassthroughCalls = 0;

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    socklen_t len = sizeof(out);
    EXPECT_EQ(0, UB_API_WRAP(getsockname)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));
    EXPECT_EQ(0, UB_API_WRAP(getpeername)(TEST_FD, reinterpret_cast<struct sockaddr *>(&out), &len));

    EXPECT_EQ(1, g_socknamePassthroughCalls);
    EXPECT_EQ(1, g_peerNamePassthroughCalls);
}

/* SO_ERROR：读后清零，第二次读到 0 */
TEST_F(UbsocketSockPosixTest, Getsockopt_SoError_ReadsThenClears)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->fd_duplicated = true; /* 模拟 dup3 之后：内核已问不到，必须由 socket 状态回答 */
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_error_.store(ECONNREFUSED, std::memory_order_release);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    int val = 0;
    socklen_t len = sizeof(val);
    EXPECT_EQ(0, UB_API_WRAP(getsockopt)(TEST_FD, SOL_SOCKET, SO_ERROR, &val, &len));
    EXPECT_EQ(ECONNREFUSED, val);
    EXPECT_EQ(sizeof(int), len);

    val = -1;
    len = sizeof(val);
    EXPECT_EQ(0, UB_API_WRAP(getsockopt)(TEST_FD, SOL_SOCKET, SO_ERROR, &val, &len));
    EXPECT_EQ(0, val) << "POSIX：SO_ERROR 读后清零";
}

/* ---- NATIVE 模式 I/O 整族透传: 覆盖各出口的 passthrough return 分支 ---- */
TEST_F(UbsocketSockPosixTest, IoFamily_NativeMode_PassthroughAll)
{
    GlobalSetting::UBS_NATIVE_TCP_MODE = true;
    LibcApi::send_ptr = MockSendSuccess;
    LibcApi::recv_ptr = MockRecvSuccess;
    LibcApi::read_ptr = MockReadSuccess;
    LibcApi::write_ptr = MockWriteSuccess;
    LibcApi::sendto_ptr = MockSendtoSuccess;
    LibcApi::recvfrom_ptr = MockRecvfromSuccess;
    readv_api savedReadv = LibcApi::readv_ptr;
    writev_api savedWritev = LibcApi::writev_ptr;
    LibcApi::readv_ptr = MockReadvSuccess;
    LibcApi::writev_ptr = MockWritevSuccess;
    sendmsg_api savedSendmsg = LibcApi::sendmsg_ptr;
    recvmsg_api savedRecvmsg = LibcApi::recvmsg_ptr;
    LibcApi::sendmsg_ptr = MockSendmsgSuccess;
    LibcApi::recvmsg_ptr = MockRecvmsgSuccess;
    char buf[8] = {};
    struct iovec iov[2] = {};
    struct msghdr msg = {};

    EXPECT_EQ(5, UB_API_WRAP(send)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(7, UB_API_WRAP(recv)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(9, UB_API_WRAP(read)(TEST_FD, buf, 10));
    EXPECT_EQ(11, UB_API_WRAP(write)(TEST_FD, buf, 10));
    EXPECT_EQ(1, UB_API_WRAP(readv)(TEST_FD, iov, 2));
    EXPECT_EQ(1, UB_API_WRAP(writev)(TEST_FD, iov, 2));
    EXPECT_EQ(13, UB_API_WRAP(sendto)(TEST_FD, buf, 10, 0, nullptr, 0));
    EXPECT_EQ(15, UB_API_WRAP(recvfrom)(TEST_FD, buf, 10, 0, nullptr, nullptr));
    EXPECT_EQ(5, UB_API_WRAP(sendmsg)(TEST_FD, &msg, 0));
    EXPECT_EQ(7, UB_API_WRAP(recvmsg)(TEST_FD, &msg, 0));

    LibcApi::readv_ptr = savedReadv;
    LibcApi::writev_ptr = savedWritev;
    LibcApi::sendmsg_ptr = savedSendmsg;
    LibcApi::recvmsg_ptr = savedRecvmsg;
}

/* ---- !UBS_INITED 模式 I/O 整族透传(与 NATIVE 共用同一 passthrough return) ---- */
TEST_F(UbsocketSockPosixTest, IoFamily_NotInited_PassthroughAll)
{
    GlobalSetting::UBS_INITED = false;
    LibcApi::send_ptr = MockSendSuccess;
    LibcApi::recv_ptr = MockRecvSuccess;
    LibcApi::read_ptr = MockReadSuccess;
    LibcApi::write_ptr = MockWriteSuccess;
    char buf[8] = {};
    EXPECT_EQ(5, UB_API_WRAP(send)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(7, UB_API_WRAP(recv)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(9, UB_API_WRAP(read)(TEST_FD, buf, 10));
    EXPECT_EQ(11, UB_API_WRAP(write)(TEST_FD, buf, 10));
}

/* ---- 受管模式 I/O 出口: 已注册 fd 分派到 SocketBase 虚方法 ---- */
TEST_F(UbsocketSockPosixTest, Send_RegisteredFd_DispatchesAndZeroLenShortCircuits)
{
    auto sock = MakeRef<IoTestSocket>(TEST_FD, SocketProtocol::TCP);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, sock.Get()));
    char buf[8] = {};
    EXPECT_EQ(128, UB_API_WRAP(send)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(0, UB_API_WRAP(send)(TEST_FD, buf, 0, 0)); /* len==0 短路 */
}

TEST_F(UbsocketSockPosixTest, Send_UnmanagedFd_EbadfOrDirectIo)
{
    char buf[8] = {};
    GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(send)(TEST_FD + 1, buf, 10, 0));
    EXPECT_EQ(EBADF, errno);

    LibcApi::send_ptr = MockSendSuccess;
    GlobalSetting::UBS_DIRECT_IO_ENABLE = true;
    EXPECT_EQ(5, UB_API_WRAP(send)(TEST_FD + 1, buf, 10, 0)); /* 直通开关打开: 落 libc 桩 */
}

TEST_F(UbsocketSockPosixTest, Recv_RegisteredFd_DispatchesAndZeroLenShortCircuits)
{
    auto sock = MakeRef<IoTestSocket>(TEST_FD, SocketProtocol::TCP);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, sock.Get()));
    char buf[8] = {};
    EXPECT_EQ(64, UB_API_WRAP(recv)(TEST_FD, buf, 10, 0));
    EXPECT_EQ(0, UB_API_WRAP(recv)(TEST_FD, buf, 0, 0));
}

TEST_F(UbsocketSockPosixTest, Recv_UnmanagedFd_EbadfOrDirectIo)
{
    char buf[8] = {};
    GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
    errno = 0;
    EXPECT_EQ(-1, UB_API_WRAP(recv)(TEST_FD + 1, buf, 10, 0));
    EXPECT_EQ(EBADF, errno);

    LibcApi::recv_ptr = MockRecvSuccess;
    GlobalSetting::UBS_DIRECT_IO_ENABLE = true;
    EXPECT_EQ(7, UB_API_WRAP(recv)(TEST_FD + 1, buf, 10, 0));
}

TEST_F(UbsocketSockPosixTest, ReadVWriteV_RegisteredFd_Dispatch)
{
    auto sock = MakeRef<IoTestSocket>(TEST_FD, SocketProtocol::TCP);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, sock.Get()));
    struct iovec iov[2] = {};
    EXPECT_EQ(32, UB_API_WRAP(readv)(TEST_FD, iov, 2));
    EXPECT_EQ(48, UB_API_WRAP(writev)(TEST_FD, iov, 2));
}

/* read/write/sendto/recvfrom 桩出口: 受管模式下无论 fd 是否注册均返回 0 */
TEST_F(UbsocketSockPosixTest, ReadWriteSendToRecvFrom_StubsReturnZeroInManagedMode)
{
    auto sock = MakeRef<IoTestSocket>(TEST_FD, SocketProtocol::TCP);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, sock.Get()));
    char buf[8] = {};
    EXPECT_EQ(0, UB_API_WRAP(read)(TEST_FD, buf, sizeof(buf)));
    EXPECT_EQ(0, UB_API_WRAP(write)(TEST_FD, buf, sizeof(buf)));
    EXPECT_EQ(0, UB_API_WRAP(sendto)(TEST_FD, buf, sizeof(buf), 0, nullptr, 0));
    EXPECT_EQ(0, UB_API_WRAP(recvfrom)(TEST_FD, buf, sizeof(buf), 0, nullptr, nullptr));
    EXPECT_EQ(0, UB_API_WRAP(read)(TEST_FD + 1, buf, sizeof(buf)));
    EXPECT_EQ(0, UB_API_WRAP(write)(TEST_FD + 1, buf, sizeof(buf)));
    EXPECT_EQ(0, UB_API_WRAP(sendto)(TEST_FD + 1, buf, sizeof(buf), 0, nullptr, 0));
    EXPECT_EQ(0, UB_API_WRAP(recvfrom)(TEST_FD + 1, buf, sizeof(buf), 0, nullptr, nullptr));
}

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
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstring>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_connector.h"
#include "core/ubsocket_socket_helper.h"
#include "ubsocket_sock.h"

using namespace ock::ubs;

namespace {
static const int TEST_FD = 100;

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

/* 记录 OPT/TFO 相关 syscall 的调用次数，用于判定 full_async 下是否发生了 OPT->TFO 降级 */
static int g_handshakeOptSetsockoptCalls = 0;
static int g_tfoSetsockoptCalls = 0;
static int g_sendtoCalls = 0;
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
    if (level == SOL_TCP && optname == TCP_FASTOPEN) {
        ++g_tfoSetsockoptCalls;
    }
    return 0;
}

/* OPT 探测回 1；TCP_INFO 置 SYN_DATA 让 TFO 分支认为 cookie 命中，避免走 tmp_fd + dup3 重试 */
static int MockGetsockoptHandshakeProbe(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    (void)fd;
    if (optval == nullptr || optlen == nullptr) {
        errno = EINVAL;
        return -1;
    }
    if (level == IPPROTO_TCP && optname == TCP_UB_SOCKET_HANDSHAKE) {
        *static_cast<int *>(optval) = 1;
        *optlen = sizeof(int);
        return 0;
    }
    if (level == SOL_TCP && optname == TCP_INFO) {
        auto *info = static_cast<tcp_info *>(optval);
        info->tcpi_options = TCPI_OPT_SYN_DATA;
        *optlen = sizeof(tcp_info);
        return 0;
    }
    errno = ENOPROTOOPT;
    return -1;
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

static ssize_t MockSendtoSuccess(int fd, const void *buf, size_t len, int flags, const struct sockaddr *to,
                                 socklen_t tolen)
{
    (void)fd;
    (void)buf;
    (void)flags;
    (void)to;
    (void)tolen;
    ++g_sendtoCalls;
    return static_cast<ssize_t>(len);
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

protected:
    ock::ubs::Result BuildTfoPayload(uint8_t *, int &, const SocketPtr &) override
    {
        return UBS_OK;
    }
};
} // namespace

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
        GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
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
        saved_sendto_ptr_ = LibcApi::sendto_ptr;
        saved_accept_ptr_ = LibcApi::accept_ptr;
        saved_readv_ptr_ = LibcApi::readv_ptr;
        saved_writev_ptr_ = LibcApi::writev_ptr;
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        LibcApi::close_ptr = saved_close_ptr_;
        LibcApi::fcntl_ptr = saved_fcntl_ptr_;
        LibcApi::setsockopt_ptr = saved_setsockopt_ptr_;
        LibcApi::getsockopt_ptr = saved_getsockopt_ptr_;
        LibcApi::connect_ptr = saved_connect_ptr_;
        LibcApi::listen_ptr = saved_listen_ptr_;
        LibcApi::sendto_ptr = saved_sendto_ptr_;
        LibcApi::accept_ptr = saved_accept_ptr_;
        LibcApi::readv_ptr = saved_readv_ptr_;
        LibcApi::writev_ptr = saved_writev_ptr_;
    }

protected:
    close_api saved_close_ptr_ = nullptr;
    fcntl_api saved_fcntl_ptr_ = nullptr;
    setsockopt_api saved_setsockopt_ptr_ = nullptr;
    getsockopt_api saved_getsockopt_ptr_ = nullptr;
    connect_api saved_connect_ptr_ = nullptr;
    listen_api saved_listen_ptr_ = nullptr;
    sendto_api saved_sendto_ptr_ = nullptr;
    accept_api saved_accept_ptr_ = nullptr;
    readv_api saved_readv_ptr_ = nullptr;
    writev_api saved_writev_ptr_ = nullptr;
};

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

/* server listen：full_async 下 OPT 不可用不做 OPT->TFO 降级，握手模式与监听方式都保持不变 */
TEST_F(UbsocketSockPosixTest, Listen_FullAsyncOptUnsupported_NoTfoFallback)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::listen_ptr = MockListenSuccess;
    g_handshakeOptSetsockoptCalls = 0;
    g_tfoSetsockoptCalls = 0;

    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_INIT);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    EXPECT_EQ(0, UB_API_WRAP(listen)(TEST_FD, 128));
    EXPECT_EQ(1, g_handshakeOptSetsockoptCalls);
    EXPECT_EQ(0, g_tfoSetsockoptCalls); /* 未开启 TFO 监听 */
    EXPECT_EQ(UBHandshakeMode::UB_SOCK_OPT, GlobalSetting::UBS_HAND_SHAKE_MODE);
}

/* server listen：sync 档位保留原有 OPT->TFO 降级 */
TEST_F(UbsocketSockPosixTest, Listen_SyncOptUnsupported_FallsBackTfo)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::listen_ptr = MockListenSuccess;
    g_handshakeOptSetsockoptCalls = 0;
    g_tfoSetsockoptCalls = 0;

    auto raw = MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA);
    raw->State(SOCK_STAT_INIT);
    ASSERT_TRUE(ArraySet<Socket>::GetInstance().OverrideItemIf(TEST_FD, nullptr, raw.Get()));

    EXPECT_EQ(0, UB_API_WRAP(listen)(TEST_FD, 128));
    EXPECT_EQ(1, g_handshakeOptSetsockoptCalls);
    EXPECT_EQ(1, g_tfoSetsockoptCalls); /* TFO 监听已开启 */
    EXPECT_EQ(UBHandshakeMode::TFO, GlobalSetting::UBS_HAND_SHAKE_MODE);
}

/* client：full_async 下 OPT 不可用不做 OPT->TFO 降级，不进 DoConnectViaTfo（无 TFO sendto） */
TEST_F(UbsocketSockPosixTest, HandshakeOpt_FullAsyncOptUnsupported_NoTfoFallback)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::FULL_ASYNC;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::connect_ptr = MockConnectSuccess;
    LibcApi::sendto_ptr = MockSendtoSuccess;
    LibcApi::getsockopt_ptr = MockGetsockoptHandshakeProbe;
    g_sendtoCalls = 0;
    g_connectCalls = 0;

    auto sock = RefStaticCast<Socket>(MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA));
    TestConnectorOps ops(TEST_FD);
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    EXPECT_EQ(static_cast<int>(UBS_OK),
              static_cast<int>(ops.CallDoConnectViaHandshakeOpt(
                  RefStaticCast<Socket>(sock), reinterpret_cast<const struct sockaddr *>(&address),
                  sizeof(address))));
    EXPECT_EQ(1, g_connectCalls); /* 只 connect 一次，禁止 DOUBLE-CONNECT */
    EXPECT_EQ(0, g_sendtoCalls);  /* 未走 TFO sendto */
    EXPECT_EQ(UBHandshakeMode::UB_SOCK_OPT, GlobalSetting::UBS_HAND_SHAKE_MODE);
}

/* client：sync 档位 OPT 不可用时仍回退 TFO（保留老逻辑） */
TEST_F(UbsocketSockPosixTest, HandshakeOpt_SyncOptUnsupported_FallsBackTfo)
{
    GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    LibcApi::setsockopt_ptr = MockSetsockoptHandshakeUnsupported;
    LibcApi::connect_ptr = MockConnectSuccess;
    LibcApi::sendto_ptr = MockSendtoSuccess;
    LibcApi::getsockopt_ptr = MockGetsockoptHandshakeProbe;
    g_sendtoCalls = 0;
    g_connectCalls = 0;

    auto sock = RefStaticCast<Socket>(MakeRef<TestSocket>(TEST_FD, SocketProtocol::URMA));
    TestConnectorOps ops(TEST_FD);
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    EXPECT_EQ(static_cast<int>(UBS_OK),
              static_cast<int>(ops.CallDoConnectViaHandshakeOpt(
                  RefStaticCast<Socket>(sock), reinterpret_cast<const struct sockaddr *>(&address),
                  sizeof(address))));
    EXPECT_EQ(1, g_sendtoCalls);  /* 走了 TFO sendto(MSG_FASTOPEN) */
    EXPECT_EQ(0, g_connectCalls); /* TFO 路径不再调 connect */
    EXPECT_EQ(UBHandshakeMode::TFO, GlobalSetting::UBS_HAND_SHAKE_MODE);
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

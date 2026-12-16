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

#include <cstdint>

#include "common/ubsocket_lock.h"
#include "core/ubsocket_socket.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
constexpr int TEST_DEFER_FD = 2001;
constexpr int TEST_DEFER_FD_2 = 2002;
constexpr uint64_t CLOSE_ALL_NS = UINT64_MAX;
constexpr uint64_t CLOSE_NONE_NS = 0;

int g_closeCalls = 0;
int g_lastClosedFd = -1;

int MockClose(int fd)
{
    ++g_closeCalls;
    g_lastClosedFd = fd;
    return 0;
}

ssize_t MockRecvEcho(int, void *buf, size_t, int)
{
    if (buf != nullptr) {
        static_cast<char *>(buf)[0] = 'R';
    }
    return 5;
}
} // namespace

class DeferCloseTestSocket : public SocketBase {
public:
    DeferCloseTestSocket(int fd) : SocketBase(fd, SocketProtocol::TCP) {}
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
};

class UbsocketSocketBaseTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        (void)LockRegistry::RegisterDefaultOps();
        (void)LibcApi::Load();
        savedClose_ = LibcApi::close_ptr;
        savedRecv_ = LibcApi::recv_ptr;
        LibcApi::close_ptr = MockClose;
        g_closeCalls = 0;
        g_lastClosedFd = -1;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        LibcApi::close_ptr = savedClose_;
        LibcApi::recv_ptr = savedRecv_;
        errno = 0;
    }

    /* TCP 类型: SocketBase 析构对 TCP 早退, 无额外副作用 */
    static SocketPtr MakeSock(int fd)
    {
        auto raw = MakeRef<DeferCloseTestSocket>(fd);
        return RefConvert<DeferCloseTestSocket, Socket>(raw);
    }

    close_api savedClose_ = nullptr;
    recv_api savedRecv_ = nullptr;
};

TEST_F(UbsocketSocketBaseTest, UninitDeferCloseRegistry_NotInited_Noop)
{
    /* 未初始化直接反初始化: 早退不崩溃 */
    SocketBase::UninitDeferCloseRegistry();
    SUCCEED();
}

TEST_F(UbsocketSocketBaseTest, RealCloseSocketBefore_NotInited_Noop)
{
    SocketBase::RealCloseSocketBefore(CLOSE_ALL_NS);
    EXPECT_EQ(0, g_closeCalls);
}

TEST_F(UbsocketSocketBaseTest, DeferClose_RegistryNotInited_ClosesFdImmediately)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    /* 注册表未初始化: 回退为立即关闭 fd */
    sock->DeferClose();
    EXPECT_EQ(1, g_closeCalls);
    EXPECT_EQ(TEST_DEFER_FD, g_lastClosedFd);
    /* 幂等: 重复 DeferClose 不再入队/关闭 */
    sock->DeferClose();
    EXPECT_EQ(1, g_closeCalls);
}

TEST_F(UbsocketSocketBaseTest, DeferClose_RegistryNotInited_FdDuplicated_SkipsClose)
{
    auto raw = MakeRef<DeferCloseTestSocket>(TEST_DEFER_FD);
    raw->fd_duplicated = true;
    auto sock = RefConvert<DeferCloseTestSocket, Socket>(raw);
    sock->DeferClose();
    EXPECT_EQ(0, g_closeCalls);
}

TEST_F(UbsocketSocketBaseTest, DeferClose_RegistryNotInited_NegativeFd_SkipsClose)
{
    auto sock = MakeSock(-1);
    sock->DeferClose();
    EXPECT_EQ(0, g_closeCalls);
}

TEST_F(UbsocketSocketBaseTest, DeferClose_RegistryInited_EnqueuesAndSweptOnDeadline)
{
    SocketBase::InitDeferCloseRegistry();
    auto sock = MakeSock(TEST_DEFER_FD);
    sock->DeferClose();
    /* 入队后不立即关闭 */
    EXPECT_EQ(0, g_closeCalls);
    /* deadline 全通: 链表 socket 过期 → RealCloseSocket → close + DecreaseRef */
    SocketBase::RealCloseSocketBefore(CLOSE_ALL_NS);
    EXPECT_EQ(1, g_closeCalls);
    EXPECT_EQ(TEST_DEFER_FD, g_lastClosedFd);
    SocketBase::UninitDeferCloseRegistry();
}

TEST_F(UbsocketSocketBaseTest, RealCloseSocketBefore_KeepsFreshSocketAndSweepsExpired)
{
    SocketBase::InitDeferCloseRegistry();
    auto fresh = MakeSock(TEST_DEFER_FD);
    fresh->DeferClose();
    auto expired = MakeSock(TEST_DEFER_FD_2);
    expired->DeferClose();
    EXPECT_EQ(0, g_closeCalls);

    /* deadline=0: 全部未到期, 链表保留(走 prev 分支) */
    SocketBase::RealCloseSocketBefore(CLOSE_NONE_NS);
    EXPECT_EQ(0, g_closeCalls);

    /* deadline 全通: 两个都到期, 链表尾指针正确收缩 */
    SocketBase::RealCloseSocketBefore(CLOSE_ALL_NS);
    EXPECT_EQ(2, g_closeCalls);
    SocketBase::UninitDeferCloseRegistry();
}

/* ======================== Create / Ops 工厂 ======================== */

TEST_F(UbsocketSocketBaseTest, Create_TcpProtocol_CreatesRawSocketInEstablishedState)
{
    SocketPtr out;
    ASSERT_EQ(UBS_OK, SocketBase::Create(TEST_DEFER_FD, SocketProtocol::TCP, out));
    ASSERT_NE(nullptr, out.Get());
    EXPECT_EQ(SocketProtocol::TCP, out->Type());
    EXPECT_EQ(SOCK_STAT_RAW_ESTABLISHED, out->State());
}

TEST_F(UbsocketSocketBaseTest, CreateTxOps_NullSock_ReturnsInvalidParam)
{
    DataTxOps *ops = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateTxOps(SocketProtocol::URMA, nullptr, ops));
}

TEST_F(UbsocketSocketBaseTest, CreateTxOps_TcpType_ReturnsInvalidParam)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    DataTxOps *ops = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateTxOps(SocketProtocol::TCP, sock, ops));
}

TEST_F(UbsocketSocketBaseTest, CreateRxOps_NullSock_ReturnsInvalidParam)
{
    DataRxOps *ops = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateRxOps(SocketProtocol::URMA, nullptr, ops));
}

TEST_F(UbsocketSocketBaseTest, CreateRxOps_TcpType_ReturnsInvalidParam)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    DataRxOps *ops = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateRxOps(SocketProtocol::TCP, sock, ops));
}

TEST_F(UbsocketSocketBaseTest, CreateAcceptorOps_NullSock_ReturnsInvalidParam)
{
    AcceptorOps *acceptorOps = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateAcceptorOps(SocketProtocol::URMA, nullptr, acceptorOps));
}

TEST_F(UbsocketSocketBaseTest, CreateAcceptorOps_TcpType_ReturnsInvalidParam)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    AcceptorOps *acceptorOps = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateAcceptorOps(SocketProtocol::TCP, sock, acceptorOps));
}

TEST_F(UbsocketSocketBaseTest, CreateConnectorOps_NullSock_ReturnsInvalidParam)
{
    ConnectorOps *connectorOps = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateConnectorOps(SocketProtocol::URMA, nullptr, connectorOps));
}

TEST_F(UbsocketSocketBaseTest, CreateConnectorOps_TcpType_ReturnsInvalidParam)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    ConnectorOps *connectorOps = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateConnectorOps(SocketProtocol::TCP, sock, connectorOps));
}

TEST_F(UbsocketSocketBaseTest, CreateConnOps_NonUrmaType_ReturnsInvalidParam)
{
    std::shared_ptr<UBConnOpsBase> ops;
    struct sockaddr addr {};
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateConnOps(ConnRole::kServer, TEST_DEFER_FD, nullptr, nullptr, addr,
                                                           sizeof(addr), SocketProtocol::TCP, ops));
}

TEST_F(UbsocketSocketBaseTest, CreateConnOps_ClientWithoutSockOrOps_ReturnsInvalidParam)
{
    std::shared_ptr<UBConnOpsBase> ops;
    struct sockaddr addr {};
    EXPECT_EQ(UBS_INVALID_PARAM, SocketBase::CreateConnOps(ConnRole::kClient, TEST_DEFER_FD, nullptr, nullptr, addr,
                                                           sizeof(addr), SocketProtocol::URMA, ops));
}

TEST_F(UbsocketSocketBaseTest, ConnectAsync_NoConnector_ReturnsError)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    struct sockaddr addr {};
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    EXPECT_EQ(UBS_ERROR, sockBase->ConnectAsync(sock, &addr, sizeof(addr)));
}

/* ======================== Recv / GetSockOpt / CaptureSockAddress ======================== */

TEST_F(UbsocketSocketBaseTest, Recv_NullBufWithLen_ReturnsEinval)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    errno = 0;
    EXPECT_EQ(-1, sockBase->Recv(sock, nullptr, 10, 0));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UbsocketSocketBaseTest, Recv_RawEstablishedState_PassesThroughLibcRecv)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    sock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    char buf[8] = {};
    LibcApi::recv_ptr = MockRecvEcho;
    EXPECT_EQ(5, sockBase->Recv(sock, buf, sizeof(buf), 0));
    LibcApi::recv_ptr = nullptr;
}

TEST_F(UbsocketSocketBaseTest, Recv_UnsupportedFlags_ReturnsEinval)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    char buf[8] = {};
    errno = 0;
    /* MSG_OOB 不在受管 flags 掩码内 */
    EXPECT_EQ(-1, sockBase->Recv(sock, buf, sizeof(buf), MSG_OOB));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UbsocketSocketBaseTest, CaptureSockAddress_NegativeFd_Noop)
{
    auto sock = MakeSock(-1);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    sockBase->CaptureSockAddress();
    SUCCEED();
}

TEST_F(UbsocketSocketBaseTest, GetSockOpt_NullOptvalOrOptlen_ReturnsEinval)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    socklen_t len = sizeof(int);
    errno = 0;
    EXPECT_EQ(-1, sockBase->GetSockOpt(TEST_DEFER_FD, SOL_SOCKET, SO_ERROR, nullptr, &len));
    EXPECT_EQ(EINVAL, errno);
    errno = 0;
    int err = 0;
    EXPECT_EQ(-1, sockBase->GetSockOpt(TEST_DEFER_FD, SOL_SOCKET, SO_ERROR, &err, nullptr));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UbsocketSocketBaseTest, GetSockOpt_SoError_ReturnsZeroAndClearsValue)
{
    auto sock = MakeSock(TEST_DEFER_FD);
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    int err = 1;
    socklen_t len = sizeof(err);
    EXPECT_EQ(0, sockBase->GetSockOpt(TEST_DEFER_FD, SOL_SOCKET, SO_ERROR, &err, &len));
    /* SO_ERROR 读取后清零 */
    EXPECT_EQ(0, err);
    EXPECT_EQ(sizeof(int), len);
}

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

#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_acceptor.h"
#include "core/ubsocket_socket_connector.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "core/umq/umq_data_plane.h"
#include "core/umq/umq_socket.h"
#include "core/umq/umq_socket_acceptor.h"
#include "core/umq/umq_socket_connector.h"

#include <cstring>
#include <sys/socket.h>

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_set.h"
#include "ubsocket_def.h"
#include "ubsocket_errno.h"

using namespace ock::ubs;

namespace {

static const int TEST_FD = 42;
static const uint32_t TEST_RPC_TIMEOUT_MS = 500;
/* 未知 SOL_UB optname 注入值（无对应枚举成员） */
static const int TEST_OPT_INVALID = 99;

} // namespace

/* SocketBase 建链/选项函数 UT：Create / GenerateSocketCommOps /
 * CreateAcceptorOps / CreateConnectorOps / EnsureConnector / GetSockOpt /
 * SetSockOpt。这些函数内部依赖 RefConvert<..., UmqSocket> 的 dynamic_cast，
 * 因此以真实 UmqSocket 为被测对象（轻量：Initialize 恒 UBS_OK、无 UMQ 句柄）。
 * TxCqePoller::Start 是 Create 的唯一真实副作用，用 mockcpp 拦截返回值。 */
class SocketBaseTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        GlobalSetting::UBS_TRACE_ENABLED = false;
        GlobalSetting::UBS_STAT_ENABLE = false;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        GlobalSetting::UBS_TRACE_ENABLED = true;
        GlobalSetting::UBS_STAT_ENABLE = true;
        errno = 0;
    }

    /* 构造一个真实的 UMQ 类型 UmqSocket（fd = TEST_FD，未注册到 ArraySet） */
    umq::UmqSocketPtr NewUmqSocket()
    {
        return MakeRef<umq::UmqSocket>(TEST_FD);
    }

    SocketPtr ToSocketPtr(const umq::UmqSocketPtr &sock)
    {
        return RefConvert<umq::UmqSocket, Socket>(sock);
    }
};

/* ---------------- SocketBase::Create ---------------- */

TEST_F(SocketBaseTest, Create_TypeNotUmq_ReturnsInvalidParam)
{
    SocketPtr outSocket;
    ock::ubs::Result ret = SocketBase::Create(TEST_FD, SocketType::SOCK_TYPE_TCP, outSocket);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(outSocket.Get(), nullptr);
}

TEST_F(SocketBaseTest, Create_StartPollerFail_ReturnsPollerError)
{
    MOCKER_CPP(&TxCqePoller::Start).stubs().will(returnValue(-1));

    SocketPtr outSocket;
    ock::ubs::Result ret = SocketBase::Create(TEST_FD, SocketType::SOCK_TYPE_UMQ, outSocket);

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(outSocket.Get(), nullptr);
}

TEST_F(SocketBaseTest, Create_AcceptorOpsFail_ReturnsError)
{
    MOCKER_CPP(&TxCqePoller::Start).stubs().will(returnValue(0));
    /* 拦截工厂：Create 内 CreateAcceptorOps 返回非 OK → 提前返回该错误码
     * （类静态方法 → 按 ut-gen §5 约定用 MOCKER，与 MOCKER_CPP 展开等价） */
    MOCKER(&SocketBase::CreateAcceptorOps)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_MALLOC_FAILED)));

    SocketPtr outSocket;
    ock::ubs::Result ret = SocketBase::Create(TEST_FD, SocketType::SOCK_TYPE_UMQ, outSocket);

    EXPECT_EQ(ret, UBS_MALLOC_FAILED);
    EXPECT_EQ(outSocket.Get(), nullptr);
}

TEST_F(SocketBaseTest, Create_Success_ReturnsOkAndAssemblesHandshake)
{
    MOCKER_CPP(&TxCqePoller::Start).stubs().will(returnValue(0));

    SocketPtr outSocket;
    ock::ubs::Result ret = SocketBase::Create(TEST_FD, SocketType::SOCK_TYPE_UMQ, outSocket);

    EXPECT_EQ(ret, UBS_OK);
    ASSERT_NE(outSocket.Get(), nullptr);
    /* 输出 socket 应为真实 UmqSocket（Create 内部 MakeRef<UmqSocket>） */
    EXPECT_NE(dynamic_cast<umq::UmqSocket *>(outSocket.Get()), nullptr);

    SocketBase *sockBase = dynamic_cast<SocketBase *>(outSocket.Get());
    ASSERT_NE(sockBase, nullptr);
    /* 握手上下文已装配：hs 存在且 acceptor 已挂上 UmqAcceptorOps */
    SocketBase::HandshakeCtx *hs = sockBase->Hs();
    ASSERT_NE(hs, nullptr);
    EXPECT_TRUE(hs->acceptor.HasOps());
    EXPECT_EQ(hs->connector, nullptr); /* connector 惰性，Create 不创建 */
}

/* ---------------- SocketBase::GenerateSocketCommOps ---------------- */

TEST_F(SocketBaseTest, GenerateSocketCommOps_NullSock_ReturnsInvalidParam)
{
    SocketPtr nullSock;
    ock::ubs::Result ret = SocketBase::GenerateSocketCommOps(nullSock);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
}

TEST_F(SocketBaseTest, GenerateSocketCommOps_NonUmqType_ReturnsInvalidParam)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    sock->type_ = SocketType::SOCK_TYPE_TCP; /* type_ 为 Socket 公有成员 */

    ock::ubs::Result ret = SocketBase::GenerateSocketCommOps(ToSocketPtr(sock));

    EXPECT_EQ(ret, UBS_INVALID_PARAM);
}

TEST_F(SocketBaseTest, GenerateSocketCommOps_SlotForFail_ReturnsMallocFailed)
{
    /* ReinitTxOps 内部依赖 DataPlaneTable::SlotFor；页分配失败时返回 nullptr */
    MOCKER_CPP(&umq::DataPlaneTable::SlotFor)
        .stubs()
        .will(returnValue(static_cast<umq::DataPlaneEntry *>(nullptr)));

    umq::UmqSocketPtr sock = NewUmqSocket();
    ock::ubs::Result ret = SocketBase::GenerateSocketCommOps(ToSocketPtr(sock));

    EXPECT_EQ(ret, UBS_MALLOC_FAILED);
}

TEST_F(SocketBaseTest, GenerateSocketCommOps_Success_AssemblesDataPlane)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketPtr base = ToSocketPtr(sock);

    ock::ubs::Result ret = SocketBase::GenerateSocketCommOps(base);

    EXPECT_EQ(ret, UBS_OK);
    SocketBase *sockBase = dynamic_cast<SocketBase *>(base.Get());
    ASSERT_NE(sockBase, nullptr);
    /* 数据面条目已装配：壳与 ops 均可经条目读到 */
    EXPECT_NE(sockBase->GetTx(), nullptr);
    EXPECT_NE(sockBase->GetRx(), nullptr);
    EXPECT_NE(sockBase->GetTxOps(), nullptr);
    EXPECT_NE(sockBase->GetRxOps(), nullptr);
}

/* ---------------- SocketBase::CreateAcceptorOps ---------------- */

TEST_F(SocketBaseTest, CreateAcceptorOps_NullSock_ReturnsInvalidParam)
{
    AcceptorOps *acceptorOps = nullptr;
    SocketPtr nullSock;
    ock::ubs::Result ret = SocketBase::CreateAcceptorOps(SocketType::SOCK_TYPE_UMQ, nullSock, acceptorOps);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(acceptorOps, nullptr);
}

TEST_F(SocketBaseTest, CreateAcceptorOps_NonUmqType_ReturnsInvalidParam)
{
    AcceptorOps *acceptorOps = nullptr;
    umq::UmqSocketPtr sock = NewUmqSocket();
    ock::ubs::Result ret = SocketBase::CreateAcceptorOps(SocketType::SOCK_TYPE_TCP, ToSocketPtr(sock), acceptorOps);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(acceptorOps, nullptr);
}

TEST_F(SocketBaseTest, CreateAcceptorOps_UmqType_CreatesUmqAcceptorOps)
{
    AcceptorOps *acceptorOps = nullptr;
    umq::UmqSocketPtr sock = NewUmqSocket();
    ock::ubs::Result ret = SocketBase::CreateAcceptorOps(SocketType::SOCK_TYPE_UMQ, ToSocketPtr(sock), acceptorOps);
    EXPECT_EQ(ret, UBS_OK);
    ASSERT_NE(acceptorOps, nullptr);
    EXPECT_NE(dynamic_cast<umq::UmqAcceptorOps *>(acceptorOps), nullptr);
    delete acceptorOps; /* 返回裸指针（未入 Ref），测试侧负责释放 */
}

/* ---------------- SocketBase::CreateConnectorOps ---------------- */

TEST_F(SocketBaseTest, CreateConnectorOps_NullSock_ReturnsInvalidParam)
{
    ConnectorOps *connectorOps = nullptr;
    SocketPtr nullSock;
    ock::ubs::Result ret = SocketBase::CreateConnectorOps(SocketType::SOCK_TYPE_UMQ, nullSock, connectorOps);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(connectorOps, nullptr);
}

TEST_F(SocketBaseTest, CreateConnectorOps_NonUmqType_ReturnsInvalidParam)
{
    ConnectorOps *connectorOps = nullptr;
    umq::UmqSocketPtr sock = NewUmqSocket();
    ock::ubs::Result ret = SocketBase::CreateConnectorOps(SocketType::SOCK_TYPE_TCP, ToSocketPtr(sock), connectorOps);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(connectorOps, nullptr);
}

TEST_F(SocketBaseTest, CreateConnectorOps_UmqType_CreatesUmqConnectorOps)
{
    ConnectorOps *connectorOps = nullptr;
    umq::UmqSocketPtr sock = NewUmqSocket();
    ock::ubs::Result ret = SocketBase::CreateConnectorOps(SocketType::SOCK_TYPE_UMQ, ToSocketPtr(sock), connectorOps);
    EXPECT_EQ(ret, UBS_OK);
    ASSERT_NE(connectorOps, nullptr);
    EXPECT_NE(dynamic_cast<umq::UmqConnectorOps *>(connectorOps), nullptr);
    delete connectorOps; /* 返回裸指针（未入 Ref），测试侧负责释放 */
}

/* ---------------- SocketBase::EnsureConnector ---------------- */

TEST_F(SocketBaseTest, EnsureConnector_CreateOpsFail_ReturnsInvalidParam)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    sock->type_ = SocketType::SOCK_TYPE_TCP; /* type_ 非 UMQ → CreateConnectorOps 失败 */
    SocketPtr base = ToSocketPtr(sock);
    SocketBase *sockBase = dynamic_cast<SocketBase *>(base.Get());
    ASSERT_NE(sockBase, nullptr);

    ock::ubs::Result ret = sockBase->EnsureConnector(base);

    EXPECT_EQ(ret, UBS_INVALID_PARAM);
    EXPECT_EQ(sockBase->Hs(), nullptr); /* 失败路径不产生握手上下文 */
}

TEST_F(SocketBaseTest, EnsureConnector_FreshSocket_CreatesHsAndConnector)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketPtr base = ToSocketPtr(sock);
    SocketBase *sockBase = dynamic_cast<SocketBase *>(base.Get());
    ASSERT_NE(sockBase, nullptr);

    /* 正常路径：ext->hs 为 nullptr，走防御分支新建 HandshakeCtx */
    ock::ubs::Result ret = sockBase->EnsureConnector(base);

    EXPECT_EQ(ret, UBS_OK);
    SocketBase::HandshakeCtx *hs = sockBase->Hs();
    ASSERT_NE(hs, nullptr);
    EXPECT_NE(hs->connector, nullptr); /* 惰性 connector 已创建 */
}

TEST_F(SocketBaseTest, EnsureConnector_ExistingHs_SkipsAllocAndCreatesConnector)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketPtr base = ToSocketPtr(sock);
    SocketBase *sockBase = dynamic_cast<SocketBase *>(base.Get());
    ASSERT_NE(sockBase, nullptr);

    /* 预置 hs（模拟 Create 已装配的握手上下文），走"已有 hs"分支 */
    sockBase->EnsureExt()->hs = new SocketBase::HandshakeCtx;

    ock::ubs::Result ret = sockBase->EnsureConnector(base);

    EXPECT_EQ(ret, UBS_OK);
    SocketBase::HandshakeCtx *hs = sockBase->Hs();
    ASSERT_NE(hs, nullptr);
    EXPECT_NE(hs->connector, nullptr);
}

/* ---------------- SocketBase::GetSockOpt ---------------- */

TEST_F(SocketBaseTest, GetSockOpt_NullArgs_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    int optval = 0;
    socklen_t optlen = sizeof(optval);

    int ret = sockBase->GetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), nullptr, &optlen);
    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);

    ret = sockBase->GetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                               static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &optval, nullptr);
    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(SocketBaseTest, GetSockOpt_SolUbProtocol_ReturnsSocketType)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    int optval = 0;
    socklen_t optlen = sizeof(optval);

    int ret = sockBase->GetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &optval, &optlen);

    EXPECT_EQ(ret, 0);
    EXPECT_EQ(optval, static_cast<int>(SocketType::SOCK_TYPE_UMQ));
    EXPECT_EQ(optlen, static_cast<socklen_t>(sizeof(int)));
}

TEST_F(SocketBaseTest, GetSockOpt_UnknownSolUbOpt_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    int optval = 0;
    socklen_t optlen = sizeof(optval);

    int ret = sockBase->GetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), &optval, &optlen);

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(SocketBaseTest, GetSockOpt_NonSolUbLevel_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    int optval = 0;
    socklen_t optlen = sizeof(optval);

    int ret = sockBase->GetSockOpt(TEST_FD, SOL_SOCKET, static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &optval,
                                   &optlen);

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

/* ---------------- SocketBase::SetSockOpt ---------------- */

TEST_F(SocketBaseTest, SetSockOpt_NullArgs_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    int ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), nullptr,
                                   sizeof(timeoutMs));
    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);

    ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                               static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), &timeoutMs, 0);
    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(SocketBaseTest, SetSockOpt_RpcTimeoutOptlenTooSmall_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    /* optlen < sizeof(uint32_t) → EINVAL */
    int ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), &timeoutMs,
                                   sizeof(uint8_t));

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(SocketBaseTest, SetSockOpt_RpcTimeoutFdNotUmqSocket_ReturnsEnotsock)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    /* ArraySet 中 TEST_FD 无条目 → GetItem 返回空 → 非 umq socket → ENOTSOCK */
    int ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), &timeoutMs,
                                   sizeof(timeoutMs));

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, ENOTSOCK);
}

TEST_F(SocketBaseTest, SetSockOpt_RpcTimeoutSuccess_SetsLocalTimeout)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    int ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS), &timeoutMs,
                                   sizeof(timeoutMs));

    EXPECT_EQ(ret, 0);
    EXPECT_EQ(sock->GetLocalRpcTimeoutMs(), TEST_RPC_TIMEOUT_MS);
}

TEST_F(SocketBaseTest, SetSockOpt_UnknownSolUbOpt_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    int ret = sockBase->SetSockOpt(TEST_FD, static_cast<int>(UbsocketLevel::SOL_UB),
                                   static_cast<int>(TEST_OPT_INVALID), &timeoutMs, sizeof(timeoutMs));

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(SocketBaseTest, SetSockOpt_NonSolUbLevel_ReturnsEinval)
{
    umq::UmqSocketPtr sock = NewUmqSocket();
    SocketBase *sockBase = dynamic_cast<SocketBase *>(sock.Get());
    ASSERT_NE(sockBase, nullptr);
    uint32_t timeoutMs = TEST_RPC_TIMEOUT_MS;

    int ret = sockBase->SetSockOpt(TEST_FD, SOL_SOCKET, static_cast<int>(UbSocketOpt::UBS_OPT_RPC_TIMEOUT_MS),
                                   &timeoutMs, sizeof(timeoutMs));

    EXPECT_EQ(ret, -1);
    EXPECT_EQ(errno, EINVAL);
}

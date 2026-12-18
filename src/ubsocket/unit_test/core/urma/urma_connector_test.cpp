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
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <cerrno>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_core_types.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_connector.h"
#include "core/ubsocket_socket_helper.h"
#include "core/urma/urma_jetty_path_pool.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_connector_ops.h"
#include "core/urma/urma_socket_types.h"
#include "under_api/urma/dl_urma_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;
static const int TEST_NEW_FD = 101;
static const uint32_t TEST_VERSION = 0x00000101;
static const uint64_t TEST_CONN_ID = 1;

static UrmaNegotiateReq g_captured_req = {};
static ock::ubs::Result MockSendPrefixedOk(int, const void *body, uint32_t, uint32_t)
{
    if (body != nullptr) {
        g_captured_req = *static_cast<const UrmaNegotiateReq *>(body);
    }
    return UBS_OK;
}

static ock::ubs::Result MockSendPrefixedFail(int, const void *, uint32_t, uint32_t)
{
    return UBS_ERROR;
}

static ock::ubs::Result MockRecvRspOk(int, void *body, uint32_t, uint32_t)
{
    UrmaNegotiateRsp *rsp = static_cast<UrmaNegotiateRsp *>(body);
    rsp->ret_code = 0;
    rsp->negotiated_version = UBS_PROTOCOL_VERSION.whole;
    rsp->trans_mode = RM_CTP;
    rsp->send_buf_kb = 16;
    rsp->recv_buf_kb = 16;
    rsp->selected_context_index = -1;
    rsp->selected_path_id = 1;
    rsp->conn_id = TEST_CONN_ID;
    return UBS_OK;
}

static ock::ubs::Result MockRecvRspFail(int, void *, uint32_t, uint32_t)
{
    return UBS_ERROR;
}

static char g_mock_buf[2 * 1024 * 1024];
static void *MockDirectAllocate(size_t)
{
    return g_mock_buf;
}
static void MockDirectRelease(void *) {}

static ock::ubs::Result MockRecvRspRejected(int, void *body, uint32_t, uint32_t)
{
    auto *rsp = static_cast<UrmaNegotiateRsp *>(body);
    rsp->ret_code = UBS_ERROR;
    return UBS_OK;
}

static ock::ubs::Result MockRecvRspVersionMismatch(int, void *body, uint32_t, uint32_t)
{
    auto *rsp = static_cast<UrmaNegotiateRsp *>(body);
    rsp->ret_code = 0;
    rsp->negotiated_version = 0xFF000000;
    return UBS_OK;
}

static ock::ubs::Result MockRecvRspInvalidPath(int, void *body, uint32_t, uint32_t)
{
    auto *rsp = static_cast<UrmaNegotiateRsp *>(body);
    rsp->ret_code = 0;
    rsp->negotiated_version = UBS_PROTOCOL_VERSION.GetWhole();
    rsp->trans_mode = RM_CTP;
    rsp->conn_flag = URMA_SOCKET_MASK_DEGRADE | URMA_SOCKET_MASK_LINK_SWITCH;
    rsp->selected_context_index = -1;
    rsp->selected_path_id = 0;
    return UBS_OK;
}
} // namespace

class UrmaConnectorOpsTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        g_captured_req = {};
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
    }
};

TEST_F(UrmaConnectorOpsTest, Construct_Destruct_NoCrash)
{
    UrmaConnectorOps ops(TEST_FD);
}

TEST_F(UrmaConnectorOpsTest, PrepareConnectPropagatesFailure)
{
    UrmaConnectorOps ops(TEST_FD);
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SocketPtr socket;
    MOCKER_CPP(&ConnectorOps::DoTcpConnect).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    EXPECT_EQ(UBS_ERROR,
              ops.PrepareConnect(TEST_NEW_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address), socket));
}

TEST_F(UrmaConnectorOpsTest, PrepareConnectStoresFdAndPeerAddress)
{
    UrmaConnectorOps ops(TEST_FD);
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto urma_sock = MakeRef<UrmaSocket>(TEST_NEW_FD);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urma_sock);
    MOCKER_CPP(&ConnectorOps::DoTcpConnect).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    EXPECT_EQ(UBS_OK,
              ops.PrepareConnect(TEST_NEW_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address), socket));
    EXPECT_EQ(TEST_NEW_FD, ops.raw_fd_);
    EXPECT_EQ("127.0.0.1", ops.conn_info.peer_ip);
    EXPECT_EQ(1U, ops.conn_info.type_fd);
    EXPECT_EQ(static_cast<uint32_t>(INADDR_LOOPBACK), urma_sock->DstIp());
}

TEST_F(UrmaConnectorOpsTest, Negotiate_SendPrefixedFails_ReturnsError)
{
    UrmaConnectorOps ops(TEST_FD);

    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    ock::ubs::Result ret = ops.Negotiate(TEST_NEW_FD, sock_ptr);
    EXPECT_NE(UBS_OK, ret);

    sock->UnInitialize();
    GlobalMockObject::verify();
}

TEST_F(UrmaConnectorOpsTest, Negotiate_RecvRspFails_ReturnsError)
{
    UrmaConnectorOps ops(TEST_FD);

    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspFail));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    ock::ubs::Result ret = ops.Negotiate(TEST_NEW_FD, sock_ptr);
    EXPECT_NE(UBS_OK, ret);

    sock->UnInitialize();
    GlobalMockObject::verify();
}

TEST_F(UrmaConnectorOpsTest, Negotiate_PeerRejects_ReturnsTcpExchange)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    auto contextPool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspRejected));
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(contextPool));

    /* a non-zero ret_code now means the server rejected the URMA handshake (e.g. buf-size mismatch) */
    EXPECT_EQ(UBS_UB_ACCEPT, ops.Negotiate(TEST_NEW_FD, sock_ptr));
}

TEST_F(UrmaConnectorOpsTest, Negotiate_IncompatibleVersion_ReturnsDegradableTcpExchange)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    auto contextPool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspVersionMismatch));
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(contextPool));

    EXPECT_EQ(UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK, ops.Negotiate(TEST_NEW_FD, sock_ptr));
}

TEST_F(UrmaConnectorOpsTest, Negotiate_InvalidPathReturnsTcpExchangeWithNegotiatedFlags)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    auto contextPool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspInvalidPath));
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(contextPool));

    ock::ubs::Result expected = UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK | UBS_RETRYABLE_MASK;
    EXPECT_EQ(expected, ops.Negotiate(TEST_NEW_FD, sock_ptr));
}

TEST_F(UrmaConnectorOpsTest, Negotiate_ReportsCooledPathMask)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    auto context_pool = MakeRef<UrmaContextPool>();
    context_pool->physical_cpu_id_ = 1;
    const uint32_t dst_ip = 0x7f000003;
    sock->SetDstIp(dst_ip);
    UrmaJettyPathPool::MarkPathCooling(dst_ip, 3, URMA_CR_ACK_TIMEOUT_ERR);
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspInvalidPath));
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(context_pool));

    ock::ubs::Result expected = UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK | UBS_RETRYABLE_MASK;
    EXPECT_EQ(expected, ops.Negotiate(TEST_NEW_FD, sock_ptr));
    EXPECT_EQ(0x04, static_cast<unsigned>(g_captured_req.path_cooling_mask));
    EXPECT_EQ(1, g_captured_req.client_physical_cpu_id);
}

TEST_F(UrmaConnectorOpsTest, Negotiate_Success)
{
    UrmaConnectorOps ops(TEST_FD);

    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspOk));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    tmp_context_pool->contexts_by_index_[6] = tmp_context;
    ock::ubs::Result ret = ops.Negotiate(TEST_NEW_FD, sock_ptr);
    EXPECT_EQ(UBS_OK, ret);
    EXPECT_EQ(TEST_CONN_ID, sock->GetConnId());
    EXPECT_EQ(RM_CTP, sock->trans_mode);
    EXPECT_EQ(1, sock->PathId());
    EXPECT_EQ(6, sock->LocalActiveIndex());
    EXPECT_EQ(tmp_context.Get(), sock->GetContext().Get());

    sock->UnInitialize();
    GlobalMockObject::verify();
}

TEST_F(UrmaConnectorOpsTest, CreateSocketResources_NullSocket_ReturnsInvalidParam)
{
    UrmaConnectorOps ops(TEST_FD);
    SocketPtr nullSock = nullptr;
    ock::ubs::Result ret = ops.CreateSocketResources(nullSock);
    EXPECT_EQ(UBS_INVALID_PARAM, ret);
}

TEST_F(UrmaConnectorOpsTest, CreateSocketResourcesPropagatesCommOpsAndExchangeFailures)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    SocketPtr sock_ptr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&UrmaSocket::GenerateSocketCommOps)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    EXPECT_EQ(UBS_ERROR, ops.CreateSocketResources(sock_ptr));
    GlobalMockObject::verify();

    MOCKER_CPP(&UrmaSocket::GenerateSocketCommOps)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    MOCKER_CPP(&UrmaSocket::ExchangeSocketResources)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_TCP_EXCHANGE)));
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    EXPECT_EQ(UBS_TCP_EXCHANGE, ops.CreateSocketResources(sock_ptr));
    GlobalMockObject::verify();

    MOCKER_CPP(&UrmaSocket::GenerateSocketCommOps)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    MOCKER_CPP(&UrmaSocket::ExchangeSocketResources)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    EXPECT_EQ(UBS_OK, ops.CreateSocketResources(sock_ptr));
}

TEST_F(UrmaConnectorOpsTest, DestroySocketResources_NoCrashWhenNotCreated)
{
    UrmaConnectorOps ops(TEST_FD);
    ops.DestroySocketResources();
}

TEST_F(UrmaConnectorOpsTest, ContextCountAboveProtocolCapacityRejected)
{
    UrmaConnectorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    auto sock_ptr = RefConvert<UrmaSocket, Socket>(sock);
    auto context_pool = MakeRef<UrmaContextPool>();
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info = {};
    g_captured_req = {};
    for (uint32_t i = 0; i <= URMA_MAX_CONTEXT_COUNT; ++i) {
        context_pool->sorted_contexts_.push_back(MakeRef<UrmaContext>(nullptr, target_dev, eid_info));
    }
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedOk));
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvRspOk));
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(context_pool));

    EXPECT_NE(UBS_OK, ops.Negotiate(TEST_NEW_FD, sock_ptr));
    EXPECT_LE(g_captured_req.context_count, URMA_MAX_CONTEXT_COUNT);

    sock->UnInitialize();
    GlobalMockObject::verify();
}

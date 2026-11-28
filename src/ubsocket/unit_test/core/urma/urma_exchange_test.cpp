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
#include <sys/eventfd.h>
#include <cerrno>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_helper.h"
#include "core/urma/jetty/urma_jetty_dedicated.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_types.h"
#include "core/urma/urma_wrapper.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;

static urma_target_seg_t g_fake_urg_seg;
static urma_context_t g_fake_urma_ctx;

static urma_status_t MockUrmaDeleteJfc(urma_jfc_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaDeleteJfce(urma_jfce_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaDeleteJfs(urma_jfs_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaDeleteJfr(urma_jfr_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaDeleteJetty(urma_jetty_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaUnbindJetty(urma_jetty_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaUnimportJetty(urma_target_jetty_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaDeleteContext(urma_context_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaUnregisterSeg(urma_target_seg_t *)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaUnimportSeg(urma_target_seg_t *)
{
    return URMA_SUCCESS;
}

static ssize_t MockSendSuccess(int, const void *buf, size_t size, uint32_t)
{
    (void)buf;
    return static_cast<ssize_t>(size);
}

static ssize_t MockSendFail(int, const void *buf, size_t, uint32_t)
{
    (void)buf;
    return -1;
}

static ssize_t MockRecvSuccess(int, const void *buf, size_t size, uint32_t)
{
    memset(const_cast<void *>(buf), 0, size);
    auto *peer = static_cast<UrmaSockSegExInfo *>(const_cast<void *>(buf));
    const bool shared = UrmaSetting::UBS_CONNECTS_BUF_SHARED_ENABLE &&
                        UrmaSetting::UBS_JETTY_POOL_MODE == JETTY_TYPE_SHARED;
    peer->ex.exchange_version = URMA_EXCHANGE_VERSION;
    peer->ex.conn_buf_mode = shared ? static_cast<uint8_t>(ConnBufMode::SHARED_CONN_BUF) :
                                      static_cast<uint8_t>(ConnBufMode::DEDICATED_CONN_BUF);
    peer->ex.conn_buf_caps = shared ? UBS_CONN_BUF_CAP_SHARED : 0;
    return static_cast<ssize_t>(size);
}

static ssize_t MockRecvFail(int, const void *buf, size_t, uint32_t)
{
    (void)buf;
    return -1;
}

static int g_sendCall = 0;
static int g_recvCall = 0;

static ssize_t MockSendAckFail(int, const void *, size_t size, uint32_t)
{
    g_sendCall++;
    if (g_sendCall == 2) {
        return -1;
    }
    return static_cast<ssize_t>(size);
}

static ssize_t MockRecvAckFail(int, const void *, size_t size, uint32_t)
{
    g_recvCall++;
    if (g_recvCall == 2) {
        return -1;
    }
    return static_cast<ssize_t>(size);
}
static urma_status_t MockUrmaPostRecvWrSuccess(urma_jetty_t *, urma_jfr_wr_t *, urma_jfr_wr_t **)
{
    return URMA_SUCCESS;
}

/* 建链成功路径 DropTcpRetainFd 会真实调用 dup3: mock 成功, 不触碰真实 fd 表 */
static int MockDup3Success(int, int newfd, int)
{
    return newfd;
}
} // namespace

class ExchangeSocketResourcesTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        savedJettyPoolMode_ = UrmaSetting::UBS_JETTY_POOL_MODE;
        UrmaSetting::UBS_JETTY_POOL_MODE = JETTY_TYPE_DEDICATED;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        ASSERT_EQ(UBS_OK, LibcApi::Load());
        savedDup3_ = LibcApi::dup3_ptr;

        memset(&g_fake_urg_seg, 0, sizeof(g_fake_urg_seg));

        UrmaApi::urma_delete_jfc_ptr = MockUrmaDeleteJfc;
        UrmaApi::urma_delete_jfce_ptr = MockUrmaDeleteJfce;
        UrmaApi::urma_delete_jfs_ptr = MockUrmaDeleteJfs;
        UrmaApi::urma_delete_jfr_ptr = MockUrmaDeleteJfr;
        UrmaApi::urma_delete_jetty_ptr = MockUrmaDeleteJetty;
        UrmaApi::urma_unbind_jetty_ptr = MockUrmaUnbindJetty;
        UrmaApi::urma_unimport_jetty_ptr = MockUrmaUnimportJetty;
        UrmaApi::urma_delete_context_ptr = MockUrmaDeleteContext;
        UrmaApi::urma_unregister_seg_ptr = MockUrmaUnregisterSeg;
        UrmaApi::urma_unimport_seg_ptr = MockUrmaUnimportSeg;
        UrmaApi::urma_post_jetty_recv_wr_ptr = MockUrmaPostRecvWrSuccess;

        urma_device_attr_t device_attr{};
        auto device = MakeRef<UrmaDevice>("test_dev", "/sys/test", device_attr);
        urma_eid_info_t eid_info{};
        ctx_ = MakeRef<UrmaContext>(&g_fake_urma_ctx, device, eid_info);
        jfc_ = MakeRef<UrmaJfc>(BUSY_POLLING, nullptr, nullptr, ctx_);
        jfs_ = MakeRef<UrmaJfs>(nullptr, ctx_, jfc_);
        jfr_ = MakeRef<UrmaJfr>(nullptr, 0, ctx_, jfc_);
        jetty_ = MakeRef<UrmaJetty>(URMA_CTP, 1, nullptr, ctx_, jfs_, jfr_);
        dedicatedJetty_ = MakeRef<UrmaDedicatedJetty>(jetty_);

        sock_ = MakeRef<UrmaSocket>(TEST_FD);
        sock_->recv_buf_addr_ = 0x2000;
        sock_->conn_buf_size_ = 4096 * 1024;
        sock_->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty_);
        sock_->context_ = ctx_;

        UrmaBackend::Instance().GetAllocator()->local_start_addr_ = 0x1000;
    }

    void TearDown() override
    {
        errno = 0;
        LibcApi::dup3_ptr = savedDup3_;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        sock_ = nullptr;
        dedicatedJetty_ = nullptr;
        jetty_ = nullptr;
        jfr_ = nullptr;
        jfs_ = nullptr;
        jfc_ = nullptr;
        ctx_ = nullptr;

        UrmaApi::urma_delete_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfce_ptr = nullptr;
        UrmaApi::urma_delete_jfs_ptr = nullptr;
        UrmaApi::urma_delete_jfr_ptr = nullptr;
        UrmaApi::urma_delete_jetty_ptr = nullptr;
        UrmaApi::urma_unbind_jetty_ptr = nullptr;
        UrmaApi::urma_unimport_jetty_ptr = nullptr;
        UrmaApi::urma_delete_context_ptr = nullptr;
        UrmaApi::urma_unregister_seg_ptr = nullptr;
        UrmaApi::urma_unimport_seg_ptr = nullptr;
        UrmaApi::urma_post_jetty_recv_wr_ptr = nullptr;
        UrmaSetting::UBS_JETTY_POOL_MODE = savedJettyPoolMode_;
    }

    dup3_api savedDup3_ = nullptr;
    UrmaJettyType savedJettyPoolMode_ = JETTY_TYPE_DEDICATED;
    UrmaContextPtr ctx_{nullptr};
    UrmaJfcPtr jfc_{nullptr};
    UrmaJfsPtr jfs_{nullptr};
    UrmaJfrPtr jfr_{nullptr};
    UrmaJettyPtr jetty_{nullptr};
    UrmaDedicatedJettyPtr dedicatedJetty_{nullptr};
    Ref<UrmaSocket> sock_{nullptr};
};

TEST_F(ExchangeSocketResourcesTest, CreateUrmaResources_Fails_ReturnsError)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_ERROR)));

    ock::ubs::Result ret = sock_->ExchangeSocketResources();
    EXPECT_EQ(UBS_ERROR, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, PoolStartAddrZero_ReturnsTcpExchange)
{
    UrmaBackend::Instance().GetAllocator()->local_start_addr_ = 0;

    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));

    ock::ubs::Result ret = sock_->ExchangeSocketResources();
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, LocalSegNull_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg)
        .stubs()
        .will(returnValue(static_cast<urma_target_seg_t *>(nullptr)));

    ock::ubs::Result ret = sock_->ExchangeSocketResources();
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_SendSocketDataFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendFail));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    EXPECT_FALSE(sock_->FdDuplicated()) << "degraded socket must keep its TCP fd (no /dev/null takeover)";
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_RecvSocketDataFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendSuccess));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvFail));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_AckSendFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));

    g_sendCall = 0;
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendAckFail));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvSuccess));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_AckRecvFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendSuccess));

    g_recvCall = 0;
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvAckFail));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_ImportRemoteJettyFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendSuccess));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvSuccess));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_ERROR)));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, SendFirst_Success_ReturnsOk)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendSuccess));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvSuccess));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    /* 建链成功即断开 TCP: dup3 /dev/null 占位成功后应置 TCP_DUPED 标志 */
    UrmaBackend::Instance().dev_null_fd_ = 5;
    LibcApi::dup3_ptr = MockDup3Success;

    ock::ubs::Result ret = sock_->ExchangeSocketResources(true);
    EXPECT_EQ(UBS_OK, ret);
    EXPECT_TRUE(sock_->IsBindRemote());
    EXPECT_TRUE(sock_->FdDuplicated()) << "successful exchange must drop the retain TCP fd";
    GlobalMockObject::verify();

    UrmaBackend::Instance().dev_null_fd_ = -1;
}

TEST_F(ExchangeSocketResourcesTest, NotSendFirst_SendSocketDataFails_ReturnsTcpExchange)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvSuccess));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendFail));

    ock::ubs::Result ret = sock_->ExchangeSocketResources(false);
    EXPECT_EQ(UBS_TCP_EXCHANGE, ret);
    GlobalMockObject::verify();
}

TEST_F(ExchangeSocketResourcesTest, NotSendFirst_Success_ReturnsOk)
{
    MOCKER_CPP(&UrmaSocket::CreateUrmaResources).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(returnValue(&g_fake_urg_seg));
    MOCKER_CPP(&SocketConnHelper::RecvSocketData).stubs().will(invoke(MockRecvSuccess));
    MOCKER_CPP(&UrmaJetty::ImportRemoteJetty).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(invoke(MockSendSuccess));
    /* 建链成功即断开 TCP: dup3 /dev/null 占位成功后应置 TCP_DUPED 标志 */
    UrmaBackend::Instance().dev_null_fd_ = 5;
    LibcApi::dup3_ptr = MockDup3Success;

    ock::ubs::Result ret = sock_->ExchangeSocketResources(false);
    EXPECT_EQ(UBS_OK, ret);
    EXPECT_TRUE(sock_->IsBindRemote());
    EXPECT_TRUE(sock_->FdDuplicated()) << "successful exchange must drop the retain TCP fd";
    GlobalMockObject::verify();

    UrmaBackend::Instance().dev_null_fd_ = -1;
}

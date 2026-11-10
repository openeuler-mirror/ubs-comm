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
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <memory>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_version.h"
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
    /* a real peer always advertises at least one context; the server validates the count */
    req->context_count = 1;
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
    /* a real peer always advertises at least one context; the server validates the count */
    req->context_count = 1;
    return UBS_OK;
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
} // namespace

class UrmaAcceptorOpsTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_send_call_count = 0;
        g_recv_call_count = 0;
        GlobalSetting::UBS_TRACE_ENABLED = false;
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
        UrmaBackend::Instance().context_pool_->sorted_contexts_.push_back(ctx);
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
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    ock::ubs::Result ret = ops.Negotiate(sockPtr);
    EXPECT_NE(UBS_OK, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_VersionMajorMismatch_ReturnsDegradableTcpExchange)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedMajorMismatch));

    /* mismatch 回帧：ret_code=0，negotiated_version=本端版本，供对端判定降级 */
    g_captured_rsp = {};
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(invoke(MockSendPrefixedCaptureRsp));

    ock::ubs::Result ret = ops.Negotiate(sockPtr);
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
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);
    UrmaBackend::Instance().context_pool_->sorted_contexts_.clear();

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatible));

    MOCKER_CPP(&SocketConnHelper::SendSocketData).stubs().will(returnValue(static_cast<ssize_t>(-1)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    MOCKER_CPP(&UrmaContextPool::SelectContext).stubs().will(returnValue(tmp_context));
    ock::ubs::Result ret = ops.Negotiate(sockPtr);
    EXPECT_EQ(UBS_ERROR, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_MismatchSendRspFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedMajorMismatch));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    ock::ubs::Result ret = ops.Negotiate(sockPtr);
    EXPECT_EQ(UBS_ERROR, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_SendRspFails_ReturnsError)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatible));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    MOCKER_CPP(&UrmaContextPool::SelectContext).stubs().will(returnValue(tmp_context));

    ock::ubs::Result ret = ops.Negotiate(sockPtr);
    EXPECT_NE(UBS_OK, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, Negotiate_Success)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sockPtr = RefConvert<UrmaSocket, Socket>(sock);

    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedCompatible));

    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    auto tmp_context_pool = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaBackend::GetContextPoll).stubs().will(returnValue(tmp_context_pool));
    UrmaDevicePtr target_dev;
    urma_eid_info_t eid_info;
    auto tmp_context = MakeRef<UrmaContext>(nullptr, target_dev, eid_info);
    MOCKER_CPP(&UrmaContextPool::SelectContext).stubs().will(returnValue(tmp_context));

    ock::ubs::Result ret = ops.Negotiate(sockPtr);
    EXPECT_EQ(UBS_OK, ret);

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
    SocketPtr sockPtr = RefConvert<UrmaSocket, Socket>(sock);
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    MOCKER_CPP(&SocketBase::GenerateSocketCommOps).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    EXPECT_EQ(UBS_ERROR, ops.CreateSocketResources(sockPtr));
    GlobalMockObject::verify();
}

TEST_F(UrmaAcceptorOpsTest, CreateSocketResources_PropagatesExchangeResult)
{
    UrmaAcceptorOps ops(TEST_FD);
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    SocketPtr sockPtr = RefConvert<UrmaSocket, Socket>(sock);
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    MOCKER_CPP(&SocketBase::GenerateSocketCommOps).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    MOCKER_CPP(&UrmaSocket::ExchangeSocketResources)
        .stubs()
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_TCP_EXCHANGE)));

    EXPECT_EQ(UBS_TCP_EXCHANGE, ops.CreateSocketResources(sockPtr));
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

    MOCKER_CPP(&UrmaIoBufferPool::rm_remote_segments).stubs();
    MOCKER(eventfd_write).stubs().will(returnValue(0));

    SocketPtr currentSocket = RefConvert<UrmaSocket, Socket>(current);
    MOCKER_CPP(&SocketConnHelper::RecvLengthPrefixed).stubs().will(invoke(MockRecvPrefixedWithStaleConn));
    MOCKER_CPP(&SocketConnHelper::SendLengthPrefixed).stubs().will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    EXPECT_EQ(UBS_OK, ops.Negotiate(currentSocket));

    EXPECT_EQ(SOCK_STAT_BROKEN, stale->State());
}

/* ======================== Acceptor wakeup 初始化 (多端口修复, issue #3) ======================== */

class UrmaAcceptorWakeupTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_TRACE_ENABLED = false;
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
        /* poll_ 是 MakeRef 堆对象(最后释放), 保证 Acceptor 析构链(CleanUp → RemoveWakeupCallback)时它仍存活 */
        poll_ = RefStaticCast<EventPoll>(MakeRef<UrmaEventPoll>(epfd_));
        ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, poll_.Get());
        listenFdA_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); /* 假 listen fd: 只需是有效 fd */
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

    /* 为 listen fd 建立 fd→epoll 映射 (模拟 brpc 侧 EpollCtl ADD 时的注册) */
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

/* per-listener 初始化: 两个 Acceptor 各自注册, 互不覆盖 (此前为进程级 static once_flag) */
TEST_F(UrmaAcceptorWakeupTest, InitWakeupEvent_PerListener_BothAcceptorsRegistered)
{
    RegisterMapper(listenFdA_);
    RegisterMapper(listenFdB_);

    auto sockA = MakeRef<UrmaSocket>(listenFdA_);
    SocketPtr sockBaseA = RefConvert<UrmaSocket, Socket>(sockA);
    /* 用 new/delete 而非栈对象: 需要显式先析构 A 以验证 B 不受影响, 同时避免二次析构 */
    std::unique_ptr<Acceptor> accA(new Acceptor(sockBaseA, new UrmaAcceptorOps(listenFdA_)));

    EXPECT_TRUE(accA->InitWakeupEvent());
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accA->ubSocket_async_accept_info.wakeup_ready.load());

    /* 直接以 listenFdB_ 构造, 不绕过工厂不变量(fd 在 ctor 中烙入 cqe_generation_ 等衍生状态) */
    auto sockB = MakeRef<UrmaSocket>(listenFdB_);
    SocketPtr sockBaseB = RefConvert<UrmaSocket, Socket>(sockB);
    std::unique_ptr<Acceptor> accB(new Acceptor(sockBaseB, new UrmaAcceptorOps(listenFdB_)));

    /* 第二个 listener 也成功初始化: wakeup 表中恰有 2 项 (修复前 B 永远拿不到 eventfd) */
    EXPECT_TRUE(accB->InitWakeupEvent());
    EXPECT_EQ(2, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accB->ubSocket_async_accept_info.wakeup_ready.load());
    EXPECT_EQ(listenFdB_, accB->wakeup_event_.listen_fd_);

    /* 重复调用幂等, 不追加表项 */
    EXPECT_TRUE(accA->InitWakeupEvent());
    EXPECT_TRUE(accB->InitWakeupEvent());
    EXPECT_EQ(2, poll_->WakeupCallbackCount());

    /* 析构链: ~Acceptor → wakeup_event_.CleanUp → RemoveWakeupCallback, 表项各自回收 */
    accA.reset(); /* 显式先析构 A, 验证 B 不受影响 */
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
    EXPECT_TRUE(accB->InitWakeupEvent()); /* B 的唤醒链仍然可用 */
    EXPECT_EQ(1, poll_->WakeupCallbackCount());
}

/* 初始化失败可重试: EventPoll 未登记时返回 false 且不置 ready, 登记后下次成功 */
TEST_F(UrmaAcceptorWakeupTest, InitWakeupEvent_EventPollMissing_FailsThenRetries)
{
    RegisterMapper(listenFdA_);
    /* 暂不注册 EventPoll: ArraySet 中无 epfd 对应项 → Initialize 成功但注册拿不到 poll */
    ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, nullptr);
    {
        auto sock = MakeRef<UrmaSocket>(listenFdA_);
        sock->raw_socket_ = listenFdA_;
        SocketPtr sockBase = RefConvert<UrmaSocket, Socket>(sock);
        std::unique_ptr<Acceptor> acc(new Acceptor(sockBase, new UrmaAcceptorOps(listenFdA_)));
        EXPECT_FALSE(acc->InitWakeupEvent());
        EXPECT_FALSE(acc->ubSocket_async_accept_info.wakeup_ready.load());
        EXPECT_EQ(0, poll_->WakeupCallbackCount());
        /* acc 在此析构: CleanUp 释放内部 eventfd */
    }

    /* EventPoll 就位后重试成功, 且只注册一条 */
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

/* ProcessUBConnection 协议失败返回 false: 已关闭 fd 不得被入队/返回上层 */
TEST_F(UrmaAcceptorWakeupTest, ProcessUBConnection_ProtocolMismatch_ReturnsFalseAndClosesFd)
{
    /* UrmaAcceptorOps 在非 TFO 模式不校验协议, 这里覆写 ValidateProtocol 稳定触发"协议不匹配"分支 */
    class ProtocolMismatchOps : public UrmaAcceptorOps {
    public:
        explicit ProtocolMismatchOps(int listenFd) : UrmaAcceptorOps(listenFd) {}
        int ValidateProtocol(int, uint64_t &, ssize_t &recvSize) override
        {
            recvSize = 1; /* 正数返回值: 协议不匹配, 上层应 close 并拒绝交付 */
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
        EXPECT_EQ(fds[0], closed_fd); /* fd 已被 ProcessUBConnection 关闭 */
    }

    LibcApi::close_ptr = orig_close;
    (void)orig_close(fds[1]); /* fds[0] 已被消费关闭 */
}

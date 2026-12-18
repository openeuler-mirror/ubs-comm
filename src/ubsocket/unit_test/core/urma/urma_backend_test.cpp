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

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <thread>

#include "common/ubsocket_lock.h"
#include "jetty/urma_jetty_dedicated.h"
#include "jetty/urma_jetty_pool_abstract.h"
#include "jetty/urma_jetty_pool_dedicated.h"
#include "under_api/dl_api.h"
#include "under_api/dl_libc_api.h"
#include "urma_backend.h"
#include "urma_context_pool.h"
#include "urma_io_buf_pool.h"
#include "urma_jetty_path_pool.h"
#include "urma_poller_agg.h"
#include "urma_resource_reaper.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {
void UrmaLog(int level, char *message);
urma_vlog_level_t UrmaGetLogLevel();
} // namespace urma
} // namespace ubs
} // namespace ock

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
urma_status_t g_initReturn = URMA_SUCCESS;
urma_status_t g_registerReturn = URMA_SUCCESS;
uint32_t g_uninitCount = 0;
uint32_t g_logSetCount = 0;

urma_status_t MockInit(urma_init_attr_t *)
{
    return g_initReturn;
}

urma_status_t MockUninit()
{
    ++g_uninitCount;
    return URMA_SUCCESS;
}

urma_status_t MockRegisterLog(urma_log_cb_t)
{
    return g_registerReturn;
}

void MockSetLogLevel(urma_vlog_level_t)
{
    ++g_logSetCount;
}

/* dup3 结果控制: 供 /dev/null 占位 (DropTcpRetainFd / TakeFdPlaceholder) 测试 */
static int g_dup3Calls = 0;
static int MockDup3Success(int, int newfd, int)
{
    ++g_dup3Calls;
    return newfd;
}
static int MockDup3FailHard(int, int, int)
{
    ++g_dup3Calls;
    errno = EINVAL;
    return -1;
}
static int MockDup3EintrOnceThenOk(int, int newfd, int)
{
    ++g_dup3Calls;
    if (g_dup3Calls == 1) {
        errno = EINTR;
        return -1;
    }
    return newfd;
}
static int MockLibcCloseOk(int)
{
    return 0;
}

} // namespace

class UrmaBackendTest : public testing::Test {
protected:
    void SetUp() override
    {
        backend_ = &UrmaBackend::Instance();
        backend_->inited_ = false;
        backend_->urma_inited_ = false;
        backend_->init_urma_only_ = false;
        backend_->io_buff_pool_ = nullptr;
        backend_->context_pool_ = nullptr;
        backend_->poller_set_ = nullptr;
        backend_->jetty_pool_ = nullptr;
        backend_->alive_manager_ = MakeRef<UrmaAliveManager>();
        backend_->ClearPendingClose();
        backend_->broken_conns_.clear();
        g_initReturn = URMA_SUCCESS;
        g_registerReturn = URMA_SUCCESS;
        g_uninitCount = 0;
        g_logSetCount = 0;
        /* 生产路径由 ubsocket_init 注册锁 ops；UT 直接驱动 UnInitInner 时必须自行注册，
         * 否则 UrmaTargetJettyTable 构造里的 RW_LOCK_OPS.create 是空函数指针（SIGSEGV） */
        LockRegistry::RegisterDefaultOps();
        ASSERT_EQ(0, ArraySet<Socket>::GetInstance().Init());
        ASSERT_EQ(UBS_OK, LibcApi::Load());
        savedClose_ = LibcApi::close_ptr;
        savedDup3_ = LibcApi::dup3_ptr;
        UrmaApi::urma_init_ptr = MockInit;
        UrmaApi::urma_uninit_ptr = MockUninit;
        UrmaApi::urma_register_log_func_ptr = MockRegisterLog;
        UrmaApi::urma_log_set_level_ptr = MockSetLogLevel;
    }

    void TearDown() override
    {
        ArraySet<Socket>::GetInstance().ReleaseAll();
        backend_->inited_ = false;
        backend_->urma_inited_ = false;
        backend_->io_buff_pool_ = nullptr;
        backend_->context_pool_ = nullptr;
        backend_->poller_set_ = nullptr;
        backend_->jetty_pool_ = nullptr;
        backend_->alive_manager_ = nullptr;
        backend_->ClearPendingClose();
        backend_->broken_conns_.clear();
        LibcApi::close_ptr = savedClose_;
        LibcApi::dup3_ptr = savedDup3_;
        CloseDevNullFd();
        GlobalMockObject::verify();
    }

    void CloseDevNullFd()
    {
        if (backend_->dev_null_fd_ >= 0) {
            EXPECT_EQ(0, ::close(backend_->dev_null_fd_));
            backend_->dev_null_fd_ = -1;
        }
    }

    UrmaBackend *backend_{nullptr};
    close_api savedClose_ = nullptr;
    dup3_api savedDup3_ = nullptr;
};

TEST(UrmaResourceReaperTest, SubmitDelayed_AllowsReadyTasksAndDrainsOnStop)
{
    std::promise<void> immediate;
    std::promise<void> delayed;
    auto immediateDone = immediate.get_future();
    auto delayedDone = delayed.get_future();
    UrmaResourceReaper reaper;
    reaper.Start();
    reaper.SubmitDelayed([&delayed] { delayed.set_value(); }, std::chrono::milliseconds(250));
    reaper.Submit([&immediate] { immediate.set_value(); });

    ASSERT_EQ(std::future_status::ready, immediateDone.wait_for(std::chrono::milliseconds(100)));
    EXPECT_EQ(std::future_status::timeout, delayedDone.wait_for(std::chrono::milliseconds::zero()));
    reaper.Stop();
    EXPECT_EQ(std::future_status::ready, delayedDone.wait_for(std::chrono::milliseconds::zero()));
}

TEST(UrmaResourceReaperTest, SubmitPeriodic_RearmsByItselfAndDiesOnStop)
{
    std::atomic<int> runs{0};
    UrmaResourceReaper reaper;
    reaper.Start();
    reaper.SubmitPeriodic([&runs] { ++runs; }, std::chrono::milliseconds(100));

    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    EXPECT_GE(runs.load(), 2); /* reaper 自己 re-arm，无需任务体自续期 */

    reaper.Stop(); /* drain 后周期链条终止，不再 re-arm */
    const int afterStop = runs.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(runs.load(), afterStop);
}

TEST_F(UrmaBackendTest, UrmaCore_InitFailureSuccessAndUninit)
{
    g_initReturn = URMA_FAIL;
    errno = 0;
    EXPECT_EQ(URMA_FAIL, backend_->InitUrma());
    EXPECT_FALSE(backend_->urma_inited_);
    EXPECT_EQ(ENODEV, errno); /* urma_init URMA_FAIL → LIFECYCLE 组兜底 ENODEV */

    g_initReturn = URMA_EEXIST;
    errno = 0;
    EXPECT_EQ(URMA_EEXIST, backend_->InitUrma());
    EXPECT_FALSE(backend_->urma_inited_);
    EXPECT_EQ(EEXIST, errno); /* 已知 status → 同名 errno 透传 */

    g_initReturn = URMA_SUCCESS;
    g_registerReturn = URMA_FAIL;
    EXPECT_EQ(UBS_OK, backend_->InitUrma());
    EXPECT_TRUE(backend_->urma_inited_);

    EXPECT_EQ(3u, g_logSetCount);
    backend_->UnInitUrma();
    backend_->UnInitUrma();
    EXPECT_EQ(1u, g_uninitCount);
}

TEST_F(UrmaBackendTest, LoadAndUnloadUrmaApiForwardToDlApi)
{
    MOCKER_CPP(&DlApi::Load).expects(once()).will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    EXPECT_EQ(UBS_ERROR, backend_->LoadUrmaApi());
    GlobalMockObject::verify();

    MOCKER_CPP(&DlApi::Load).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    EXPECT_EQ(UBS_OK, backend_->LoadUrmaApi());
    MOCKER_CPP(&DlApi::UnLoad).expects(once());
    backend_->UnLoadUrmaApi();
}

TEST_F(UrmaBackendTest, KeepAliveManagerInitializesDisabledAndUninitializes)
{
    uint32_t savedTime = UrmaSetting::UBS_KEEPALIVE_TIME;
    UrmaSetting::UBS_KEEPALIVE_TIME = 0;
    EXPECT_EQ(UBS_OK, backend_->InitKeepAliveManager());
    EXPECT_NE(nullptr, backend_->alive_manager_.Get());
    backend_->UnInitKeepAliveManager();
    EXPECT_EQ(nullptr, backend_->alive_manager_.Get());
    UrmaSetting::UBS_KEEPALIVE_TIME = savedTime;
}

TEST_F(UrmaBackendTest, SetLogLevelOnlyUpdatesInitializedBackend)
{
    backend_->SetLogLevel(2);
    EXPECT_EQ(0u, g_logSetCount);
    backend_->inited_ = true;
    backend_->SetLogLevel(2);
    EXPECT_EQ(1u, g_logSetCount);
}

TEST_F(UrmaBackendTest, UrmaLogAcceptsMappedAndDriverSpecificLevels)
{
    char message[] = "urma unit test";
    UrmaLog(URMA_VLOG_LEVEL_DEBUG, message);
    UrmaLog(URMA_VLOG_LEVEL_EMERG, message);
    /* 遍历 0~MAX 全部 level, 确保 else 分支取模索引(0..2)与首分支均不越界/不崩溃 */
    for (int level = URMA_VLOG_LEVEL_EMERG; level <= URMA_VLOG_LEVEL_MAX; level++) {
        UrmaLog(level, message);
    }
    /* 负数 level: else 分支取模需无符号转换后仍落在 [0, 3) 内 */
    UrmaLog(-1, message);
    /* 超 MAX level: new_level < 0 走首分支, Logger 内部按无效级别过滤 */
    UrmaLog(URMA_VLOG_LEVEL_MAX + 1, message);
    EXPECT_EQ(static_cast<urma_vlog_level_t>(URMA_VLOG_LEVEL_DEBUG - Logger::Instance().GetLogLevel()),
              UrmaGetLogLevel());
}

TEST_F(UrmaBackendTest, Pools_ValidateDependenciesAndExposeMembers)
{
    EXPECT_EQ(UBS_ERROR, backend_->InitJettyPool());
    EXPECT_EQ(UBS_ERROR, backend_->InitPollerSet());
    EXPECT_EQ(UBS_ERROR, backend_->InitIoBufPool());
    EXPECT_EQ(nullptr, backend_->GetContextPoll().Get());
    EXPECT_EQ(nullptr, backend_->GetPollerSet().Get());
    EXPECT_NE(nullptr, backend_->GetAllocator());
    EXPECT_EQ(backend_->GetAllocator(), backend_->GetAllocator());
    backend_->UnInitContextPool();
    backend_->UnInitJettyPool();
    backend_->UnInitPollerSet();
    backend_->UnInitIoBufPool();
}

TEST_F(UrmaBackendTest, BrokenConnections_RecordTakeEraseAndIgnoreInvalid)
{
    backend_->RecordBrokenConn(0, 1);
    backend_->RecordBrokenConn(1, 0);
    EXPECT_EQ(0u, backend_->TakeBrokenConnId(1));
    backend_->RecordBrokenConn(11, 22);
    EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
    backend_->RecordBrokenConn(11, 23);
    EXPECT_EQ(23u, backend_->TakeBrokenConnId(11));
    backend_->EraseBrokenConn(11);
    EXPECT_EQ(0u, backend_->TakeBrokenConnId(11));
}

TEST_F(UrmaBackendTest, PendingCloseRejectsInvalidAndEmptySlots)
{
    auto sock = MakeRef<UrmaSocket>(100);
    backend_->EnsurePendingCloseRegistry();
    backend_->HoldPendingClose(-1, sock.Get());
    backend_->ReleasePendingClose(-1);
    EXPECT_FALSE(backend_->HasPendingClose(-1));
    backend_->ReleasePendingClose(100);

    backend_->HoldPendingClose(100, sock.Get());
    backend_->HoldPendingClose(100, sock.Get());
    EXPECT_TRUE(backend_->HasPendingClose(100));
    backend_->ReleasePendingClose(100);
    EXPECT_FALSE(backend_->HasPendingClose(100));
}

/* ===================== DropTcpRetainFd (/dev/null 占位原 TCP fd) ===================== */

/* dev_null_fd_ 未初始化: 直接降级 false, 不触碰 dup3 */
TEST_F(UrmaBackendTest, DropTcpRetainFd_NoDevNull_ReturnsFalseWithoutDup3)
{
    backend_->dev_null_fd_ = -1;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3Success;

    EXPECT_FALSE(backend_->DropTcpRetainFd(100));
    EXPECT_EQ(0, g_dup3Calls);

    LibcApi::dup3_ptr = nullptr;
}

TEST_F(UrmaBackendTest, DropTcpRetainFd_Dup3Succeeds_ReturnsTrue)
{
    backend_->dev_null_fd_ = 5; /* 仅判 >= 0, 真实 dup3 由 mock 接管 */
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3Success;

    EXPECT_TRUE(backend_->DropTcpRetainFd(100));
    EXPECT_EQ(1, g_dup3Calls);

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
}

/* 非重试类错误 (EINVAL): 单次失败即返回 false, 不重试 */
TEST_F(UrmaBackendTest, DropTcpRetainFd_Dup3HardFails_StopsRetryingAndReturnsFalse)
{
    backend_->dev_null_fd_ = 5;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3FailHard;

    EXPECT_FALSE(backend_->DropTcpRetainFd(100));
    EXPECT_EQ(1, g_dup3Calls);

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
}

/* EINTR: 按重试策略再来一次, 重试内成功即返回 true */
TEST_F(UrmaBackendTest, DropTcpRetainFd_EintrRetriesThenSucceeds)
{
    backend_->dev_null_fd_ = 5;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3EintrOnceThenOk;

    EXPECT_TRUE(backend_->DropTcpRetainFd(100));
    EXPECT_EQ(2, g_dup3Calls);

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
}

/* ===================== TakeFdPlaceholder x FdDuplicated ===================== */

/* TCP 已在建链后 dup 成 /dev/null: 占位收尾不得再次 dup3 (fd 已是 /dev/null), 槽位仍要标记 taken */
TEST_F(UrmaBackendTest, TakeFdPlaceholder_FdDuplicated_SkipsDup3AndTakesSlot)
{
    auto sock = MakeRef<UrmaSocket>(100);
    sock->SetSocketFlags(URMA_SOCKET_MASK_TCP_DUPED);
    backend_->EnsurePendingCloseRegistry();
    backend_->HoldPendingClose(100, sock.Get());

    backend_->dev_null_fd_ = 5; /* 若误走 dup3 分支, mock 计数会暴露 */
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3Success;

    EXPECT_TRUE(backend_->TakeFdPlaceholder(100));
    EXPECT_EQ(0, g_dup3Calls) << "dropped socket must not dup3 again";

    /* taken=true 时 Release 会 close 占位 fd, mock 掉避免真实 close 假 fd */
    LibcApi::close_ptr = MockLibcCloseOk;
    backend_->ReleasePendingClose(100);
    EXPECT_FALSE(backend_->HasPendingClose(100));

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
    LibcApi::close_ptr = nullptr;
}

/* TCP 未 drop (建链失败/降级等半建立态): 占位路径必须 dup3; 失败则降级 false 且不标记 taken */
TEST_F(UrmaBackendTest, TakeFdPlaceholder_NotDropped_Dup3FailsReturnsFalse)
{
    auto sock = MakeRef<UrmaSocket>(100);
    backend_->EnsurePendingCloseRegistry();
    backend_->HoldPendingClose(100, sock.Get());

    backend_->dev_null_fd_ = 5;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3FailHard;

    EXPECT_FALSE(backend_->TakeFdPlaceholder(100));
    EXPECT_EQ(1, g_dup3Calls);

    /* 未 taken: Release 不走 close, 直接回收 hold */
    backend_->ReleasePendingClose(100);
    EXPECT_FALSE(backend_->HasPendingClose(100));

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
}

/* TCP 未 drop: 占位路径经 DropTcpRetainFd 成功 dup3 后标记 taken, Release 负责 close 占位 fd */
TEST_F(UrmaBackendTest, TakeFdPlaceholder_NotDropped_Dup3Succeeds_TakesSlot)
{
    auto sock = MakeRef<UrmaSocket>(100);
    backend_->EnsurePendingCloseRegistry();
    backend_->HoldPendingClose(100, sock.Get());

    backend_->dev_null_fd_ = 5;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3Success;

    EXPECT_TRUE(backend_->TakeFdPlaceholder(100));
    EXPECT_EQ(1, g_dup3Calls);
    EXPECT_FALSE(sock->FdDuplicated()) << "TakeFdPlaceholder must not mark the socket duplicated";

    LibcApi::close_ptr = MockLibcCloseOk;
    backend_->ReleasePendingClose(100);
    EXPECT_FALSE(backend_->HasPendingClose(100));

    backend_->dev_null_fd_ = -1;
    LibcApi::dup3_ptr = nullptr;
    LibcApi::close_ptr = nullptr;
}

/* /dev/null 占位 fd 未初始化: 经 DropTcpRetainFd 早退 false, 不触碰 dup3 且不标记 taken */
TEST_F(UrmaBackendTest, TakeFdPlaceholder_NoDevNull_ReturnsFalseWithoutDup3)
{
    auto sock = MakeRef<UrmaSocket>(100);
    backend_->EnsurePendingCloseRegistry();
    backend_->HoldPendingClose(100, sock.Get());

    backend_->dev_null_fd_ = -1;
    g_dup3Calls = 0;
    LibcApi::dup3_ptr = MockDup3Success;

    EXPECT_FALSE(backend_->TakeFdPlaceholder(100));
    EXPECT_EQ(0, g_dup3Calls);

    backend_->ReleasePendingClose(100);
    EXPECT_FALSE(backend_->HasPendingClose(100));

    LibcApi::dup3_ptr = nullptr;
}

TEST_F(UrmaBackendTest, AllocConnIdIsMonotonicAndNeverZero)
{
    auto first = backend_->AllocConnId();
    auto second = backend_->AllocConnId();
    EXPECT_GT(first, 0u);
    EXPECT_EQ(first + 1, second);
}

class UrmaBreakConnectionTest : public UrmaBackendTest {
protected:
    Ref<UrmaSocket> MakeSocket()
    {
        auto sock = MakeRef<UrmaSocket>(777);
        sock->event_fd_ = -1;
        sock->create_type_ = SOCK_CREATE_TYPE_CONNECT;
        sock->conn_add_id = 11;
        sock->SetConnId(22);
        sock->SetSocketFlags(URMA_SOCKET_MASK_LINK_SWITCH);
        sock->State(SOCK_STAT_ESTABLISHED);
        auto device = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
        sock->context_ = MakeRef<UrmaContext>(nullptr, device, urma_eid_info_t{});
        return sock;
    }
};

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_LinkSwitchDisabled_PreservesConnectionAndPath)
{
    auto sock = MakeSocket();
    sock->socket_flags.store(0);
    sock->SetDstIp(0x0a000001);
    sock->SetPathInfo(1, 6);
    urma_cr_t cr{};
    cr.status = URMA_CR_ACK_TIMEOUT_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(never());
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(never());

    backend_->TryBreakConnection(*sock.Get(), cr, true);
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, sock->State());
    EXPECT_FALSE(sock->GetContext()->IsBadPort());
    EXPECT_EQ(0, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    EXPECT_EQ(0u, backend_->TakeBrokenConnId(11));
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_RepeatedError_DoesNotNotifyAgain)
{
    auto sock = MakeSocket();
    sock->SetDstIp(0x0a000002);
    sock->SetPathInfo(1, 6);
    urma_cr_t cr{};
    cr.status = URMA_CR_ACK_TIMEOUT_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(once()).with(eq(777), eq(SHUT_RD)).will(returnValue(0));
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

    backend_->TryBreakConnection(*sock.Get(), cr, true);
    EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
    EXPECT_FALSE(sock->GetContext()->IsBadPort());
    EXPECT_EQ(1, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
    cr.status = URMA_CR_LOC_LEN_ERR;
    backend_->TryBreakConnection(*sock.Get(), cr, true);
    EXPECT_EQ(1, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    EXPECT_FALSE(sock->GetContext()->IsBadPort());
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_CoolingDisabled_BreaksAndRecordsClientWithoutCooling)
{
    auto sock = MakeSocket();
    sock->SetDstIp(0x0a000003);
    sock->SetPathInfo(1, 6);
    urma_cr_t cr{};
    cr.status = URMA_CR_REM_ACCESS_ABORT_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(once()).with(eq(777), eq(SHUT_RD)).will(returnValue(0));
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

    backend_->TryBreakConnection(*sock.Get(), cr, false);
    EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
    EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
    EXPECT_FALSE(sock->GetContext()->IsBadPort());
    EXPECT_EQ(0, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_MissingContext_StillRecordsAndBreaksClient)
{
    auto sock = MakeSocket();
    sock->SetDstIp(0x0a000004);
    sock->SetPathInfo(1, 6);
    sock->context_ = nullptr;
    urma_cr_t cr{};
    cr.status = URMA_CR_LOC_ACCESS_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(once()).with(eq(777), eq(SHUT_RD)).will(returnValue(0));
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

    backend_->TryBreakConnection(*sock.Get(), cr, true);
    EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
    EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
    EXPECT_EQ(1, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_AcceptSocket_DoesNotRecordPathOrBrokenConnection)
{
    auto sock = MakeSocket();
    sock->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    sock->SetDstIp(0x0a000005);
    sock->SetPathInfo(1, 6);
    urma_cr_t cr{};
    cr.status = URMA_CR_ACK_TIMEOUT_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(once()).will(returnValue(0));
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

    backend_->TryBreakConnection(*sock.Get(), cr, true);
    EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
    EXPECT_EQ(0, UrmaJettyPathPool::CooledMask(sock->DstIp()));
    EXPECT_EQ(0u, backend_->TakeBrokenConnId(11));
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, TryBreakConnection_DuplicatedFd_NotifiesWithoutShutdown)
{
    auto sock = MakeSocket();
    sock->SetSocketFlags(URMA_SOCKET_MASK_TCP_DUPED);
    urma_cr_t cr{};
    cr.status = URMA_CR_REM_ACCESS_ABORT_ERR;
    MOCKER_CPP(&LibcApi::shutdown).expects(never());
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

    backend_->TryBreakConnection(*sock.Get(), cr, false);
    EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
    EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
    GlobalMockObject::verify();
}

TEST_F(UrmaBreakConnectionTest, HandleErrorCqe_BreakingStatuses_PreservePathCoolingPolicy)
{
    const struct {
        urma_cr_status_t status;
        uint8_t expected_cooling_mask;
    } cases[] = {
        {URMA_CR_LOC_LEN_ERR, 1},          {URMA_CR_LOC_ACCESS_ERR, 1},        {URMA_CR_ACK_TIMEOUT_ERR, 1},
        {URMA_CR_REM_ACCESS_ABORT_ERR, 0}, {URMA_CR_RNR_RETRY_CNT_EXC_ERR, 1}, {URMA_CR_LOC_DATA_POISON, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        SCOPED_TRACE(static_cast<unsigned>(cases[i].status));
        auto sock = MakeSocket();
        const uint32_t dst_ip = static_cast<uint32_t>(0x0a000100U + i);
        sock->SetDstIp(dst_ip);
        sock->SetPathInfo(1, 6);
        ArraySet<Socket>::GetInstance().OverrideItem(sock->Fd(), sock.Get());
        backend_->EraseBrokenConn(11);
        urma_cr_t cr{};
        cr.status = cases[i].status;
        cr.user_ctx = SenderCRContext{CTRL_DATA_REQUEST, 5, sock->Fd(), sock->CqeGeneration()}.value;
        MOCKER_CPP(&LibcApi::shutdown).expects(once()).will(returnValue(0));
        MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(once()).will(returnValue(0));

        backend_->HandleErrorCqe(&cr, nullptr);
        EXPECT_EQ(SOCK_STAT_BROKEN, sock->State());
        EXPECT_EQ(22u, backend_->TakeBrokenConnId(11));
        EXPECT_EQ(cases[i].expected_cooling_mask, UrmaJettyPathPool::CooledMask(dst_ip));
        EXPECT_FALSE(sock->GetContext()->IsBadPort());
        GlobalMockObject::verify();
    }
}

TEST_F(UrmaBackendTest, HandleCqeIgnoresUnsupportedOrMissingSockets)
{
    urma_cr_t crs[4]{};
    crs[0].status = URMA_CR_SUCCESS;
    crs[0].flag.bs.s_r = 0;
    crs[1].status = URMA_CR_SUCCESS;
    crs[1].flag.bs.s_r = 0;
    crs[1].user_ctx = SenderCRContext{READ_DATA_REQUEST, 1, 777, 0}.value; /* fd 未注册, gen 任意 */
    crs[2].status = URMA_CR_SUCCESS;
    crs[2].opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    crs[3].status = URMA_CR_SUCCESS;
    crs[3].opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    crs[3].user_ctx = SenderCRContext{CTRL_DATA_REQUEST, 0, 778, 0}.value; /* fd 未注册, gen 任意 */
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 4, crs, nullptr));

    urma_cr_t error{};
    error.status = URMA_CR_LOC_OPERATION_ERR;
    backend_->HandleErrorCqe(&error, nullptr);
    error.user_ctx = SenderCRContext{READ_DATA_REQUEST, 1, 779, 0}.value; /* fd 未注册, gen 任意 */
    backend_->HandleErrorCqe(&error, nullptr);
}

TEST_F(UrmaBackendTest, HandleCqeDispatchesValidSocketAndErrorPaths)
{
    constexpr int fd = 777;
    auto urmaSocket = MakeRef<UrmaSocket>(fd);
    urmaSocket->event_fd_ = -1;
    /* 挂空 jetty 通过 CQE 入口 JettyReady() 资源就绪校验: post 由 MOCKER 承接, 不触达真实硬件 */
    auto *dummyJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummyJetty, 0, sizeof(UrmaJetty));
    dummyJetty->ref_count_ = 1;
    auto dedicatedJetty = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummyJetty));
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urmaSocket);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socket.Get());

    MOCKER_CPP(&UrmaSocket::DataReadFinished).expects(once());
    MOCKER_CPP(&UrmaSocket::PostEmptyRecvWorkerRecords).expects(once());

    urma_cr_t crs[3]{};
    crs[0].status = URMA_CR_SUCCESS;
    crs[0].flag.bs.s_r = 0;
    crs[0].user_ctx = SenderCRContext{SHUTDOWN_NOTIFY, 2, fd, urmaSocket->CqeGeneration()}.value;
    crs[1].status = URMA_CR_SUCCESS;
    crs[1].flag.bs.s_r = 0;
    crs[1].user_ctx = SenderCRContext{READ_DATA_REQUEST, 1, fd, urmaSocket->CqeGeneration()}.value;
    crs[2].status = URMA_CR_SUCCESS;
    crs[2].flag.bs.s_r = 1;
    crs[2].opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    crs[2].user_ctx = ReceiverCRContext(0).value;
    WriteImmData imm{CLOSE, 0, 0, fd, urmaSocket->CqeGeneration()};
    crs[2].imm_data = imm.data;
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 3, crs, nullptr));

    urma_cr_t error{};
    error.user_ctx = SenderCRContext{CTRL_DATA_REQUEST, 5, fd, urmaSocket->CqeGeneration()}.value;
    error.status = URMA_CR_LOC_LEN_ERR;
    backend_->HandleErrorCqe(&error, nullptr);
    EXPECT_FALSE(urmaSocket->IsPeerReset());

    error.status = URMA_CR_LOC_OPERATION_ERR;
    backend_->HandleErrorCqe(&error, nullptr);
    EXPECT_TRUE(urmaSocket->IsClosed());
    urmaSocket->jetty_ = nullptr;
    dedicatedJetty = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummyJetty);
}

/* BUG-P3-003 门禁: fd 0 是 POSIX 合法 fd, wire fd 字段(18bit)也允许 0;
 * 池化 WR 的 recv-imm 必须按 imm.fd=0 正常路由, 不得把 0 当"未盖章"哨兵丢弃。 */
TEST_F(UrmaBackendTest, RecvImmediateRoutesFdZero)
{
    constexpr int fd = 0;
    auto urmaSocket = MakeRef<UrmaSocket>(fd);
    urmaSocket->event_fd_ = -1;
    auto *dummyJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummyJetty, 0, sizeof(UrmaJetty));
    dummyJetty->ref_count_ = 1;
    auto dedicatedJetty = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummyJetty));
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urmaSocket);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socket.Get());

    /* 路由命中证据: 分发前置动作恰好执行一次; CLOSE 经 HandleRecvCqe 真实推进对端关闭状态 */
    MOCKER_CPP(&UrmaSocket::PostEmptyRecvWorkerRecords).expects(once());

    urma_cr_t cr{};
    cr.status = URMA_CR_SUCCESS;
    cr.flag.bs.s_r = 1;                              /* receiver side */
    cr.opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    cr.user_ctx = 0;                                 /* pool WR: 走 imm.fd 路由 */
    WriteImmData imm{CLOSE, 0, 0, fd, urmaSocket->CqeGeneration()};
    cr.imm_data = imm.data;
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 1, &cr, nullptr));

    urmaSocket->jetty_ = nullptr;
    dedicatedJetty = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummyJetty);
}

/* 世代号校验负向用例: gen 不匹配(CqeGeneration()+1)的晚到 CQE 必须在有效分发点
 * (read-done / recv-imm)被丢弃; ctrl 类发送 CQE 无本地副作用, 走兜底 continue。
 * 防止后续重构误删校验或调换顺序。 */
TEST_F(UrmaBackendTest, HandleCqeDropsStaleGenerationCqes)
{
    constexpr int fd = 778;
    auto urmaSocket = MakeRef<UrmaSocket>(fd);
    urmaSocket->event_fd_ = -1;
    /* 挂空 jetty: recv-imm/read-done 分支先过 JettyReady 再做世代比对 */
    auto *dummyJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummyJetty, 0, sizeof(UrmaJetty));
    dummyJetty->ref_count_ = 1;
    auto dedicatedJetty = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummyJetty));
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urmaSocket);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socket.Get());

    const auto staleGen = static_cast<uint8_t>(urmaSocket->CqeGeneration() + 1);

    /* 两个 never 期望: read-done / recv-imm 任一分支漏做世代校验, TearDown 的 verify 即失败。
     * crs[2] 的 SHUTDOWN 走兜底丢弃, 同时反向验证它不会被误路由到 read-done 触发 DataReadFinished。 */
    MOCKER_CPP(&UrmaSocket::DataReadFinished).expects(never());
    MOCKER_CPP(&UrmaSocket::PostEmptyRecvWorkerRecords).expects(never());

    urma_cr_t crs[3]{};
    /* read-done 分支: gen 不匹配丢弃 */
    crs[0].status = URMA_CR_SUCCESS;
    crs[0].flag.bs.s_r = 0;
    crs[0].user_ctx = SenderCRContext{READ_DATA_REQUEST, 1, fd, staleGen}.value;
    /* recv-imm 分支: gen 不匹配丢弃 (先通过 JettyReady 才轮到世代比对) */
    crs[1].status = URMA_CR_SUCCESS;
    crs[1].flag.bs.s_r = 1;
    crs[1].opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    crs[1].user_ctx = ReceiverCRContext(0).value;
    WriteImmData imm{CLOSE, 0, 0, fd, staleGen};
    crs[1].imm_data = imm.data;
    /* SHUTDOWN 发送 CQE: 零 payload SEND_IMM 无本地副作用, 无论 gen 是否匹配都走兜底
     * continue; 此处用 staleGen 反向验证它不会被误路由到 read-done 分支。 */
    crs[2].status = URMA_CR_SUCCESS;
    crs[2].flag.bs.s_r = 0;
    crs[2].opcode = URMA_CR_OPC_SEND_WITH_IMM;
    crs[2].user_ctx = SenderCRContext{SHUTDOWN_NOTIFY, 2, fd, staleGen}.value;
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 3, crs, nullptr));

    /* 错误 CQE 分支: gen 不匹配丢弃, 不推进 socket 状态 */
    urma_cr_t staleErr{};
    staleErr.status = URMA_CR_LOC_LEN_ERR;
    staleErr.user_ctx = SenderCRContext{CTRL_DATA_REQUEST, 5, fd, staleGen}.value;
    backend_->HandleErrorCqe(&staleErr, nullptr);
    EXPECT_FALSE(urmaSocket->IsPeerReset());
    EXPECT_FALSE(urmaSocket->IsClosed());

    urmaSocket->jetty_ = nullptr;
    dedicatedJetty = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummyJetty);
}

/* per-fd epoch 位宽回归用例: 同一 fd 连续复用 256 次跨过 gen 位宽后,
 * CqeGeneration() 必须仍落在 [0,256) 且与 SenderCRContext 盖章值一致 ——
 * 否则盖章值回绕而比对值不回绕, 该 fd 上所有 CQE 被误判陈旧, 连接静默挂死 */
TEST_F(UrmaBackendTest, CqeGenerationStaysWithinEightBitsAcrossFdReuse)
{
    constexpr int fd = 779;
    Ref<UrmaSocket> sock;
    for (int i = 0; i < 256; ++i) {
        sock = MakeRef<UrmaSocket>(fd);
        ASSERT_LT(sock->CqeGeneration(), 256) << "reuse round " << i;
    }
    /* 跨过 256 后: 盖章(构造内掩码)与比对(getter)两侧位宽一致 */
    auto stamped = SenderCRContext{CTRL_DATA_REQUEST, 0, fd, sock->CqeGeneration()};
    EXPECT_EQ(stamped.gen, sock->CqeGeneration());
    /* 分发比对通过: 用当前世代构造的 CQE 可正常分发(read-done 分支) */
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(sock);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socket.Get());
    sock->event_fd_ = -1;
    auto *dummyJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummyJetty, 0, sizeof(UrmaJetty));
    dummyJetty->ref_count_ = 1;
    auto dedicatedJetty = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummyJetty));
    sock->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty);
    MOCKER_CPP(&UrmaSocket::DataReadFinished).expects(once());
    urma_cr_t cr{};
    cr.status = URMA_CR_SUCCESS;
    cr.flag.bs.s_r = 0;
    cr.user_ctx = SenderCRContext{READ_DATA_REQUEST, 1, fd, sock->CqeGeneration()}.value;
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 1, &cr, nullptr));
    sock->jetty_ = nullptr;
    dedicatedJetty = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummyJetty);
}

TEST_F(UrmaBackendTest, FactoryCreatesAllOperationObjects)
{
    auto urmaSocket = MakeRef<UrmaSocket>(55);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urmaSocket);
    DataTxOps *tx = nullptr;
    DataRxOps *rx = nullptr;
    AcceptorOps *acceptor = nullptr;
    ConnectorOps *connector = nullptr;
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateTxOps(SocketProtocol::URMA, socket, tx));
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateRxOps(SocketProtocol::URMA, socket, rx));
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateAcceptorOps(SocketProtocol::URMA, socket, acceptor));
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateConnectorOps(SocketProtocol::URMA, socket, connector));
    delete tx;
    delete rx;
    delete acceptor;
    delete connector;
    SocketPtr out;
    EXPECT_EQ(UBS_OK, backend_->CreateSocket(1, SocketProtocol::URMA, out));
}

TEST_F(UrmaBackendTest, ObjectPoolsInitializeAndUninitialize)
{
    EXPECT_EQ(UBS_OK, backend_->InitObjectPool());
    backend_->UnInitObjectPool();
}

TEST_F(UrmaBackendTest, InitReturnsImmediatelyWhenAlreadyInitialized)
{
    backend_->inited_ = true;
    EXPECT_EQ(UBS_OK, backend_->Init(false));
}

TEST_F(UrmaBackendTest, InitUrmaOnlyRunsCoreStages)
{
    MOCKER_CPP(&UrmaBackend::LoadUrmaApi).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitUrma).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));

    EXPECT_EQ(UBS_OK, backend_->Init(true));
    EXPECT_TRUE(backend_->init_urma_only_);
    EXPECT_FALSE(backend_->inited_);
}

TEST_F(UrmaBackendTest, InitCleansUpWhenCoreStagesFail)
{
    MOCKER_CPP(&UrmaBackend::LoadUrmaApi).expects(once()).will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    MOCKER_CPP(&UrmaBackend::UnInitInner).expects(once());
    EXPECT_EQ(UBS_ERROR, backend_->Init(true));
}

TEST_F(UrmaBackendTest, InitCleansUpWhenUrmaInitFails)
{
    MOCKER_CPP(&UrmaBackend::LoadUrmaApi).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitUrma).expects(once()).will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    MOCKER_CPP(&UrmaBackend::UnInitInner).expects(once());
    EXPECT_EQ(UBS_ERROR, backend_->Init(true));
}

TEST_F(UrmaBackendTest, FullInitRunsAllUpperLayerStages)
{
    backend_->urma_inited_ = true;
    MOCKER_CPP(&UrmaBackend::InitContextPool).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitPollerSet).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitIoBufPool).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitConnBufPool).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitJettyPool).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitObjectPool).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    MOCKER_CPP(&UrmaBackend::InitKeepAliveManager).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));

    EXPECT_EQ(UBS_OK, backend_->Init(false));
    EXPECT_TRUE(backend_->inited_);
    backend_->UnInit();
}

TEST_F(UrmaBackendTest, FullInitCleansUpForEveryFailedUpperLayerStage)
{
    /* 非 noexcept 成员指针可同时承接 noexcept 阶段和 InitKeepAliveManager（非 noexcept）。
     * 顺序必须与 UrmaBackend::Init 一致：ContextPool -> PollerSet -> IoBufPool -> ConnBufPool
     * -> JettyPool -> ObjectPool -> KeepAliveManager */
    using InitStage = ock::ubs::Result (UrmaBackend::*)();
    const InitStage stages[] = {&UrmaBackend::InitContextPool,     &UrmaBackend::InitPollerSet,
                                &UrmaBackend::InitIoBufPool,       &UrmaBackend::InitConnBufPool,
                                &UrmaBackend::InitJettyPool,       &UrmaBackend::InitObjectPool,
                                &UrmaBackend::InitKeepAliveManager};
    for (auto failedStage : stages) {
        backend_->urma_inited_ = true;
        for (auto stage : stages) {
            auto builder = MOCKER_CPP(stage).expects(once());
            builder.will(returnValue(static_cast<int32_t>(stage == failedStage ? UBS_ERROR : UBS_OK)));
            if (stage == failedStage) {
                break;
            }
        }
        MOCKER_CPP(&UrmaBackend::UnInitInner).expects(once());
        EXPECT_EQ(UBS_ERROR, backend_->Init(false));
        GlobalMockObject::verify();
        CloseDevNullFd();
    }
}

TEST_F(UrmaBackendTest, UnInitAndInnerDispatchCleanupInReverseOrder)
{
    backend_->UnInit();

    backend_->inited_ = true;
    MOCKER_CPP(&UrmaBackend::ClearPendingClose).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitInner).expects(once());
    backend_->UnInit();
    EXPECT_FALSE(backend_->inited_);

    GlobalMockObject::verify();
    backend_->init_urma_only_ = false;
    MOCKER_CPP(&UrmaBackend::UnInitPollerSet).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitObjectPool).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitIoBufPool).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitJettyPool).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitContextPool).expects(once());
    MOCKER_CPP(&UrmaBackend::UnInitUrma).expects(once());
    MOCKER_CPP(&UrmaBackend::UnLoadUrmaApi).expects(once());
    backend_->UnInitInner();
}

TEST_F(UrmaBackendTest, JettyPoolInitializationRejectsNullContextPool)
{
    /* UrmaDedicatedJettyPool::Init is a virtual override; mockcpp cannot patch a vtable slot
     * (JmpOnlyApiHook reads/writes code), so only the null dependency branch is exercised here. */
    backend_->context_pool_ = nullptr;
    EXPECT_EQ(UBS_ERROR, backend_->InitJettyPool());
    EXPECT_EQ(nullptr, backend_->jetty_pool_.Get());
}

TEST_F(UrmaBackendTest, PollerSetInitializationHandlesFailureAndSuccess)
{
    backend_->context_pool_ = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaAggPollerSet::Init).stubs().will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    EXPECT_EQ(UBS_ERROR, backend_->InitPollerSet());
    EXPECT_EQ(nullptr, backend_->poller_set_.Get());

    GlobalMockObject::verify();
    MOCKER_CPP(&UrmaAggPollerSet::Init).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
    EXPECT_EQ(UBS_OK, backend_->InitPollerSet());
    ASSERT_NE(nullptr, backend_->poller_set_.Get());
    MOCKER_CPP(&UrmaAggPollerSet::UnInit).stubs();
    backend_->UnInitPollerSet();
}

TEST_F(UrmaBackendTest, IoBufferPoolInitializationHandlesFailureAndSuccess)
{
    using InitWithOptions = ock::ubs::Result (UrmaIoBufferPool::*)(const allocator::FixedAllocatorOptions &,
                                                                   const UrmaContextPoolPtr &) noexcept;
    backend_->context_pool_ = MakeRef<UrmaContextPool>();
    MOCKER_CPP((static_cast<InitWithOptions>(&UrmaIoBufferPool::init)))
        .stubs()
        .will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    EXPECT_EQ(UBS_ERROR, backend_->InitIoBufPool());

    GlobalMockObject::verify();
    MOCKER_CPP((static_cast<InitWithOptions>(&UrmaIoBufferPool::init)))
        .stubs()
        .will(returnValue(static_cast<int32_t>(UBS_OK)));
    EXPECT_EQ(UBS_OK, backend_->InitIoBufPool());
    ASSERT_NE(nullptr, backend_->io_buff_pool_.Get());
    EXPECT_EQ(backend_->io_buff_pool_.Get(), g_zcopy_allocator);
    MOCKER_CPP(&UrmaIoBufferPool::un_init).stubs();
    backend_->UnInitIoBufPool();
    EXPECT_EQ(nullptr, backend_->io_buff_pool_.Get());
}

TEST_F(UrmaBackendTest, ContextPoolUninitReleasesStoredPool)
{
    backend_->context_pool_ = MakeRef<UrmaContextPool>();
    MOCKER_CPP(&UrmaContextPool::UnInit).stubs();
    backend_->UnInitContextPool();
    EXPECT_EQ(nullptr, backend_->context_pool_.Get());
}

TEST_F(UrmaBackendTest, HandleCqe_SameFdReadDoneBatch_UsesSocketCache)
{
    constexpr int fd = 777;
    auto urmaSocket = MakeRef<UrmaSocket>(fd);
    urmaSocket->event_fd_ = -1;
    auto *dummyJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummyJetty, 0, sizeof(UrmaJetty));
    dummyJetty->ref_count_ = 1;
    auto dedicatedJetty = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummyJetty));
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicatedJetty);
    SocketPtr socket = RefConvert<UrmaSocket, Socket>(urmaSocket);
    ArraySet<Socket>::GetInstance().OverrideItem(fd, socket.Get());

    MOCKER_CPP(&UrmaSocket::DataReadFinished).expects(exactly(4));

    urma_cr_t crs[4]{};
    for (int i = 0; i < 4; ++i) {
        crs[i].status = URMA_CR_SUCCESS;
        crs[i].flag.bs.s_r = 0;
        crs[i].user_ctx = SenderCRContext{READ_DATA_REQUEST, static_cast<uint32_t>(i + 1), fd,
                                          urmaSocket->CqeGeneration()}
                             .value;
    }
    EXPECT_EQ(UBS_OK, backend_->HandleCqe(0, 4, crs, nullptr));

    urmaSocket->jetty_ = nullptr;
    dedicatedJetty = nullptr;
    free(dummyJetty);
}

TEST_F(UrmaBackendTest, KeepAliveErrorCqeReleasesCtrlSlot)
{
    auto sock = MakeRef<UrmaSocket>(777);
    sock->event_fd_ = -1;
    sock->create_type_ = SOCK_CREATE_TYPE_CONNECT;
    sock->conn_buf_size_ = 64 * 1024;
    sock->send_buf_ = UrmaSockBufPtr(new UrmaSockRingBuf(64 * 1024));
    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    auto device = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
    sock->context_ = MakeRef<UrmaContext>(nullptr, device, urma_eid_info_t{});
    ArraySet<Socket>::GetInstance().OverrideItem(sock->Fd(), sock.Get());
    ASSERT_EQ(0u, sock->send_buf_->Used());

    urma_cr_t cr{};
    cr.status = URMA_CR_LOC_LEN_ERR;
    cr.user_ctx = SenderCRContext{KEEP_ALIVE_PROBE, 0, sock->Fd(), sock->CqeGeneration()}.value;
    MOCKER_CPP(&LibcApi::shutdown).expects(never());
    MOCKER_CPP(&UrmaSocket::NotifySocketReadable).expects(never());

    backend_->HandleErrorCqe(&cr, nullptr);
    EXPECT_EQ(0u, sock->send_buf_->Used()); /* 零 payload keepalive: 错误完成不留下控制槽占用 */
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, sock->State()); /* 探测 WR 失败只告警, 不升级为断链 */
    EXPECT_FALSE(sock->IsPeerReset());
    GlobalMockObject::verify();
}
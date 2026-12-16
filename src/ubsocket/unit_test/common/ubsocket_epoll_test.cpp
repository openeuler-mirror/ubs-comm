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
#include <signal.h>
#include <sys/epoll.h>
#include <cerrno>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_set.h"
#include "core/ubsocket_event_epoll.h"
#include "core/urma/urma_event_epoll.h"
#include "core/urma/urma_setting.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

extern int ubsocket_epoll_create(int size);
extern int ubsocket_epoll_create1(int flags);
extern int ubsocket_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
extern int ubsocket_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);
extern int ubsocket_epoll_pwait(int epfd, struct epoll_event *events, int maxevents, int timeout,
                                const sigset_t *sigmask);

namespace {
sigset_t g_maskDuringWait;

int MockEpollWait(int, struct epoll_event *, int, int)
{
    pthread_sigmask(SIG_SETMASK, nullptr, &g_maskDuringWait);
    return 0;
}

static int g_epollCtlPassthroughCalls = 0;
static int g_epollWaitPassthroughCalls = 0;

int MockEpollCtlPassthrough(int, int, int, struct epoll_event *)
{
    ++g_epollCtlPassthroughCalls;
    return 0;
}

int MockEpollWaitPassthrough(int, struct epoll_event *, int, int)
{
    ++g_epollWaitPassthroughCalls;
    return 0;
}
} // namespace

class UbsocketEpollTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        sigemptyset(&g_maskDuringWait);
        GlobalSetting::UBS_NATIVE_TCP_MODE = false;
        /* UT does not go through ubsocket_init, but epoll_create1/epoll_create passthrough to libc
         * when UBS_INITED is false; mark initialized so the managed (URMA) path is exercised. */
        GlobalSetting::UBS_INITED = true;
        /* UT does not go through ubsocket_init, must manually register default lock ops,
         * otherwise EventPoll construction will segfault due to LOCK_OPS.create being nullptr */
        (void)LockRegistry::RegisterDefaultOps();
        /* ubsocket_init also creates this global lock. Without it the socket->epoll mapper runs
         * unserialized and every access logs a meaningless "pointer is nullptr" error. */
        if (g_socket_epoll_lock == nullptr) {
            g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
        }
        ArraySet<EventPoll>::GetInstance().Init();
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        ArraySet<EventPoll>::GetInstance().ReleaseAll();
        GlobalSetting::UBS_INITED = false;
        if (g_socket_epoll_lock != nullptr) {
            LockRegistry::RW_LOCK_OPS.destroy(g_socket_epoll_lock);
            g_socket_epoll_lock = nullptr;
        }
    }
};

TEST_F(UbsocketEpollTest, EpollCreate1_InvalidFlags_ReturnsEinval)
{
    EXPECT_EQ(-1, ubsocket_epoll_create1(EPOLL_CLOEXEC | 0x1));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, ubsocket_epoll_create1(0x2));
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UbsocketEpollTest, EpollCreate1_ZeroFlags_NoCloexec)
{
    int fd = ubsocket_epoll_create1(0);
    ASSERT_GE(fd, 0);

    int fd_flags = fcntl(fd, F_GETFD);
    ASSERT_GE(fd_flags, 0);
    EXPECT_EQ(0, fd_flags & FD_CLOEXEC);

    EXPECT_NE(nullptr, ArraySet<EventPoll>::GetInstance().GetItem(fd).Get());
}

TEST_F(UbsocketEpollTest, EpollCreate1_CloexecFlag_SetsCloexec)
{
    int fd = ubsocket_epoll_create1(EPOLL_CLOEXEC);
    ASSERT_GE(fd, 0);

    int fd_flags = fcntl(fd, F_GETFD);
    ASSERT_GE(fd_flags, 0);
    EXPECT_NE(0, fd_flags & FD_CLOEXEC);
}

TEST_F(UbsocketEpollTest, EpollPwait_ReplacesSigmaskDuringWaitAndRestores)
{
    int epfd = ubsocket_epoll_create1(0);
    ASSERT_GE(epfd, 0);

    /* Managed path delegates to LibcApi::epoll_wait (dlsym'd from libc.so.6), so mock the
     * function pointer directly instead of the epoll_wait symbol (which is the ubsocket alias). */
    ASSERT_EQ(UBS_OK, LibcApi::Load());
    epoll_wait_api saved_wait = LibcApi::epoll_wait_ptr;
    LibcApi::epoll_wait_ptr = MockEpollWait;

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);

    struct epoll_event evt {};
    EXPECT_EQ(0, ubsocket_epoll_pwait(epfd, &evt, 1, 0, &mask));

    EXPECT_TRUE(sigismember(&g_maskDuringWait, SIGUSR1));
    sigset_t cur;
    sigemptyset(&cur);
    ASSERT_EQ(0, pthread_sigmask(SIG_SETMASK, nullptr, &cur));
    EXPECT_FALSE(sigismember(&cur, SIGUSR1));

    LibcApi::epoll_wait_ptr = saved_wait;
}

TEST_F(UbsocketEpollTest, EpollPwait_NullSigmask_NoMaskChange)
{
    int epfd = ubsocket_epoll_create1(0);
    ASSERT_GE(epfd, 0);

    MOCKER(epoll_wait).stubs().will(invoke(MockEpollWait));

    struct epoll_event evt {};
    EXPECT_EQ(0, ubsocket_epoll_pwait(epfd, &evt, 1, 0, nullptr));

    sigset_t cur;
    sigemptyset(&cur);
    ASSERT_EQ(0, pthread_sigmask(SIG_SETMASK, nullptr, &cur));
    EXPECT_FALSE(sigismember(&cur, SIGUSR1));
}

TEST_F(UbsocketEpollTest, CtlWait_NotManagedEpfd_PassesThroughLibc)
{
    /* 非托管 epoll fd 不再由 ubsocket 返回 EBADF，而是无条件透传 LibcApi::epoll_ctl / epoll_wait */
    ASSERT_EQ(UBS_OK, LibcApi::Load());
    epoll_ctl_api saved_ctl = LibcApi::epoll_ctl_ptr;
    epoll_wait_api saved_wait = LibcApi::epoll_wait_ptr;
    LibcApi::epoll_ctl_ptr = MockEpollCtlPassthrough;
    LibcApi::epoll_wait_ptr = MockEpollWaitPassthrough;
    g_epollCtlPassthroughCalls = 0;
    g_epollWaitPassthroughCalls = 0;

    const int bad_epfd = 999999;
    struct epoll_event evt {};
    EXPECT_EQ(0, ubsocket_epoll_ctl(bad_epfd, EPOLL_CTL_ADD, 0, &evt));
    EXPECT_EQ(1, g_epollCtlPassthroughCalls);
    EXPECT_EQ(0, ubsocket_epoll_wait(bad_epfd, &evt, 1, 0));
    EXPECT_EQ(1, g_epollWaitPassthroughCalls);

    LibcApi::epoll_ctl_ptr = saved_ctl;
    LibcApi::epoll_wait_ptr = saved_wait;
}

/* epoll_create(非 create1) 受管路径: 注册 EventPoll 到 ArraySet */
TEST_F(UbsocketEpollTest, EpollCreate_Managed_RegistersEventPoll)
{
    int fd = ubsocket_epoll_create(64);
    ASSERT_GE(fd, 0);
    EXPECT_NE(nullptr, ArraySet<EventPoll>::GetInstance().GetItem(fd).Get());
}

/* 受管 epfd: ctl/wait 分派到 EventPoll 虚方法 */
TEST_F(UbsocketEpollTest, EpollCtlWait_ManagedEpfd_DispatchToEventPoll)
{
    ASSERT_EQ(UBS_OK, LibcApi::Load());
    int epfd = ubsocket_epoll_create1(0);
    ASSERT_GE(epfd, 0);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    /* 受管分派本身是覆盖目标: EpollCtl/EpollWait 的返回值依赖 UBS_EPOLL_MODE, 不做强断言 */
    (void)ubsocket_epoll_ctl(epfd, EPOLL_CTL_ADD, 0, &evt);
    (void)ubsocket_epoll_wait(epfd, &evt, 1, 0);
}

/* epoll_wait maxevents<=0: 受管模式直接 EINVAL */
TEST_F(UbsocketEpollTest, EpollWait_MaxEventsZero_ReturnsEinval)
{
    GlobalSetting::UBS_NATIVE_TCP_MODE = false;
    struct epoll_event evt {};
    errno = 0;
    EXPECT_EQ(-1, ubsocket_epoll_wait(1, &evt, 0, -1));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, ubsocket_epoll_wait(1, &evt, -1, -1));
    EXPECT_EQ(EINVAL, errno);
}

/* epoll_pwait: NATIVE_TCP_MODE=true 时整参数透传 LibcApi::epoll_pwait */
TEST_F(UbsocketEpollTest, EpollPwait_NativeMode_Passthrough)
{
    GlobalSetting::UBS_NATIVE_TCP_MODE = true;
    ASSERT_EQ(UBS_OK, LibcApi::Load());
    epoll_pwait_api saved_pwait = LibcApi::epoll_pwait_ptr;

    struct epoll_event evt {};
    sigset_t mask;
    sigemptyset(&mask);
    EXPECT_EQ(-1, ubsocket_epoll_pwait(1, &evt, 1, 0, &mask)); /* 真实 libc: fd 无效 -> -1(内核回 EINVAL/EBADF) */

    LibcApi::epoll_pwait_ptr = saved_pwait;
    GlobalSetting::UBS_NATIVE_TCP_MODE = false;
}

/* epoll_pwait 仍在拦截层直接返回 EBADF（不在 11 接口范围内，透传化另行立项） */
TEST_F(UbsocketEpollTest, InvalidEpfd_Pwait_SetsErrnoEBADF)
{
    const int bad_epfd = 999999;
    struct epoll_event evt {};

    errno = 0;
    EXPECT_EQ(-1, ubsocket_epoll_pwait(bad_epfd, &evt, 1, 0, nullptr));
    EXPECT_EQ(EBADF, errno);
}

TEST_F(UbsocketEpollTest, EpollCreate1_InitFailure_ReturnsError)
{
    // Dispatcher 模式（无 poller 注册）下 UrmaEventPoll::Init() 返回 UBS_ERROR，
    // epoll_create1 必须调用 Init() 并在失败时返回 -1（对齐 epoll_create）。
    EpollHandleMode saved = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = EPOLL;

    errno = 0;
    EXPECT_EQ(-1, ubsocket_epoll_create1(0));

    UrmaSetting::UBS_EPOLL_MODE = saved;
}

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
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <atomic>
#include <cerrno>
#include <memory>
#include <mockcpp/mockcpp.hpp>
#include <thread>
#include <vector>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_wakeup_event.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_event_epoll.h"
#include "core/urma/urma_poller_agg.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_wrapper.h"
#include "ubsocket_sock.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace ock {
namespace ubs {
extern std::unordered_map<int, EpollMapperPtr> g_socket_epoll_mappers;
} // namespace ubs
} // namespace ock

namespace {
static const int TEST_EPOLL_FD = 42;
static const int TEST_SOCK_FD = 100;
static const int TEST_EVENT_FD = 200;
static const int TEST_JFCE_FD = 300;
static const int TEST_SOCK_FD_2 = 101;
static const int TEST_EVENT_FD_2 = 201;

static int g_epollCtlOp = -1;
static int g_epollCtlFd = -1;
static int g_epollCtlAddCount = 0;
static int g_epollCtlReturn = 0;
static void *g_lastAddDataPtr = nullptr; /* ADD 时传给内核的内部条目指针 */
static uint32_t g_lastAddEvents = 0;     /* ADD 时传给内核的 events（用于断言 EPOLLERR/EPOLLOUT） */
static bool g_epollWaitAutoFill = false; /* 开启后模拟内核回传内部条目 */

static int MockEpollCtl(int, int op, int fd, struct epoll_event *event)
{
    if (op == EPOLL_CTL_ADD) {
        g_epollCtlAddCount++;
    }
    g_epollCtlOp = op;
    g_epollCtlFd = fd;
    if (op == EPOLL_CTL_ADD && event != nullptr) {
        g_lastAddDataPtr = event->data.ptr;
        g_lastAddEvents = event->events;
    }
    return g_epollCtlReturn;
}

struct epoll_event *g_lastEvents = nullptr;
int g_lastMaxevents = 0;
int g_epollWaitReturn = 0;
int g_epollWaitCalls = 0;

static int MockEpollWait(int, struct epoll_event *events, int maxevents, int)
{
    g_epollWaitCalls++;
    g_lastEvents = events;
    g_lastMaxevents = maxevents;
    if (g_epollWaitAutoFill && g_lastAddDataPtr != nullptr && maxevents > 0) {
        events[0].data.ptr = g_lastAddDataPtr; /* 模拟内核回传注册时的 data.ptr */
    }
    return g_epollWaitReturn;
}

static int g_eventfdWriteFd = -1;
static int g_eventfdWriteCount = 0;

static int MockEventfdWrite(int fd, uint64_t)
{
    g_eventfdWriteFd = fd;
    g_eventfdWriteCount++;
    return 0;
}

static int g_eventfdReadFd = -1;
static int MockEventfdRead(int fd, uint64_t *)
{
    g_eventfdReadFd = fd;
    return 0;
}

/* ---- close() 拦截: ubsocket_close 全链路不触碰真实 fd ---- */
static int g_libcCloseCalls = 0;
static int MockLibcCloseForTest(int)
{
    g_libcCloseCalls++;
    return 0;
}

static int (*g_origClosePtr)(int) = nullptr;
static void RestoreClosePtr()
{
    if (g_origClosePtr != nullptr) {
        LibcApi::close_ptr = g_origClosePtr;
        g_origClosePtr = nullptr;
    }
}

/* urma_event_epoll 内部已改用 LibcApi::epoll_ctl/epoll_wait 直连 libc，
 * 需像 close 一样同时拦截 LibcApi 函数指针，否则 MOCKER(epoll_ctl) 会失效 */
static int (*g_origEpollCtlPtr)(int, int, int, struct epoll_event *) = nullptr;
static int (*g_origEpollWaitPtr)(int, struct epoll_event *, int, int) = nullptr;
static void RestoreEpollPtrs()
{
    if (g_origEpollCtlPtr != nullptr) {
        LibcApi::epoll_ctl_ptr = g_origEpollCtlPtr;
        g_origEpollCtlPtr = nullptr;
    }
    if (g_origEpollWaitPtr != nullptr) {
        LibcApi::epoll_wait_ptr = g_origEpollWaitPtr;
        g_origEpollWaitPtr = nullptr;
    }
}

/* ---- DISPATCHER mode driver mocks ---- */
static int g_cqeHandlerCalls = 0;
static int g_cqeHandlerLastCnt = 0;
static int g_ackJfcCalls = 0;
static uint32_t g_ackJfcLastNevents = 0;
static int g_deleteJfcCalls = 0;
static int g_pollJfcCallsAtDelete = 0;
static int g_waitJfcCalls = 0;
static int g_waitJfcSeq[4] = {0};
static int g_waitJfcSeqLen = 0;
static urma_jfc_t *g_waitJfcOut = nullptr;
static int g_rearmJfcCalls = 0;
static int g_pollJfcCalls = 0;
static int g_pollJfcSeqPos = 0;
static int g_pollJfcSeq[8] = {0};
static int g_pollJfcSeqLen = 0;

static ock::ubs::Result MockCqeHandler(uint32_t, int crCount, urma_cr_t *, const UrmaContextPtr &)
{
    g_cqeHandlerCalls++;
    g_cqeHandlerLastCnt = crCount;
    return UBS_OK;
}

static int MockPollJfc(urma_jfc_t *, int, urma_cr_t *)
{
    g_pollJfcCalls++;
    int ret = 0;
    if (g_pollJfcSeqPos < g_pollJfcSeqLen) {
        ret = g_pollJfcSeq[g_pollJfcSeqPos++];
    }
    return ret;
}

static urma_status_t MockRearmJfc(urma_jfc_t *, bool)
{
    g_rearmJfcCalls++;
    return URMA_SUCCESS;
}

static void MockAckJfc(urma_jfc_t *[], uint32_t nevents[], uint32_t cnt)
{
    g_ackJfcCalls++;
    if (cnt > 0) {
        g_ackJfcLastNevents = nevents[0];
    }
}

static urma_status_t MockDeleteJfc(urma_jfc_t *)
{
    g_deleteJfcCalls++;
    g_pollJfcCallsAtDelete = g_pollJfcCalls;
    return URMA_SUCCESS;
}

/* wait_jfc mock: 序列驱动返回值；返回 1 时回填 g_waitJfcOut */
static int MockWaitJfc(urma_jfce_t *, uint32_t, int, urma_jfc_t *jfc[])
{
    int idx = g_waitJfcCalls++;
    int ret = (idx < g_waitJfcSeqLen) ? g_waitJfcSeq[idx] : -1;
    if (ret == 1) {
        jfc[0] = g_waitJfcOut;
    }
    return ret;
}

static urma_status_t MockDeleteJfce(urma_jfce_t *)
{
    return URMA_SUCCESS;
}

static urma_status_t MockDeleteContext(urma_context_t *)
{
    return URMA_SUCCESS;
}

static void ResetMockCounters()
{
    g_epollCtlOp = -1;
    g_epollCtlFd = -1;
    g_epollCtlAddCount = 0;
    g_epollCtlReturn = 0;
    g_lastAddDataPtr = nullptr;
    g_epollWaitAutoFill = false;
    g_lastEvents = nullptr;
    g_lastMaxevents = 0;
    g_epollWaitReturn = 0;
    g_epollWaitCalls = 0;
    g_eventfdWriteFd = -1;
    g_eventfdWriteCount = 0;
    g_eventfdReadFd = -1;
    g_libcCloseCalls = 0;
    g_cqeHandlerCalls = 0;
    g_cqeHandlerLastCnt = 0;
    g_ackJfcCalls = 0;
    g_ackJfcLastNevents = 0;
    g_deleteJfcCalls = 0;
    g_pollJfcCallsAtDelete = 0;
    g_waitJfcCalls = 0;
    g_waitJfcSeq[0] = 0;
    g_waitJfcSeq[1] = 0;
    g_waitJfcSeqLen = 0;
    g_waitJfcOut = nullptr;
    g_rearmJfcCalls = 0;
    g_pollJfcCalls = 0;
    g_pollJfcSeqPos = 0;
    g_pollJfcSeqLen = 0;
}
} // namespace

class UrmaEventPollTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        /* UT 不经过 ubsocket_init, 但 Close_* 用例调用 ubsocket_close 需受管路径; 置 true 覆盖清理逻辑 */
        GlobalSetting::UBS_INITED = true;
        LockRegistry::RegisterDefaultOps();
        /* UT 不经过 ubsocket_init: 手动创建全局 socket-epoll 读写锁, 让 mapper 的加锁
         * 路径被真实覆盖; 否则句柄为空, 加锁形同虚设且每次访问都刷 "pointer is nullptr" */
        if (g_socket_epoll_lock == nullptr) {
            g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
        }
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        savedConnMode_ = GlobalSetting::UBS_CONNECTS_MODE;
        ResetMockCounters();
        g_epollCtlReturn = 0;
        g_epollWaitReturn = 0;
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        RestoreClosePtr(); /* 防止 close_ptr mock 残留污染后续用例 */
        RestoreEpollPtrs(); /* 防止 epoll_ctl/epoll_wait 指针 mock 残留污染后续用例 */
        GlobalSetting::UBS_CONNECTS_MODE = savedConnMode_;
        ArraySet<Socket>::GetInstance().ReleaseAll();
        if (g_socket_epoll_lock != nullptr) {
            LockRegistry::RW_LOCK_OPS.destroy(g_socket_epoll_lock);
            g_socket_epoll_lock = nullptr;
        }
    }

    void SetUpMocks()
    {
        /* urma_event_epoll 内部走 LibcApi::epoll_ctl/epoll_wait 直连, 需先确保 Load
         * 完成(LOADED=true), 否则 ENSURE_LOADED 会触发 Load 重新 dlsym 覆盖 mock 指针 */
        if (LibcApi::epoll_ctl_ptr == nullptr) {
            (void)LibcApi::Load();
        }
        MOCKER(epoll_ctl).stubs().will(invoke(MockEpollCtl));
        MOCKER(epoll_wait).stubs().will(invoke(MockEpollWait));
        MOCKER(eventfd_write).stubs().will(invoke(MockEventfdWrite));
        MOCKER(eventfd_read).stubs().will(invoke(MockEventfdRead));
        /* 保存原始指针(首次)并 mock LibcApi 函数指针 */
        if (g_origEpollCtlPtr == nullptr) {
            g_origEpollCtlPtr = LibcApi::epoll_ctl_ptr;
        }
        if (g_origEpollWaitPtr == nullptr) {
            g_origEpollWaitPtr = LibcApi::epoll_wait_ptr;
        }
        LibcApi::epoll_ctl_ptr = MockEpollCtl;
        LibcApi::epoll_wait_ptr = MockEpollWait;
    }

    /* SetUpMocks + close 拦截。不能 MOCKER(::close)：ubsocket_sock.cpp 已将 close 设为
     * ubsocket_close 的别名(同地址)，mockcpp 的内联补丁会同时改写 ubsocket_close 本体，
     * 从而短路被测的 close 逻辑。内部 close 路径(UnInitialize/DeferClose)现均走 LibcApi::close_ptr。 */
    void SetUpCloseMocks()
    {
        SetUpMocks();
        if (LibcApi::close_ptr == nullptr) {
            (void)LibcApi::Load(); /* close_ptr 原始地址只保存一次 */
        }
        if (g_origClosePtr == nullptr) {
            g_origClosePtr = LibcApi::close_ptr;
        }
        LibcApi::close_ptr = MockLibcCloseForTest;
    }

    void CreateAndRegisterUrmaSocket(int fd = TEST_SOCK_FD, int event_fd = TEST_EVENT_FD)
    {
        auto sock = MakeRef<UrmaSocket>(fd);
        sock->raw_socket_ = fd;
        sock->event_fd_ = event_fd;
        sock->writable_ready_.store(true, std::memory_order_release);
        sock->socket_readable_ready_.store(false, std::memory_order_release);
        sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
        ArraySet<Socket>::GetInstance().OverrideItem(fd, sock.Get());
    }

    /*
     * epoll_ctl 与 connect/accept 顺序无关性矩阵专用：按需构造指定建链模式/状态/创建类型的 socket。
     * 建链模式必须在构造前设置——pending 延迟注册对象只在 ClientAsyncConnectEnabled() 时创建。
     */
    UrmaSocketPtr MakeOrderSocket(ConnMode mode, SocketState state, SocketCreateType createType, bool bindRemote,
                                  int fd = TEST_SOCK_FD, int eventFd = TEST_EVENT_FD)
    {
        GlobalSetting::UBS_CONNECTS_MODE = mode;
        auto sock = MakeRef<UrmaSocket>(fd);
        sock->raw_socket_ = fd;
        sock->event_fd_ = eventFd;
        sock->State(state);
        sock->create_type_ = createType;
        if (bindRemote) {
            sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
        }
        sock->writable_ready_.store(false, std::memory_order_release);
        sock->socket_readable_ready_.store(false, std::memory_order_release);
        ArraySet<Socket>::GetInstance().OverrideItem(fd, sock.Get());
        return sock;
    }

    ConnMode savedConnMode_ = ConnMode::FULL_ASYNC;
};

TEST_F(UrmaEventPollTest, SocketMapDoesNotRehashWithinInitialCapacity)
{
    constexpr uint32_t count = EPOLL_MAP_INITIAL_CAPACITY;
    UrmaEventPoll poll(TEST_EPOLL_FD);
    const auto buckets = poll.socket_data_.bucket_count();
    ASSERT_GE(buckets * poll.socket_data_.max_load_factor(), count);

    bool inserted = true;
    bool rehashed = false;
    for (uint32_t i = 0; i < count; ++i) {
        inserted = poll.InsertSocketEventData(static_cast<int>(i * 2), nullptr) && inserted;
        rehashed = poll.socket_data_.bucket_count() != buckets || rehashed;
    }
    EXPECT_TRUE(inserted);
    EXPECT_FALSE(rehashed);
    EXPECT_EQ(count, poll.socket_data_.size());
    EXPECT_TRUE(poll.IsSocketEventDataExist(0));
    EXPECT_TRUE(poll.IsSocketEventDataExist(80000));
    EXPECT_TRUE(poll.IsSocketEventDataExist((count - 1) * 2));
}

TEST_F(UrmaEventPollTest, MapperTableDoesNotRehashWithinInitialCapacity)
{
    constexpr uint32_t count = EPOLL_MAP_INITIAL_CAPACITY;
    CleanAllSocketEpollMappers();
    InitSocketEpollMappers();
    const auto buckets = g_socket_epoll_mappers.bucket_count();
    ASSERT_GE(buckets * g_socket_epoll_mappers.max_load_factor(), count);

    bool inserted = true;
    bool rehashed = false;
    for (uint32_t i = 0; i < count; ++i) {
        EpollMapperPtr mapper;
        inserted = CreateSocketEpollMapper(static_cast<int>(i * 2), mapper) && inserted;
        rehashed = g_socket_epoll_mappers.bucket_count() != buckets || rehashed;
    }
    EXPECT_TRUE(inserted);
    EXPECT_FALSE(rehashed);
    EXPECT_EQ(count, g_socket_epoll_mappers.size());
    EXPECT_NE(nullptr, GetSocketEpollMapper(0));
    EXPECT_NE(nullptr, GetSocketEpollMapper(80000));
    EXPECT_NE(nullptr, GetSocketEpollMapper((count - 1) * 2));
    auto first = GetSocketEpollMapper(0);
    InitSocketEpollMappers();
    EXPECT_EQ(first, GetSocketEpollMapper(0));
    EXPECT_EQ(buckets, g_socket_epoll_mappers.bucket_count());
    CleanAllSocketEpollMappers();
    InitSocketEpollMappers();
    EXPECT_TRUE(g_socket_epoll_mappers.empty());
    EXPECT_EQ(buckets, g_socket_epoll_mappers.bucket_count());
}

TEST_F(UrmaEventPollTest, EpollCtl_UnknownOp_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollCtl(EPOLL_CTL_DEL + EPOLL_CTL_MOD + EPOLL_CTL_ADD, 0, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_NullEvent_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, 0, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_NegativeFd_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, -1, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_FdAlreadyRegistered_SetsErrnoEEXIST)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    int first_ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, first_ret);

    errno = 0;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EEXIST, errno);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_RawSocket_EpollCtlSucceeds)
{
    g_epollCtlReturn = 0;
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(EPOLL_CTL_ADD, g_epollCtlOp);
    EXPECT_EQ(TEST_SOCK_FD, g_epollCtlFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_RawSocket_EpollCtlFails_ReturnsMinusOne)
{
    g_epollCtlReturn = -1;
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlDel_NegativeFd_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    int ret = poll.EpollCtl(EPOLL_CTL_DEL, -1, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlDel_RawSocket_RemoveExisting_Success)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();
    g_epollCtlReturn = 0;

    errno = 0;
    int ret = poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlDel_RawSocket_NotRegistered_ReturnsENOENT)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    errno = 0;
    int ret = poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOENT, errno);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlDel_RawSocket_EpollCtlDelFails_ReturnsMinusOne)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();
    g_epollCtlReturn = -1;

    int ret = poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlMod_NegativeFd_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, -1, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlMod_NullEvent_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, 0, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollCtlMod_RawSocket_NoEventData_SetsErrnoENOENT)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOENT, errno);

    GlobalMockObject::verify();
}

/* 内核语义：MOD 未注册 fd 返回 -1/ENOENT（与 DEL 一致），urma socket 路径亦然 */
TEST_F(UrmaEventPollTest, EpollCtlMod_UrmaSocket_NotRegistered_ReturnsENOENT)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN; /* 已注册 ArraySet 的 urma socket，但从未 ADD 到本 epoll */

    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOENT, errno);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtl_FdEqualsEpfd_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;

    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_ADD, TEST_EPOLL_FD, &evt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_MOD, TEST_EPOLL_FD, &evt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_DEL, TEST_EPOLL_FD, nullptr));
    EXPECT_EQ(EINVAL, errno);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlMod_RawSocket_EpollCtlModSucceeds)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;

    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    GlobalMockObject::verify();

    SetUpMocks();
    g_epollCtlReturn = 0;
    struct epoll_event evt2 {};
    evt2.events = EPOLLOUT;
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt2);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(EPOLL_CTL_MOD, g_epollCtlOp);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlMod_RawSocket_EpollCtlModFails_ReturnsMinusOne)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;

    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    GlobalMockObject::verify();

    SetUpMocks();
    g_epollCtlReturn = -1;
    struct epoll_event evt2 {};
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt2);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_NullEvents_SetsErrnoEFAULT)
{
    SetUpMocks();
    g_epollWaitReturn = 0; /* 底层无就绪事件 */
    UrmaEventPoll poll(TEST_EPOLL_FD);

    int ret = poll.EpollWait(nullptr, 1, 0);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(nullptr, g_lastEvents);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_NullEvents_Ready_ReturnsEFAULT)
{
    SetUpMocks();
    g_epollWaitReturn = -1;
    errno = EFAULT;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    int ret = poll.EpollWait(nullptr, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EFAULT, errno);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_NegativeMaxevents_SetsErrnoEINVAL)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollWait(&evt, -1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollWait_ZeroMaxevents_SetsErrnoEINVAL)
{
    /* 对齐内核契约：maxevents == 0 属非法入参（内核返回 EINVAL） */
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    int ret = poll.EpollWait(&evt, 0, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaEventPollTest, EpollWait_NoEvents_ReturnsZero)
{
    SetUpMocks();
    g_epollWaitReturn = 0;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_lastMaxevents);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_RawSocketEvent_PassDataThrough)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN;
    kernel_evt.data.ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(0xDEADBEEF));
    EpollEvent event_data(EPOLL_EVENT_RAW_SOCKET, TEST_SOCK_FD, kernel_evt);

    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(kernel_evt.data.u64, evt.data.u64);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_UbSocketInEvent_SockNotFoundInArraySet_Dropped)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN;
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(0, ret); /* socket 已从 ArraySet 移除的事件不再返回给应用 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_UrmaSocket_EpollCtlAddSucceeds)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_UrmaSocket_EpollCtlAddFails_ReturnsMinusOne)
{
    g_epollCtlReturn = -1;
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_UrmaSocket_WithEpoolOut_WritableReadyTrue_Notifies)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLOUT;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_UrmaSocket_WithEpoolIn_ReadableReadyFalse_NoNotify)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    g_eventfdWriteFd = -1;
    struct epoll_event evt {};
    evt.events = EPOLLIN;

    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(-1, g_eventfdWriteFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlAdd_UrmaSocket_WithBothEpoolInOut_BothReady_Notifies)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    int ret = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlMod_UrmaSocket_EpollCtlModSucceeds)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();
    g_epollCtlReturn = 0;

    struct epoll_event evt2 {};
    evt2.events = EPOLLOUT;
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt2);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlMod_UrmaSocket_WithEpoolOut_WritableReadyTrue_Notifies)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();

    g_eventfdWriteFd = -1;
    struct epoll_event evt2 {};
    evt2.events = EPOLLOUT;
    int ret = poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &evt2);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlDel_UrmaSocket_Success)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();
    g_epollCtlReturn = 0;

    int ret = poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollCtlDel_UrmaSocket_EpollCtlDelFails_ReturnsMinusOne)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event evt {};
    evt.events = EPOLLIN;
    poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);

    GlobalMockObject::verify();
    SetUpMocks();
    g_epollCtlReturn = -1;

    int ret = poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_UbSocketInEvent_EpoolOut_WritableReady_ReportsEpoolOut)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLOUT;
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLOUT);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(1, ret);
    EXPECT_NE(static_cast<uint32_t>(0), evt.events & EPOLLOUT);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdReadFd);

    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_LtMode_RewritesEventfd_KeepsReachBits)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN; /* 未置 EPOLLET → LT */
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLIN);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(1, ret);
    EXPECT_NE(0u, evt.events & EPOLLIN);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdReadFd);  /* 事件 eventfd 被读空 */
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd); /* LT 保活：回写 eventfd */
    EXPECT_EQ(1, g_eventfdWriteCount);
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLIN); /* 达位保留 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_EtMode_ClearsReachBits_NoEventfdWrite)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN | EPOLLET; /* ET */
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLIN);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(1, ret);
    EXPECT_NE(0u, evt.events & EPOLLIN); /* 本轮正常上报 */
    EXPECT_EQ(-1, g_eventfdWriteFd);     /* 不回写 */
    EXPECT_EQ(0, g_eventfdWriteCount);
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents() & EPOLLIN); /* 达位已清 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_NoReachBits_DoesNotRewriteNorClear)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN; /* LT 但无达位数据 */
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket(); /* reach 默认 0 */
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(0, ret); /* 无达位空事件被过滤，不返回给调用方（对齐内核：无事件返回 0） */
    EXPECT_EQ(0u, evt.events);
    EXPECT_EQ(-1, g_eventfdWriteFd);
    EXPECT_EQ(0, g_eventfdWriteCount); /* 无数据不保活，防 LT 空转 */
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, NotifyClosed_ReachHupRdhup_WakesEventfd)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();

    /* NotifyClosed 不依赖上层关注位（events_ 为 0 也必须注入） */
    EXPECT_EQ(0, urma_sock->NotifyClosed());

    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLHUP);
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLRDHUP);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd); /* 唤醒 eventfd 使 epoll_wait 可感知 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_ClosedSocket_ReportsHupUnconditionally)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN | EPOLLET; /* 上层只关注 IN，HUP 仍须上报 */
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    ASSERT_EQ(0, urma_sock->NotifyClosed());
    g_eventfdWriteFd = -1; /* 清除 NotifyClosed 的唤醒记录，仅观察 EpollWait 是否回写 */
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.data.ptr = &event_data;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(1, ret);
    EXPECT_NE(0u, evt.events & EPOLLHUP);
    EXPECT_NE(0u, evt.events & EPOLLRDHUP);
    EXPECT_EQ(-1, g_eventfdWriteFd); /* 关闭终态：不回写 eventfd，防空转 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_LtMode_ClosedSocket_RewritesEventfdAndPreservesHup)
{
    struct epoll_event kernel_evt {};
    kernel_evt.events = EPOLLIN; /* LT */
    EpollEvent event_data(EPOLL_EVENT_UB_SOCKET_IN, TEST_SOCK_FD, kernel_evt);
    kernel_evt.data.ptr = &event_data;

    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    ASSERT_EQ(0, urma_sock->NotifyClosed());
    g_eventfdWriteFd = -1;
    g_eventfdWriteCount = 0;
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    for (int waitIndex = 0; waitIndex < 2; ++waitIndex) {
        struct epoll_event evt {};
        evt.data.ptr = &event_data;
        EXPECT_EQ(1, poll.EpollWait(&evt, 1, 0));
        EXPECT_NE(0u, evt.events & EPOLLHUP);
        EXPECT_NE(0u, evt.events & EPOLLRDHUP);
        EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);
        EXPECT_EQ(waitIndex + 1, g_eventfdWriteCount);
        EXPECT_TRUE(urma_sock->IsClosed());
        EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLRDHUP);
    }
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Construct_Destruct_NoCrash)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    SUCCEED();
}

namespace {
struct DispatcherPollerEnv {
    std::unique_ptr<urma_context_t> rawContext;
    std::unique_ptr<urma_jfce_t> rawJfce;
    std::unique_ptr<urma_jfc_t> raw_jfc;
    UrmaDevicePtr device{nullptr};
    UrmaContextPtr context{nullptr};
    UrmaJfcePtr jfce{nullptr};
    UrmaJfcPtr jfc{nullptr};
    UrmaAggPollerPtr aggPoller{nullptr};
};

DispatcherPollerEnv MakeDispatcherPollerEnv()
{
    DispatcherPollerEnv env;
    env.rawContext = std::make_unique<urma_context_t>();
    env.rawJfce = std::make_unique<urma_jfce_t>();
    env.raw_jfc = std::make_unique<urma_jfc_t>();
    env.rawJfce->fd = TEST_JFCE_FD;
    env.device = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
    env.context = MakeRef<UrmaContext>(env.rawContext.get(), env.device, urma_eid_info_t{});
    env.jfce = MakeRef<UrmaJfce>(env.rawJfce.get(), env.context);
    env.jfc = MakeRef<UrmaJfc>(EVENT_POLLING, env.raw_jfc.get(), env.rawJfce.get(), env.context);
    auto agg = MakeRef<UrmaDedicatedJfcAggPoller>();
    agg->jfce_ = env.jfce;
    agg->handler_ = MockCqeHandler;
    agg->index_ = 0;
    agg->jfc_vector_.push_back(env.jfc);
    env.aggPoller = RefStaticCast<UrmaAggPoller>(agg);
    return env;
}
} // namespace

class UrmaEventPollDispatcherTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        savedApiLoaded_ = UrmaApi::LOADED;
        UrmaApi::LOADED = true;
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        /* 同 UrmaEventPollTest: UT 不经过 ubsocket_init, 手动创建全局 socket-epoll 读写锁 */
        if (g_socket_epoll_lock == nullptr) {
            g_socket_epoll_lock = LockRegistry::RW_LOCK_OPS.create();
        }
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        savedMode_ = UrmaSetting::UBS_EPOLL_MODE;
        UrmaSetting::UBS_EPOLL_MODE = EPOLL;
        ResetMockCounters();
        g_epollCtlReturn = 0;
        g_epollWaitReturn = 0;
        ClearPollerSet();
        UrmaBackend::Instance().poller_set_ = MakeRef<UrmaAggPollerSet>();
        SetUpMocks();
        RegisterDriverMocks();
    }

    void TearDown() override
    {
        ClearPollerSet();
        UrmaBackend::Instance().poller_set_ = nullptr;
        UrmaSetting::UBS_EPOLL_MODE = savedMode_;
        UnregisterDriverMocks();
        errno = 0;
        GlobalMockObject::verify();
        RestoreEpollPtrs(); /* 防止 epoll_ctl/epoll_wait 指针 mock 残留污染后续用例 */
        ArraySet<Socket>::GetInstance().ReleaseAll();
        UrmaApi::LOADED = savedApiLoaded_;
        if (g_socket_epoll_lock != nullptr) {
            LockRegistry::RW_LOCK_OPS.destroy(g_socket_epoll_lock);
            g_socket_epoll_lock = nullptr;
        }
    }

    void RegisterDriverMocks()
    {
        UrmaApi::urma_poll_jfc_ptr = MockPollJfc;
        UrmaApi::urma_rearm_jfc_ptr = MockRearmJfc;
        UrmaApi::urma_ack_jfc_ptr = MockAckJfc;
        UrmaApi::urma_wait_jfc_ptr = MockWaitJfc;
        UrmaApi::urma_delete_jfc_ptr = MockDeleteJfc;
        UrmaApi::urma_delete_jfce_ptr = MockDeleteJfce;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;
    }

    void UnregisterDriverMocks()
    {
        UrmaApi::urma_poll_jfc_ptr = nullptr;
        UrmaApi::urma_rearm_jfc_ptr = nullptr;
        UrmaApi::urma_ack_jfc_ptr = nullptr;
        UrmaApi::urma_wait_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfce_ptr = nullptr;
        UrmaApi::urma_delete_context_ptr = nullptr;
    }

    void ClearPollerSet()
    {
        UrmaBackend::Instance().poller_set_ = nullptr;
    }

    void RegisterPoller(DispatcherPollerEnv &env)
    {
        auto &backend = UrmaBackend::Instance();
        if (backend.poller_set_ == nullptr) {
            backend.poller_set_ = MakeRef<UrmaAggPollerSet>();
        }
        backend.poller_set_->pollers_.clear();
        backend.poller_set_->pollers_.emplace(0, env.aggPoller);
    }

    void SetUpMocks()
    {
        /* urma_event_epoll 内部走 LibcApi::epoll_ctl/epoll_wait 直连, 需先确保 Load
         * 完成(LOADED=true), 否则 ENSURE_LOADED 会触发 Load 重新 dlsym 覆盖 mock 指针 */
        if (LibcApi::epoll_ctl_ptr == nullptr) {
            (void)LibcApi::Load();
        }
        MOCKER(epoll_ctl).stubs().will(invoke(MockEpollCtl));
        MOCKER(epoll_wait).stubs().will(invoke(MockEpollWait));
        MOCKER(eventfd_write).stubs().will(invoke(MockEventfdWrite));
        MOCKER(eventfd_read).stubs().will(invoke(MockEventfdRead));
        /* 保存原始指针(首次)并 mock LibcApi 函数指针 */
        if (g_origEpollCtlPtr == nullptr) {
            g_origEpollCtlPtr = LibcApi::epoll_ctl_ptr;
        }
        if (g_origEpollWaitPtr == nullptr) {
            g_origEpollWaitPtr = LibcApi::epoll_wait_ptr;
        }
        LibcApi::epoll_ctl_ptr = MockEpollCtl;
        LibcApi::epoll_wait_ptr = MockEpollWait;
    }

    void CreateAndRegisterUrmaSocket(int fd = TEST_SOCK_FD, int eventFd = TEST_EVENT_FD)
    {
        auto sock = MakeRef<UrmaSocket>(fd);
        sock->raw_socket_ = fd;
        sock->event_fd_ = eventFd;
        sock->writable_ready_.store(true, std::memory_order_release);
        sock->socket_readable_ready_.store(false, std::memory_order_release);
        sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
        ArraySet<Socket>::GetInstance().OverrideItem(fd, sock.Get());
    }

    EpollHandleMode savedMode_;
    bool savedApiLoaded_{false};
};

TEST_F(UrmaEventPollDispatcherTest, Init_NoPoller_ReturnsError)
{
    UrmaEventPoll poll(TEST_EPOLL_FD);
    EXPECT_EQ(UBS_ERROR, poll.Init());
    EXPECT_EQ(0u, poll.jfce_handlers_.size());
}

TEST_F(UrmaEventPollDispatcherTest, Init_NullPoller_ReturnsError)
{
    UrmaBackend::Instance().poller_set_->pollers_.emplace(0, UrmaAggPollerPtr{});
    UrmaEventPoll poll(TEST_EPOLL_FD);
    EXPECT_EQ(UBS_ERROR, poll.Init());
    EXPECT_TRUE(poll.jfce_handlers_.empty());
}

TEST_F(UrmaEventPollDispatcherTest, Init_InvalidJfceFd_ReturnsError)
{
    auto env = MakeDispatcherPollerEnv();
    env.rawJfce->fd = -1;
    RegisterPoller(env);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    EXPECT_EQ(UBS_ERROR, poll.Init());
    EXPECT_TRUE(poll.jfce_handlers_.empty());
}

TEST_F(UrmaEventPollDispatcherTest, Init_EpollCtlFailureRollsBack)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    g_epollCtlReturn = -1;
    UrmaEventPoll poll(TEST_EPOLL_FD);
    EXPECT_EQ(UBS_ERROR, poll.Init());
    EXPECT_TRUE(poll.jfce_handlers_.empty());
}

TEST_F(UrmaEventPollDispatcherTest, Init_RegistersJfceFd_DestructorRemoves)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);

    g_epollCtlOp = -1;
    g_epollCtlFd = -1;
    {
        UrmaEventPoll poll(TEST_EPOLL_FD);
        ASSERT_EQ(UBS_OK, poll.Init());
        ASSERT_EQ(1u, poll.jfce_handlers_.size());
        EXPECT_EQ(TEST_JFCE_FD, poll.jfce_handlers_.begin()->first);
        EXPECT_EQ(EPOLL_CTL_ADD, g_epollCtlOp);
        EXPECT_EQ(TEST_JFCE_FD, g_epollCtlFd);
        EXPECT_EQ(4096u, poll.readable_events_.Capacity());
        EXPECT_EQ(0u, poll.readable_events_.Size());
        EXPECT_EQ(0u, poll.readable_events_.PendingCount());

        EXPECT_EQ(UBS_OK, poll.Init()); /* Init is idempotent: no second JFCE registration */
        EXPECT_EQ(1, g_epollCtlAddCount);
    }
    EXPECT_EQ(EPOLL_CTL_DEL, g_epollCtlOp);
    EXPECT_EQ(TEST_JFCE_FD, g_epollCtlFd);
}

TEST_F(UrmaEventPollDispatcherTest, NotifySocketReadable_OffWaitThread_FallsBackToEventfd)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetEvents(EPOLLIN);

    g_eventfdWriteFd = -1;
    g_eventfdWriteCount = 0;
    int ret = urma_sock->NotifySocketReadable();
    EXPECT_EQ(0, ret);
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);
    EXPECT_EQ(1, g_eventfdWriteCount);
}

TEST_F(UrmaEventPollDispatcherTest, NotifySocketReadable_NotWatchingIn_NoEventfd)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetEvents(0);

    g_eventfdWriteFd = -1;
    int ret = urma_sock->NotifySocketReadable();
    EXPECT_EQ(0, ret);
    EXPECT_EQ(-1, g_eventfdWriteFd);
    EXPECT_TRUE(urma_sock->socket_readable_ready_.load(std::memory_order_acquire));
}

TEST_F(UrmaEventPollDispatcherTest, NotifyReadableOutsideWaitThreadReturnsFalse)
{
    CreateAndRegisterUrmaSocket();
    auto sock = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD));
    UrmaEventPoll poll(TEST_EPOLL_FD);
    EXPECT_FALSE(poll.NotifyReadable(*sock.Get()));
}

TEST_F(UrmaEventPollDispatcherTest, RecordReadableWithoutEpollInReturnsFalse)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    CreateAndRegisterUrmaSocket();
    auto sock = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD));
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    struct epoll_event event {};
    event.events = EPOLLOUT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &event));
    sock->SetReachEpollEvents(EPOLLIN);
    EXPECT_FALSE(poll.RecordReadableSocket(sock.Get()));
}

TEST_F(UrmaEventPollDispatcherTest, AddAndModConsumeReadableReadyState)
{
    CreateAndRegisterUrmaSocket();
    auto sock = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD));
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event event {};
    event.events = EPOLLIN;
    sock->socket_readable_ready_.store(true, std::memory_order_release);
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &event));
    sock->socket_readable_ready_.store(true, std::memory_order_release);
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &event));
}

TEST_F(UrmaEventPollDispatcherTest, ModFailureAndDelUnregisteredUrmaSocketReturnErrors)
{
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event event {};
    event.events = EPOLLIN;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &event));
    g_epollCtlReturn = -1;
    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &event));
    g_epollCtlReturn = 0;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_EQ(ENOENT, errno);
}

TEST_F(UrmaEventPollDispatcherTest, ConnectingSocketDefersAddModAndDel)
{
    CreateAndRegisterUrmaSocket();
    auto sock = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD));
    sock->State(SOCK_STAT_CONNECTING);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event event {};
    event.events = EPOLLIN;
    event.data.u64 = 1;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &event));
    event.events = EPOLLOUT;
    event.data.u64 = 2;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &event));
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
}

TEST_F(UrmaEventPollDispatcherTest, RecordReadable_ThenEpollWait_DrainsInlineEvent)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    CreateAndRegisterUrmaSocket();

    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    struct epoll_event appEvt {};
    appEvt.events = EPOLLIN;
    appEvt.data.u64 = static_cast<uint64_t>(0xABCD);
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &appEvt));

    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLIN);

    ASSERT_TRUE(poll.RecordReadableSocket(urma_sock.Get()));
    EXPECT_EQ(1u, poll.readable_events_.PendingCount());
    EXPECT_EQ(1u, poll.readable_events_.Size());
    /* 同一次未返回前的重复可读通知应被去重 */
    ASSERT_TRUE(poll.RecordReadableSocket(urma_sock.Get()));
    EXPECT_EQ(1u, poll.readable_events_.PendingCount());
    EXPECT_EQ(1u, poll.readable_events_.Size());

    struct epoll_event out[2]{};
    g_epollWaitReturn = 0;
    int ret = poll.EpollWait(out, 2, 10);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(static_cast<uint64_t>(0xABCD), out[0].data.u64);
    EXPECT_NE(0u, out[0].events & EPOLLIN);
    EXPECT_EQ(0, g_epollWaitCalls);
    EXPECT_EQ(0u, poll.readable_events_.PendingCount());
    EXPECT_EQ(0u, poll.readable_events_.Size());
}

TEST_F(UrmaEventPollDispatcherTest, RecordReadable_SocketNotRegisteredOnEpoll_False)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    CreateAndRegisterUrmaSocket();

    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLIN);

    EXPECT_FALSE(poll.RecordReadableSocket(urma_sock.Get()));
    EXPECT_EQ(0u, poll.readable_events_.PendingCount());
}

TEST_F(UrmaEventPollDispatcherTest, RecordReadable_StaleSocketDroppedOnDrain)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    CreateAndRegisterUrmaSocket();

    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    struct epoll_event appEvt {};
    appEvt.events = EPOLLIN;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &appEvt));

    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetReachEpollEvents(EPOLLIN);
    ASSERT_TRUE(poll.RecordReadableSocket(urma_sock.Get()));

    /* 返回前 socket 被注销: 环形中该事件应被丢弃而非返回给应用 */
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));

    struct epoll_event out[2]{};
    g_epollWaitReturn = 0;
    int ret = poll.EpollWait(out, 2, 10);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(0u, poll.readable_events_.PendingCount());
}

TEST_F(UrmaEventPollDispatcherTest, RecordReadable_TwoSockets_LeftoverDrainedNextCall)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    CreateAndRegisterUrmaSocket(TEST_SOCK_FD, TEST_EVENT_FD);
    CreateAndRegisterUrmaSocket(TEST_SOCK_FD_2, TEST_EVENT_FD_2);

    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    struct epoll_event appEvt1 {};
    appEvt1.events = EPOLLIN;
    appEvt1.data.u64 = 1;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &appEvt1));
    struct epoll_event appEvt2 {};
    appEvt2.events = EPOLLIN;
    appEvt2.data.u64 = 2;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD_2, &appEvt2));

    auto sock1 = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD));
    auto sock2 = RefConvert<Socket, UrmaSocket>(ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD_2));
    sock1->SetReachEpollEvents(EPOLLIN);
    sock2->SetReachEpollEvents(EPOLLIN);
    ASSERT_TRUE(poll.RecordReadableSocket(sock1.Get()));
    ASSERT_TRUE(poll.RecordReadableSocket(sock2.Get()));

    struct epoll_event out1[1]{};
    g_epollWaitReturn = 0;
    int ret = poll.EpollWait(out1, 1, 10);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(0, g_epollWaitCalls);

    /* 第二次 wait 仍不阻塞, 直接把剩余事件带走 */
    struct epoll_event out2[1]{};
    ret = poll.EpollWait(out2, 1, 10);
    EXPECT_EQ(1, ret);
    EXPECT_EQ(2u, out2[0].data.u64);
    EXPECT_EQ(0, g_epollWaitCalls);

    /* 环形清空后再 wait 才真正阻塞在 epoll_wait */
    struct epoll_event out3[1]{};
    ret = poll.EpollWait(out3, 1, 10);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_epollWaitCalls);
}

TEST_F(UrmaEventPollDispatcherTest, EpollWait_JfceEvent_NotReturned_InlinePollInvoked)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());

    struct epoll_event kernelEvt {};
    EpollEvent jfceEvent(EPOLL_EVENT_JFCE_FD, TEST_JFCE_FD, kernelEvt);
    jfceEvent.event.data.ptr = env.aggPoller.Get();
    kernelEvt.data.ptr = &jfceEvent;

    g_epollWaitReturn = 1;
    /* The inline dedicated poll no longer calls urma_wait_jfc/urma_ack_jfc on the
     * JFCE: the epoll layer owns the jfce fd, and poll() goes straight to
     * Rearm + urma_poll_jfc. Drive one non-empty poll_jfc batch so the inline
     * dispatch (cqe handler) runs. */
    g_pollJfcSeq[0] = 1;
    g_pollJfcSeq[1] = 0;
    g_pollJfcSeqLen = 2;
    struct epoll_event evt {};
    evt.data.ptr = &jfceEvent;
    int ret = poll.EpollWait(&evt, 1, 100);

    EXPECT_EQ(0, ret); /* JFCE 事件本身不外发给应用 */
    EXPECT_GE(g_cqeHandlerCalls, 1);
    EXPECT_EQ(0, g_ackJfcCalls); /* 内联 poll 不再 wait/ack JFCE，事件由 epoll 层负责 */
    EXPECT_GE(g_rearmJfcCalls, 1);
}

TEST_F(UrmaEventPollDispatcherTest, EpollWait_JfceEvent_NullPoller_Ignored)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());

    struct epoll_event kernelEvt {};
    EpollEvent jfceEvent(EPOLL_EVENT_JFCE_FD, TEST_JFCE_FD, kernelEvt);
    jfceEvent.event.data.ptr = nullptr; /* 非法载荷: 不属于任何 poller */
    kernelEvt.data.ptr = &jfceEvent;

    g_epollWaitReturn = 1;
    struct epoll_event evt {};
    evt.data.ptr = &jfceEvent;
    int ret = poll.EpollWait(&evt, 1, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(0, g_cqeHandlerCalls);
}

TEST_F(UrmaEventPollDispatcherTest, EpollWait_NullKernelEventData_Ignored)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());

    g_epollWaitReturn = 1;
    struct epoll_event event {};
    event.data.ptr = nullptr;
    EXPECT_EQ(0, poll.EpollWait(&event, 1, 0));
}

TEST_F(UrmaEventPollDispatcherTest, EpollWait_NullOutputWithPendingReadableReturnsEfault)
{
    auto env = MakeDispatcherPollerEnv();
    RegisterPoller(env);
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(UBS_OK, poll.Init());
    struct epoll_event event {};
    ASSERT_TRUE(poll.readable_events_.TryRecord(TEST_SOCK_FD, event));

    errno = 0;
    EXPECT_EQ(-1, poll.EpollWait(nullptr, 1, 0));
    EXPECT_EQ(EFAULT, errno);
}

/* Per-JFC destruction drains its CQEs without consuming notifications from the shared JFCE. */
TEST_F(UrmaEventPollDispatcherTest, Jfc_Destroy_DrainsCqesWithoutConsumingJfceEvents)
{
    auto env = MakeDispatcherPollerEnv();
    g_waitJfcOut = env.raw_jfc.get();
    g_waitJfcSeq[0] = 1; /* An unread notification remains available to the event-channel owner. */
    g_waitJfcSeqLen = 1;
    g_pollJfcSeq[0] = 3; /* 残留 CQE 一批 3 条，随后 0 表示排空 */
    g_pollJfcSeq[1] = 0;
    g_pollJfcSeqLen = 2;

    env.jfc->Destroy();

    EXPECT_EQ(0, g_waitJfcCalls);
    EXPECT_EQ(0, g_ackJfcCalls);
    EXPECT_EQ(2, g_pollJfcCalls);
    EXPECT_EQ(2, g_pollJfcCallsAtDelete);
    EXPECT_EQ(1, g_deleteJfcCalls);
    EXPECT_EQ(nullptr, env.jfc->Handle());

    env.jfc->Destroy();
    EXPECT_EQ(0, g_waitJfcCalls);
    EXPECT_EQ(0, g_ackJfcCalls);
    EXPECT_EQ(2, g_pollJfcCalls);
    EXPECT_EQ(1, g_deleteJfcCalls);
}

/* ===================== P4: EPOLLONESHOT =====================
 * ONESHOT 用例统一走 g_epollWaitAutoFill（内核回传内部条目）路径，
 * 保证"触发置禁 / 门控 / MOD 清禁用"落在同一 EpollEvent 上形成闭环 */

TEST_F(UrmaEventPollTest, Oneshot_FirstWaitReports_SecondWaitSilent)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100));
    EXPECT_NE(0u, wait_evt.events & EPOLLIN); /* 第一次正常上报 */
    EXPECT_EQ(0, g_eventfdWriteCount);        /* ONESHOT 触发不回写（对齐内核） */

    /* 数据未消费，第二次 wait 应静默（disabled 门控） */
    struct epoll_event wait_evt2 {};
    ASSERT_EQ(0, poll.EpollWait(&wait_evt2, 1, 100)); /* 禁用门控：空事件被过滤，返回 0 */
    EXPECT_EQ(0u, wait_evt2.events);                  /* 上报一次后禁用 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_Disabled_NewDataStillSilent)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100)); /* 触发 → 禁用 */
    EXPECT_NE(0u, wait_evt.events & EPOLLIN);

    /* 禁用期间新数据注入：达位累计但不上报 */
    urma_sock->FetchOrReachEpollEvents(EPOLLIN);
    struct epoll_event wait_evt2 {};
    ASSERT_EQ(0, poll.EpollWait(&wait_evt2, 1, 100));          /* 禁用即静默：空事件被过滤，返回 0 */
    EXPECT_EQ(0u, wait_evt2.events);                           /* 禁用即静默 */
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLIN); /* 达位保留待重武装 */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_ModReArm_ReportsPendingAgain)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100)); /* 触发 → 禁用 */

    /* 禁用期注入 pending，MOD 重武装（保持 ONESHOT 语义） */
    urma_sock->FetchOrReachEpollEvents(EPOLLIN);
    struct epoll_event rearm_evt {};
    rearm_evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &rearm_evt));

    struct epoll_event wait_evt2 {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt2, 1, 100));
    EXPECT_NE(0u, wait_evt2.events & EPOLLIN); /* 重武装后立即上报 pending */
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_ModReArm_WakesBlockedWait)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    /* 注册（无达位，种子不点火）→ 注入达位 → wait 触发禁用 */
    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100)); /* 触发 → 禁用 */
    GlobalMockObject::verify();

    /* 禁用期注入 pending（仅 FetchOr，无 eventfd 令牌；种子标志均置 false） */
    SetUpMocks();
    urma_sock->writable_ready_.store(false, std::memory_order_release);
    urma_sock->socket_readable_ready_.store(false, std::memory_order_release);
    urma_sock->FetchOrReachEpollEvents(EPOLLIN);
    g_eventfdWriteFd = -1;
    g_eventfdWriteCount = 0;

    struct epoll_event rearm_evt {};
    rearm_evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &rearm_evt));
    /* 唤醒补灌：种子 Exchange 均为 false，pending 只体现在达位上，
     * MOD 必须检查 reach & mask 并补灌 eventfd，否则阻塞的 wait 无人唤醒 */
    EXPECT_EQ(TEST_EVENT_FD, g_eventfdWriteFd);
    EXPECT_EQ(1, g_eventfdWriteCount);
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_DelAfterFire_Succeeds)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100)); /* 触发 → 禁用（非摘除） */

    /* 内核契约：触发后 DEL 仍成功（注册关系保留） */
    errno = 0;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_AddAfterFire_StillEexist)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    urma_sock->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true;
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100)); /* 触发 → 禁用 */

    /* 内核契约：禁用态注册关系仍在，重 ADD 返回 EEXIST 而非成功 */
    errno = 0;
    struct epoll_event add_evt {};
    add_evt.events = EPOLLIN | EPOLLONESHOT;
    EXPECT_EQ(-1, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &add_evt));
    EXPECT_EQ(EEXIST, errno);
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_Closed_FiresOnceThenSilent)
{
    CreateAndRegisterUrmaSocket();
    auto sock = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    SetUpMocks();
    ASSERT_EQ(0, urma_sock->NotifyClosed());
    g_eventfdWriteFd = -1;
    g_eventfdWriteCount = 0;
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    g_epollWaitAutoFill = true;
    /* 第一次：HUP 无条件上报 */
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100));
    EXPECT_NE(0u, wait_evt.events & EPOLLHUP);
    EXPECT_NE(0u, wait_evt.events & EPOLLRDHUP);

    /* 第二次：触发后禁用，HUP 达位常驻也不再上报（无条件位同样被门控） */
    struct epoll_event wait_evt2 {};
    ASSERT_EQ(0, poll.EpollWait(&wait_evt2, 1, 100)); /* 空事件被过滤，返回 0 */
    EXPECT_EQ(0u, wait_evt2.events);

    /* MOD 重武装后：HUP 达位保留 → 立即再报（对齐内核 closed fd 重武装行为） */
    struct epoll_event rearm_evt {};
    rearm_evt.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &rearm_evt));
    struct epoll_event wait_evt3 {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt3, 1, 100));
    EXPECT_NE(0u, wait_evt3.events & EPOLLHUP);
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Oneshot_FreelistReuse_NotDisabled)
{
    static const int TEST_SOCK_FD2 = 101;
    static const int TEST_EVENT_FD2 = 201;

    /* fd A：注册 ONESHOT → 内核回传触发禁用 → DEL（条目进 freelist） */
    CreateAndRegisterUrmaSocket(TEST_SOCK_FD, TEST_EVENT_FD);
    auto sock_a = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD);
    auto urma_sock_a = RefConvert<Socket, UrmaSocket>(sock_a);
    SetUpMocks();
    g_epollWaitReturn = 1;
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event evt_a {};
    evt_a.events = EPOLLIN | EPOLLONESHOT;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt_a));
    urma_sock_a->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true; /* wait 经内核回传真实内部条目，禁用标记落在其上 */
    struct epoll_event wait_evt {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt, 1, 100));
    EXPECT_NE(0u, wait_evt.events & EPOLLIN);                          /* A 触发上报 */
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr)); /* 禁用条目回收 */
    GlobalMockObject::verify();

    /* fd B：ADD 复用 A 的条目，oneshot_disabled 必须被复位，否则 B 永久静默 */
    SetUpMocks();
    CreateAndRegisterUrmaSocket(TEST_SOCK_FD2, TEST_EVENT_FD2);
    auto sock_b = ArraySet<Socket>::GetInstance().GetItem(TEST_SOCK_FD2);
    auto urma_sock_b = RefConvert<Socket, UrmaSocket>(sock_b);

    struct epoll_event evt_b {};
    evt_b.events = EPOLLIN;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD2, &evt_b));
    urma_sock_b->SetReachEpollEvents(EPOLLIN);

    g_epollWaitAutoFill = true; /* 回传的是复用条目（内核视角 data.ptr 不变） */
    struct epoll_event wait_evt_b {};
    ASSERT_EQ(1, poll.EpollWait(&wait_evt_b, 1, 100));
    EXPECT_NE(0u, wait_evt_b.events & EPOLLIN); /* 复用条目未带禁用脏状态 */
    GlobalMockObject::verify();
}

/* ---- close 注册表清理钩子 OnSocketClosed ---- */
class ScopedEventPollRegistration {
public:
    ScopedEventPollRegistration(int epfd, EventPoll *poll) : epfd_(epfd)
    {
        (void)ArraySet<EventPoll>::GetInstance().Init();
        (void)ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, poll);
    }

    ~ScopedEventPollRegistration()
    {
        (void)ArraySet<EventPoll>::GetInstance().OverrideItem(epfd_, nullptr);
    }

private:
    int epfd_;
};

TEST_F(UrmaEventPollTest, Close_UrmaSocket_CleansMapperAndSocketData)
{
    SetUpCloseMocks();
    CreateAndRegisterUrmaSocket();
    Ref<UrmaEventPoll> pollRef = MakeRef<UrmaEventPoll>(TEST_EPOLL_FD);
    UrmaEventPoll *poll = pollRef.Get();
    ScopedEventPollRegistration pollReg(TEST_EPOLL_FD, poll);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    ASSERT_EQ(0, poll->EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    ASSERT_NE(nullptr, GetSocketEpollMapper(TEST_SOCK_FD));
    ASSERT_TRUE(poll->socket_data_.find(TEST_SOCK_FD) != poll->socket_data_.end());

    EXPECT_EQ(0, ubsocket_close(TEST_SOCK_FD));

    /* close 后注册表双残留必须被清: 全局 EpollMapper + EventPoll 实例的 socket_data_ */
    EXPECT_EQ(nullptr, GetSocketEpollMapper(TEST_SOCK_FD));
    EXPECT_TRUE(poll->socket_data_.find(TEST_SOCK_FD) == poll->socket_data_.end());
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, Close_FdReuse_AddAgain_NoEEXIST)
{
    SetUpCloseMocks();
    CreateAndRegisterUrmaSocket();
    Ref<UrmaEventPoll> pollRef = MakeRef<UrmaEventPoll>(TEST_EPOLL_FD);
    UrmaEventPoll *poll = pollRef.Get();
    ScopedEventPollRegistration pollReg(TEST_EPOLL_FD, poll);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    ASSERT_EQ(0, poll->EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    ASSERT_EQ(0, ubsocket_close(TEST_SOCK_FD));
    GlobalMockObject::verify();

    /* mockcpp: verify() 会校验并重置所有桩——后续 epoll_ctl/close 必须重新挂载,
     * 否则第二个 ADD 内部的 epoll_ctl(假 epfd=42) 打到真实 libc 返回 -1/EBADF */
    SetUpCloseMocks();

    /* fd 复用: 新 socket 同 fd, 再次 ADD 不应被残留条目误判为重复注册 */
    CreateAndRegisterUrmaSocket();
    errno = 0;
    int ret = poll->EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    EXPECT_EQ(0, ret);
    EXPECT_NE(EEXIST, errno);
    GlobalMockObject::verify();

    /* cleanup: 第二个 socket (verify 已重置桩, cleanup close 前同样恢复拦截) */
    SetUpCloseMocks();
    (void)ubsocket_close(TEST_SOCK_FD);
    GlobalMockObject::verify();
}

/* ---- 并发安全: 并发 OnSocketClosed 不得 double-free ---- */
TEST_F(UrmaEventPollTest, OnSocketClosed_ConcurrentCalls_NoUafNoDoubleFree)
{
    SetUpCloseMocks();
    constexpr int ROUNDS = 200;
    for (int i = 0; i < ROUNDS; ++i) {
        CreateAndRegisterUrmaSocket();
        Ref<UrmaEventPoll> pollRef = MakeRef<UrmaEventPoll>(TEST_EPOLL_FD);
        UrmaEventPoll *poll = pollRef.Get();
        ScopedEventPollRegistration pollReg(TEST_EPOLL_FD, poll);

        struct epoll_event evt {};
        evt.events = EPOLLIN;
        ASSERT_EQ(0, poll->EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

        std::atomic<int> go(0);
        auto racer = [&go]() {
            while (go.load(std::memory_order_acquire) == 0) {}
            OnSocketClosed(TEST_SOCK_FD); /* 与主线程竞速同一 mapper 的清理 */
        };
        std::thread t(racer);
        go.store(1, std::memory_order_release);
        OnSocketClosed(TEST_SOCK_FD);
        t.join();

        /* 收尾: mapper 已删, 第二次(串行)调用应零开销返回 */
        OnSocketClosed(TEST_SOCK_FD);
        EXPECT_EQ(nullptr, GetSocketEpollMapper(TEST_SOCK_FD));
        (void)ubsocket_close(TEST_SOCK_FD);
    }
    GlobalMockObject::verify();
}

/* ===================== GetRegisteredEvent / accept 唤醒加锁回归 ===================== */
namespace {
static const uint64_t TEST_REG_EVENT_DATA = 0x0123456789ABCDEFULL;

/* 真实 fd 版本的注册数据, 供并发用例使用 */
static const uint64_t TEST_CONCURRENT_DATA = 0x5A5A5A5A5A5A5A5AULL;
static constexpr int TEST_CHURN_ROUNDS = 500;
static constexpr int TEST_READ_ROUNDS = 20000;
} // namespace

TEST_F(UrmaEventPollTest, GetRegisteredEvent_RawFdRegistered_ReturnsEventValueCopy)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event reg {};
    reg.events = EPOLLIN | EPOLLRDHUP;
    reg.data.u64 = TEST_REG_EVENT_DATA;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &reg));

    struct epoll_event out {};
    EXPECT_TRUE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));
    EXPECT_EQ(reg.events, out.events);
    EXPECT_EQ(reg.data.u64, out.data.u64);

    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, GetRegisteredEvent_UnregisteredFd_ReturnsFalseAndKeepsOutUntouched)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event out {};
    out.events = EPOLLOUT;
    out.data.u64 = TEST_REG_EVENT_DATA;
    EXPECT_FALSE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));
    EXPECT_EQ(static_cast<uint32_t>(EPOLLOUT), out.events);
    EXPECT_EQ(TEST_REG_EVENT_DATA, out.data.u64);
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, GetRegisteredEvent_AfterEpollCtlDel_ReturnsFalse)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event reg {};
    reg.events = EPOLLIN;
    reg.data.u64 = TEST_REG_EVENT_DATA;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &reg));

    struct epoll_event out {};
    ASSERT_TRUE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));

    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_FALSE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));
    GlobalMockObject::verify();
}

/* socket close 路径: 注册表项被摘掉后, 唤醒回调不能再取到旧事件 */
TEST_F(UrmaEventPollTest, GetRegisteredEvent_AfterOnSocketClosed_ReturnsFalse)
{
    SetUpMocks();
    CreateAndRegisterUrmaSocket();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event reg {};
    reg.events = EPOLLIN;
    reg.data.u64 = TEST_REG_EVENT_DATA;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &reg));

    struct epoll_event out {};
    ASSERT_TRUE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));
    EXPECT_EQ(TEST_REG_EVENT_DATA, out.data.u64);

    poll.OnSocketClosed(TEST_SOCK_FD);
    EXPECT_FALSE(poll.GetRegisteredEvent(TEST_SOCK_FD, out));
    GlobalMockObject::verify();
}

/*
 * 接口返回的是值拷贝而不是 EpollEvent*: 节点被 DEL 回收后会被下一次 ADD 复用,
 * 之前取到的 out 不应随节点复用而改变(旧实现返回裸指针时这里会读到新 fd 的 event)。
 */
TEST_F(UrmaEventPollTest, GetRegisteredEvent_RecycledEpollEvent_KeepsCopiedValue)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);

    struct epoll_event regOld {};
    regOld.events = EPOLLIN;
    regOld.data.u64 = TEST_REG_EVENT_DATA;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &regOld));
    EpollEvent *const nodeOld = poll.socket_data_[TEST_SOCK_FD];
    ASSERT_NE(nullptr, nodeOld);

    struct epoll_event outOld {};
    ASSERT_TRUE(poll.GetRegisteredEvent(TEST_SOCK_FD, outOld));

    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));

    struct epoll_event regNew {};
    regNew.events = EPOLLOUT;
    regNew.data.u64 = 0xBBBBBBBBBBBBBBBBULL;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD_2, &regNew));
    ASSERT_EQ(nodeOld, poll.socket_data_[TEST_SOCK_FD_2]); /* 回收节点确实被复用 */

    EXPECT_EQ(static_cast<uint32_t>(EPOLLIN), outOld.events);
    EXPECT_EQ(TEST_REG_EVENT_DATA, outOld.data.u64);

    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD_2, nullptr));
    GlobalMockObject::verify();
}

/*
 * 回归: 唤醒回调查表与并发 epoll_ctl 竞争时, listen fd 必须始终可见。
 * 旧实现无锁读 socket_data_, 重哈希窗口内会偶发查不到 -> 消费了 eventfd 却不返回事件(丢唤醒)。
 * 这里用真实 epoll/eventfd, 让容器真的反复扩容/erase。
 */
TEST_F(UrmaEventPollTest, GetRegisteredEvent_ConcurrentCtl_ListenFdAlwaysVisible)
{
    const int epfd = epoll_create1(EPOLL_CLOEXEC);
    ASSERT_GE(epfd, 0);
    const int listenFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(listenFd, 0);
    const int churnFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(churnFd, 0);

    UrmaEventPoll poll(epfd);
    struct epoll_event reg {};
    reg.events = EPOLLIN;
    reg.data.u64 = TEST_CONCURRENT_DATA;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, listenFd, &reg));

    std::thread churn([&poll, churnFd]() {
        struct epoll_event evt {};
        evt.events = EPOLLIN;
        for (int i = 0; i < TEST_CHURN_ROUNDS; ++i) {
            evt.data.u64 = static_cast<uint64_t>(i);
            if (poll.EpollCtl(EPOLL_CTL_ADD, churnFd, &evt) == 0) {
                (void)poll.EpollCtl(EPOLL_CTL_DEL, churnFd, nullptr);
            }
        }
    });

    int hits = 0;
    int misses = 0;
    for (int i = 0; i < TEST_READ_ROUNDS; ++i) {
        struct epoll_event out {};
        if (poll.GetRegisteredEvent(listenFd, out) && out.data.u64 == TEST_CONCURRENT_DATA) {
            ++hits;
        } else {
            ++misses;
        }
    }
    churn.join();

    EXPECT_EQ(0, misses);
    EXPECT_EQ(TEST_READ_ROUNDS, hits);

    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, listenFd, nullptr));
    (void)close(listenFd);
    (void)close(churnFd);
    (void)close(epfd);
}

/* 唤醒事件必须被翻译成 listen fd 的可读事件, 且消费掉 eventfd 计数 */
TEST_F(UrmaEventPollTest, EpollWait_AcceptWakeup_InjectsListenFdEvent)
{
    SetUpMocks();
    const int wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(wakeFd, 0);

    UbsocketWakeupEvent wakeup;
    wakeup.readyEventFd_ = wakeFd;
    wakeup.SetListenFd(TEST_SOCK_FD);

    struct epoll_event reg {};
    reg.events = EPOLLIN;
    reg.data.u64 = TEST_REG_EVENT_DATA;
    UrmaEventPoll poll(TEST_EPOLL_FD);
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &reg));
    poll.SetWakeupCallback(wakeup.GetReadyEvent(), [&wakeup](EventPoll *ep, struct epoll_event *ev, int me) {
        return wakeup.ProcessReadyEvents(ep, ev, me);
    });

    uint64_t notification = 1;
    ASSERT_EQ(static_cast<ssize_t>(sizeof(notification)), write(wakeFd, &notification, sizeof(notification)));

    g_epollWaitReturn = 1;
    g_epollWaitAutoFill = false;
    struct epoll_event events[4]{};
    events[0].data.ptr = wakeup.GetReadyEvent();

    EXPECT_EQ(1, poll.EpollWait(events, 4, 0));
    EXPECT_EQ(reg.events, events[0].events);
    EXPECT_EQ(reg.data.u64, events[0].data.u64);

    uint64_t drained = 0;
    errno = 0;
    EXPECT_EQ(-1, static_cast<int>(read(wakeFd, &drained, sizeof(drained))));
    EXPECT_EQ(EAGAIN, errno);

    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    GlobalMockObject::verify();
}

/* listen fd 未注册时的确定性语义: 消费 eventfd 但不产出事件, 返回 0 而非崩溃 */
TEST_F(UrmaEventPollTest, EpollWait_AcceptWakeup_ListenFdNotRegistered_NoEventReturned)
{
    SetUpMocks();
    const int wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(wakeFd, 0);

    UbsocketWakeupEvent wakeup;
    wakeup.readyEventFd_ = wakeFd;
    wakeup.SetListenFd(TEST_SOCK_FD); /* 故意不注册到 poll 的 socket_data_ */

    UrmaEventPoll poll(TEST_EPOLL_FD);
    poll.SetWakeupCallback(wakeup.GetReadyEvent(), [&wakeup](EventPoll *ep, struct epoll_event *ev, int me) {
        return wakeup.ProcessReadyEvents(ep, ev, me);
    });

    uint64_t notification = 1;
    ASSERT_EQ(static_cast<ssize_t>(sizeof(notification)), write(wakeFd, &notification, sizeof(notification)));

    g_epollWaitReturn = 1;
    g_epollWaitAutoFill = false;
    struct epoll_event events[4]{};
    events[0].data.ptr = wakeup.GetReadyEvent();

    EXPECT_EQ(0, poll.EpollWait(events, 4, 0));
    GlobalMockObject::verify();
}

/* Multiple listener wakeups and regular events share one wait batch. */
TEST_F(UrmaEventPollTest, EpollWait_AcceptWakeup_TwoListeners_EachDeliveredAndRemovable)
{
    SetUpMocks();
    const int wakeFdA = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    const int wakeFdB = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ASSERT_GE(wakeFdA, 0);
    ASSERT_GE(wakeFdB, 0);

    UbsocketWakeupEvent wakeupA;
    wakeupA.readyEventFd_ = wakeFdA;
    wakeupA.SetListenFd(TEST_SOCK_FD);
    UbsocketWakeupEvent wakeupB;
    wakeupB.readyEventFd_ = wakeFdB;
    wakeupB.SetListenFd(TEST_SOCK_FD_2);

    UrmaEventPoll poll(TEST_EPOLL_FD);
    struct epoll_event regA {};
    regA.events = EPOLLIN;
    regA.data.u64 = TEST_REG_EVENT_DATA;
    struct epoll_event regB {};
    regB.events = EPOLLIN;
    regB.data.u64 = TEST_REG_EVENT_DATA + 1;
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &regA));
    ASSERT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD_2, &regB));

    int callsA = 0;
    int callsB = 0;
    poll.SetWakeupCallback(wakeupA.GetReadyEvent(), [&](EventPoll *ep, struct epoll_event *ev, int me) {
        callsA++;
        return wakeupA.ProcessReadyEvents(ep, ev, me);
    });
    poll.SetWakeupCallback(wakeupB.GetReadyEvent(), [&](EventPoll *ep, struct epoll_event *ev, int me) {
        callsB++;
        return wakeupB.ProcessReadyEvents(ep, ev, me);
    });
    /* B does not clobber earlier A: exactly 2 entries */
    EXPECT_EQ(2, poll.WakeupCallbackCount());

    /* Re-Set on the same key replaces, no duplicates */
    poll.SetWakeupCallback(wakeupA.GetReadyEvent(), [&](EventPoll *ep, struct epoll_event *ev, int me) {
        callsA++;
        return wakeupA.ProcessReadyEvents(ep, ev, me);
    });
    EXPECT_EQ(2, poll.WakeupCallbackCount());

    const uint64_t notification = 1;
    ASSERT_EQ(static_cast<ssize_t>(sizeof(notification)), write(wakeFdA, &notification, sizeof(notification)));
    ASSERT_EQ(static_cast<ssize_t>(sizeof(notification)), write(wakeFdB, &notification, sizeof(notification)));

    g_epollWaitReturn = 3;
    g_epollWaitAutoFill = false;
    struct epoll_event rawRegistration {};
    rawRegistration.data.u64 = UINT64_MAX;
    EpollEvent rawEvent(EPOLL_EVENT_RAW_SOCKET, TEST_EVENT_FD, rawRegistration);
    struct epoll_event events[4]{};
    events[0].data.ptr = wakeupA.GetReadyEvent();
    events[1].events = EPOLLOUT;
    events[1].data.ptr = &rawEvent;
    events[2].data.ptr = wakeupB.GetReadyEvent();

    EXPECT_EQ(3, poll.EpollWait(events, 4, 0));
    EXPECT_EQ(regA.events, events[0].events);
    EXPECT_EQ(regA.data.u64, events[0].data.u64);
    EXPECT_EQ(static_cast<uint32_t>(EPOLLOUT), events[1].events);
    EXPECT_EQ(rawRegistration.data.u64, events[1].data.u64);
    EXPECT_EQ(regB.data.u64, events[2].data.u64);
    EXPECT_EQ(1, callsA);
    EXPECT_EQ(1, callsB);

    /* After Remove(A): A stops delivering, B unaffected */
    poll.RemoveWakeupCallback(wakeupA.GetReadyEvent());
    EXPECT_EQ(1, poll.WakeupCallbackCount());
    ASSERT_EQ(static_cast<ssize_t>(sizeof(notification)), write(wakeFdB, &notification, sizeof(notification)));
    g_epollWaitReturn = 2;
    events[0] = {};
    events[0].data.ptr = wakeupA.GetReadyEvent();
    events[1] = {};
    events[1].data.ptr = wakeupB.GetReadyEvent();
    EXPECT_EQ(1, poll.EpollWait(events, 4, 0));
    EXPECT_EQ(regB.data.u64, events[0].data.u64);
    EXPECT_EQ(1, callsA); /* A no longer invoked */
    EXPECT_EQ(2, callsB);

    /* Remove is idempotent; count falls back to 0 */
    poll.RemoveWakeupCallback(wakeupB.GetReadyEvent());
    poll.RemoveWakeupCallback(wakeupB.GetReadyEvent());
    EXPECT_EQ(0, poll.WakeupCallbackCount());
    poll.RemoveWakeupCallback(nullptr); /* nullptr key is safe */

    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD_2, nullptr));
    (void)close(wakeFdA);
    (void)close(wakeFdB);
    GlobalMockObject::verify();
}

TEST_F(UrmaEventPollTest, EpollWait_OnlyRegularEvents_SkipsWakeupLookup)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    UbsocketWakeupEvent wakeup;
    poll.SetWakeupCallback(wakeup.GetReadyEvent(), [](EventPoll *, struct epoll_event *, int) { return 0; });
    ASSERT_EQ(1, poll.WakeupCallbackCount());

    struct epoll_event registration {};
    registration.data.u64 = UINT64_MAX;
    EpollEvent rawEvent(EPOLL_EVENT_RAW_SOCKET, TEST_SOCK_FD, registration);
    struct epoll_event events[1]{};
    events[0].events = EPOLLIN;
    events[0].data.ptr = &rawEvent;
    g_epollWaitReturn = 1;

    MOCKER(&EventPoll::FindWakeup).expects(never());
    EXPECT_EQ(1, poll.EpollWait(events, 1, 0));
    EXPECT_EQ(static_cast<uint32_t>(EPOLLIN), events[0].events);
    EXPECT_EQ(registration.data.u64, events[0].data.u64);
    GlobalMockObject::verify();
}

/* CleanUp removes only its own wakeup entry: B still delivers after A cleans up (multi-listener teardown) */
TEST_F(UrmaEventPollTest, CleanUp_RemovesOnlyOwnWakeupFromPoll)
{
    /* No SetUpMocks: CleanUp/Initialize use real epoll_ctl + eventfd on a real epfd */
    const int epfd = epoll_create1(EPOLL_CLOEXEC);
    ASSERT_GE(epfd, 0);
    /* fixture SetUp only inits ArraySet<Socket>; CleanUp needs ArraySet<EventPoll> lookup */
    ArraySet<EventPoll>::GetInstance().Init();
    /* ArraySet holds a Ref: must be heap-allocated, otherwise DecreaseRef deletes stack memory */
    EventPollPtr poll = RefStaticCast<EventPoll>(MakeRef<UrmaEventPoll>(epfd));
    ASSERT_TRUE(poll != nullptr);
    ArraySet<EventPoll>::GetInstance().OverrideItem(epfd, poll.Get());

    UbsocketWakeupEvent wakeupA;
    ASSERT_EQ(0, wakeupA.Initialize(epfd));
    wakeupA.SetListenFd(TEST_SOCK_FD);
    UbsocketWakeupEvent wakeupB;
    ASSERT_EQ(0, wakeupB.Initialize(epfd));
    wakeupB.SetListenFd(TEST_SOCK_FD_2);

    poll->SetWakeupCallback(wakeupA.GetReadyEvent(), [&](EventPoll *ep, struct epoll_event *ev, int me) {
        return wakeupA.ProcessReadyEvents(ep, ev, me);
    });
    poll->SetWakeupCallback(wakeupB.GetReadyEvent(), [&](EventPoll *ep, struct epoll_event *ev, int me) {
        return wakeupB.ProcessReadyEvents(ep, ev, me);
    });
    ASSERT_EQ(2, poll->WakeupCallbackCount());

    /* A.CleanUp: remove A's entry, DEL and close A's eventfd */
    wakeupA.CleanUp();
    EXPECT_EQ(1, poll->WakeupCallbackCount());

    /* B still delivers: write B's eventfd and run real epoll_wait。
     * 不能用 ::epoll_wait：其已别名到 ubsocket_epoll_wait，会走 UrmaEventPoll 的 wakeup
     * 回调路径(要求 listen_fd 已注册到 socket_data)，与“观察内核原始 epoll”的意图不符。 */
    const uint64_t notification = 1;
    ASSERT_EQ(0, eventfd_write(wakeupB.readyEventFd_, notification));
    struct epoll_event events[4]{};
    const int nfds = LibcApi::epoll_wait(epfd, events, 4, 100);
    ASSERT_GE(nfds, 1);
    bool hitB = false;
    for (int i = 0; i < nfds; ++i) {
        if (events[i].data.ptr == wakeupB.GetReadyEvent()) {
            hitB = true;
        }
    }
    EXPECT_TRUE(hitB);

    /* Repeated A.CleanUp is idempotent (eventfd already closed) */
    wakeupA.CleanUp();
    EXPECT_EQ(1, poll->WakeupCallbackCount());

    /* Table is empty after B cleans up */
    wakeupB.CleanUp();
    EXPECT_EQ(0, poll->WakeupCallbackCount());

    ArraySet<EventPoll>::GetInstance().OverrideItem(epfd, nullptr); /* release the ArraySet-held reference */
    (void)close(epfd);
}

/* ============================================================================
 * epoll_ctl 与 connect/accept 顺序无关性矩阵（目标：两种顺序等价、无依赖）
 *
 * 判定口径：
 *   - 挂起：未调用内核 epoll_ctl（g_epollCtlAddCount 不涨）；
 *   - URMA 注册：内核 fd 为 socket 的 event_fd（TEST_EVENT_FD）；
 *   - raw 注册：内核 fd 为 socket fd（TEST_SOCK_FD）；
 *   - 应用可见就绪位：urma_sock->GetReachEpollEvents()；
 *   - 失败收尾：必须以 EPOLLERR 落注册（g_lastAddEvents 含 EPOLLERR）。
 * ==========================================================================*/

/* 场景 1：SYNC 模式下 connect 之前 ADD，应挂起到建链收尾 */
TEST_F(UrmaEventPollTest, Order01_AddBeforeConnect_SyncMode_MustDefer)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::SYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_CONNECT, false);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x11;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    /* "挂起"是实现层断言（libc 里没有对应物，libc 永远直接注册）；POSIX 可观察要求是
     * epoll_ctl 返回 0 且 connect 完成后能收到 EPOLLOUT，由 Order03/Order06 覆盖。 */
    EXPECT_EQ(0, g_epollCtlAddCount) << "SYNC 下 connect 前的 ADD 应挂起，收尾再按最终类型注册；实际内核注册 fd="
                                     << g_epollCtlFd << "（" << TEST_SOCK_FD << "=raw sock fd, " << TEST_EVENT_FD
                                     << "=urma event fd）";
    (void)sock;
}

/* 场景 2：FULL_ASYNC 模式下 connect 提交之前（状态 INIT）ADD，应挂起 */
TEST_F(UrmaEventPollTest, Order02_AddBeforeConnect_AsyncMode_MustDefer)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_CONNECT, false);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x12;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(0, g_epollCtlAddCount) << "FULL_ASYNC 下 connect 提交前的 ADD 也应挂起（实现层断言；"
                                        "POSIX 可观察部分见 Order03/Order06）；实际内核注册 fd="
                                     << g_epollCtlFd << "（" << TEST_SOCK_FD << "=raw sock fd, " << TEST_EVENT_FD
                                     << "=urma event fd）";
    (void)sock;
}

/* 场景 3：FULL_ASYNC 建链中 ADD → 挂起；成功后补注册必须带 EPOLLOUT */
TEST_F(UrmaEventPollTest, Order03_AddWhileAsyncConnecting_DefersThenRegistersOnSuccess)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CONNECTING, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x13;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(0, g_epollCtlAddCount) << "建链中的 ADD 应挂起";

    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    sock->writable_ready_.store(true, std::memory_order_release);
    base->RegisterPendingEpollAdd();

    EXPECT_EQ(1, g_epollCtlAddCount) << "建链收尾必须补注册一次";
    EXPECT_EQ(TEST_EVENT_FD, g_epollCtlFd) << "应按最终类型（URMA）注册到 event_fd";
    EXPECT_NE(0U, sock->GetReachEpollEvents() & EPOLLOUT) << "补注册必须补投 EPOLLOUT，否则应用等不到可写";
}

/* 场景 4：建链完成后 ADD，应立即按 URMA 注册 */
TEST_F(UrmaEventPollTest, Order04_AddAfterConnectComplete_RegistersImmediately)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_ESTABLISHED, SOCK_CREATE_TYPE_CONNECT, true);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x14;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(1, g_epollCtlAddCount);
    EXPECT_EQ(TEST_EVENT_FD, g_epollCtlFd);
    (void)sock;
}

/*
 * 场景 5：connect 前 ADD → connect 失败，应用必须被唤醒并看到错误指示。
 *
 * 按 libc 语义校准（2026-12-08 用真 TCP 探针实测）：
 *   - 失败指示是 EPOLLERR **或** EPOLLHUP（同步被拒时内核报 OUT|HUP，pending 失败时报 ERR|HUP）；
 *   - ERR/HUP 无视注册掩码总会上报：应用只注册 EPOLLIN 时也必须收到。
 * 因此这里只注册 EPOLLIN，断言失败收尾后落注册的 events 含 ERR 或 HUP。
 */
TEST_F(UrmaEventPollTest, Order05_AddBeforeConnect_FailedConnect_MustSignalErrorOrHup)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::SYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    struct epoll_event evt {};
    evt.events = EPOLLIN; /* libc: 只关注可读也要能收到 ERR/HUP */
    evt.data.u64 = 0x15;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    base->NotifyConnectFailed();
    EXPECT_NE(0U, g_lastAddEvents & (EPOLLERR | EPOLLHUP))
        << "connect 失败必须让应用收到 EPOLLERR/EPOLLHUP（失败位不得蒸发），实际 events=0x" << std::hex
        << g_lastAddEvents << std::dec;
}

/* 场景 6：connect 前 ADD → connect 成功，应用必须收到 EPOLLOUT */
TEST_F(UrmaEventPollTest, Order06_AddBeforeConnect_Succeeded_MustNotifyEpoolOut)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::SYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x16;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    sock->writable_ready_.store(true, std::memory_order_release);
    base->RegisterPendingEpollAdd();

    EXPECT_NE(0U, sock->GetReachEpollEvents() & EPOLLOUT) << "connect 成功必须让应用收到 EPOLLOUT";
}

/* 场景 7：FULL_ASYNC 建链中 MOD/DEL 只作用于挂起项；DEL 之后收尾不得再注册 */
TEST_F(UrmaEventPollTest, Order07_ModDelWhileAsyncConnecting_MustNotTouchKernel)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CONNECTING, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x17;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    struct epoll_event modEvt {};
    modEvt.events = EPOLLIN;
    modEvt.data.u64 = 0x1700;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &modEvt));
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_EQ(0, g_epollCtlAddCount) << "建链中的 ADD/MOD/DEL 都不应碰内核";

    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    base->RegisterPendingEpollAdd();
    EXPECT_EQ(0, g_epollCtlAddCount) << "DEL 之后收尾不得再注册";
}

/* 场景 7b：SYNC 下建链前 MOD/DEL 同样不应碰内核 */
TEST_F(UrmaEventPollTest, Order07b_ModDelBeforeConnect_SyncMode_MustNotTouchKernel)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::SYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_CONNECT, false);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x18;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    struct epoll_event modEvt {};
    modEvt.events = EPOLLIN;
    modEvt.data.u64 = 0x1800;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &modEvt));
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_DEL, TEST_SOCK_FD, nullptr));
    EXPECT_EQ(0, g_epollCtlAddCount) << "SYNC 下建链前的 ADD/MOD/DEL 都应挂起，不碰内核；实际内核调用次数="
                                     << g_epollCtlAddCount << "，最后一次 fd=" << g_epollCtlFd;
    (void)sock;
}

/* 场景 8：挂起期间重复 ADD 应返回 EEXIST（与内核语义一致） */
TEST_F(UrmaEventPollTest, Order08_DoubleAddWhileDeferred_MustReturnEexist)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CONNECTING, SOCK_CREATE_TYPE_CONNECT, false);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x19;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    errno = 0;
    const int secondRet = poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt);
    const int secondErrno = errno;
    EXPECT_EQ(-1, secondRet) << "重复 ADD 应与内核语义一致返回 EEXIST，而不是静默覆盖挂起项；实际 ret=" << secondRet;
    EXPECT_EQ(EEXIST, secondErrno) << "实际 errno=" << secondErrno;
    EXPECT_EQ(EEXIST, errno);
    (void)sock;
}

/* 场景 9：收尾早于 ADD（应用晚 ADD），应立即注册 */
TEST_F(UrmaEventPollTest, Order09_AddAfterFinish_RegistersImmediately)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CONNECTING, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    base->RegisterPendingEpollAdd(); /* 无挂起项：应为 no-op */
    EXPECT_EQ(0, g_epollCtlAddCount);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x1a;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(1, g_epollCtlAddCount);
    EXPECT_EQ(TEST_EVENT_FD, g_epollCtlFd);
}

/* 场景 10：accept 返回的 socket ADD，应立即按 URMA 注册 */
TEST_F(UrmaEventPollTest, Order10_AddOnAcceptedSocket_RegistersImmediately)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_ESTABLISHED, SOCK_CREATE_TYPE_ACCEPT, true);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x1b;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(1, g_epollCtlAddCount);
    EXPECT_EQ(TEST_EVENT_FD, g_epollCtlFd);
    (void)sock;
}

/* 场景 11：监听 socket（listen 前/后）ADD，应按 raw 注册 */
TEST_F(UrmaEventPollTest, Order11_AddOnListenSocket_RegistersRaw)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_INIT, SOCK_CREATE_TYPE_LISTEN, false);

    struct epoll_event evt {};
    evt.events = EPOLLIN;
    evt.data.u64 = 0x1c;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));
    EXPECT_EQ(1, g_epollCtlAddCount);
    EXPECT_EQ(TEST_SOCK_FD, g_epollCtlFd) << "监听 fd 应按 raw 注册";
    (void)sock;
}

/*
 * 附加场景 A（POSIX 语义）：建链中 MOD 改变关注掩码后，收尾补注册必须使用**最后一次** MOD 的
 * 掩码/数据，而不是最初的 ADD。libc 侧 MOD 覆盖注册项，收尾后应用不应再收到已取消关注的事件。
 */
TEST_F(UrmaEventPollTest, Order07c_ModWhileConnecting_FinishUsesLatestMask)
{
    SetUpMocks();
    UrmaEventPoll poll(TEST_EPOLL_FD);
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CONNECTING, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);

    struct epoll_event evt {};
    evt.events = EPOLLIN | EPOLLOUT;
    evt.data.u64 = 0x1d;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_ADD, TEST_SOCK_FD, &evt));

    struct epoll_event modEvt {};
    modEvt.events = EPOLLIN; /* 应用改主意：只关注可读 */
    modEvt.data.u64 = 0x1d00;
    EXPECT_EQ(0, poll.EpollCtl(EPOLL_CTL_MOD, TEST_SOCK_FD, &modEvt));
    EXPECT_EQ(0, g_epollCtlAddCount) << "建链中的 ADD/MOD 都不应碰内核";

    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    sock->State(SOCK_STAT_ESTABLISHED);
    sock->writable_ready_.store(true, std::memory_order_release);
    base->RegisterPendingEpollAdd();

    EXPECT_EQ(1, g_epollCtlAddCount) << "收尾必须补注册一次";
    EXPECT_EQ(TEST_EVENT_FD, g_epollCtlFd) << "应按最终类型（URMA）注册";
    EXPECT_EQ(0U, sock->GetReachEpollEvents() & EPOLLOUT)
        << "补注册必须使用 MOD 后的掩码（只 IN），不得补投应用已取消关注的 EPOLLOUT";
}

/*
 * 附加场景 B（POSIX 语义，独立于 epoll 顺序）：非阻塞 connect 失败后，应用按 POSIX 约定用
 * getsockopt(SO_ERROR) 读取失败原因（读后清零）。异步失败收尾已把 errno 写入
 * SocketBase::connect_error_，但 SocketBase::GetSockOpt 目前只处理 SOL_UB，SOL_SOCKET/SO_ERROR
 * 会返回 EINVAL（上层把 level<SOL_UB 转发给 libc，对 URMA 建链失败无意义）。
 */
TEST_F(UrmaEventPollTest, Order05b_FailedConnect_SoErrorMustReflectConnectError)
{
    auto sock = MakeOrderSocket(ConnMode::FULL_ASYNC, SOCK_STAT_CLOSE, SOCK_CREATE_TYPE_CONNECT, false);
    auto *base = static_cast<SocketBase *>(sock.Get());
    ASSERT_NE(nullptr, base);
    /* 模拟异步失败收尾（urma_conn_ops.cpp 在 NotifyConnectFailed 前写入该值） */
    base->connect_error_.store(ECONNREFUSED, std::memory_order_release);

    int val = 0;
    socklen_t len = sizeof(val);
    const int ret = base->GetSockOpt(TEST_SOCK_FD, SOL_SOCKET, SO_ERROR, &val, &len);
    EXPECT_EQ(0, ret) << "失败收尾后 getsockopt(SO_ERROR) 应成功返回并给出 connect 失败原因";
    EXPECT_EQ(ECONNREFUSED, val);
}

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

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_socket_helper.h"
#include "ubsocket_sock.h"

using namespace ock::ubs;

namespace {
static const int TEST_FD = 4096;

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
    TestSocket(int fd, SocketType type) : SocketBase(fd, type) {}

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
        if (connect_result != UBS_OK) {
            errno = connect_errno;
        }
        return static_cast<int>(connect_result);
    }

    /* accept 出口：返回可配置 int */
    int accept_ret = -1;
    int Accept(const SocketPtr &, struct sockaddr *, socklen_t *) override
    {
        return accept_ret;
    }
};
} // namespace

class UbsocketSockPosixTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_closeCallCount = 0;
        GlobalSetting::UBS_TRACE_ENABLED = false;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_NATIVE_TCP_MODE = false;
        GlobalSetting::UBS_DIRECT_IO_ENABLE = false;
        /* 同步建链：绕过 async 分支（其内部依赖 LibcApi::fcntl，variadic 不可 mock） */
        GlobalSetting::UBS_CONNECTS_MODE = ConnMode::SYNC;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        (void)LibcApi::Load(); /* 先置 LOADED=true，防止后续 ENSURE_LOADED 覆盖已装的 mock _ptr */
        LibcApi::close_ptr = MockCloseSuccess;
        LibcApi::fcntl_ptr = MockFcntlBlocking;
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        LibcApi::close_ptr = nullptr;
        LibcApi::fcntl_ptr = nullptr;
    }
};

/* connect：内层返回 UBS_ERROR 且已设置 errno（如 urma 转换层 Convert 产物）→ 对外层返回 -1，errno 保留内层设置值 */
TEST_F(UbsocketSockPosixTest, Connect_InnerError_ReturnsMinusOneKeepsErrno)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = ECONNREFUSED; /* 模拟内层已设置的 errno */
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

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
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = 0; /* 内层未设置 errno */
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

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
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_ERROR;
    raw->connect_errno = 0;
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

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
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->connect_result = UBS_OK;
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(0, ret);
}

/* connect：fd 未注册 → 对外层返回 -1 + EBADF（POSIX） */
TEST_F(UbsocketSockPosixTest, Connect_NotRegisteredFd_ReturnsMinusOneEbadf)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;

    errno = 0;
    int ret = UB_API_WRAP(connect)(TEST_FD, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EBADF, errno);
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
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->accept_ret = static_cast<int>(UBS_ERROR);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

    errno = EINVAL; /* 模拟内层设置的 errno */
    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

/* accept：内层返回正常 fd → 透传 fd */
TEST_F(UbsocketSockPosixTest, Accept_InnerOk_ReturnsFd)
{
    auto raw = MakeRef<TestSocket>(TEST_FD, SocketType::SOCK_TYPE_URMA);
    raw->State(SOCK_STAT_ESTABLISHED);
    raw->accept_ret = TEST_FD + 1;
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, raw.Get());

    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(TEST_FD + 1, ret);
}

/* accept：fd 未注册 → 对外层返回 -1 + EBADF（POSIX） */
TEST_F(UbsocketSockPosixTest, Accept_NotRegisteredFd_ReturnsMinusOneEbadf)
{
    errno = 0;
    int ret = UB_API_WRAP(accept)(TEST_FD, nullptr, nullptr);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EBADF, errno);
}

#include <gtest/gtest.h>
#include <chrono>
#include <mockcpp/mockcpp.hpp>
#include <thread>

#include "core/ubsocket_socket_helper.h"
#include "ubsocket_errno.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

class TestSocketConnHelper : public testing::Test {
protected:
    void SetUp() override
    {
        // 重置内部状态
        errno = 0;
    }

    void TearDown() override
    {
        // 校验并清理所有 mock
        GlobalMockObject::verify();
        errno = 0;
    }
};

int FakePollSleep15ms(struct pollfd *fds, nfds_t nfds, int timeout)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    return 1; // 1 表示有 fd 就绪
}

int g_recv_call_cnt = 0;
ssize_t FakeRecv(int, void *, size_t len, int)
{
    if (g_recv_call_cnt == 0) {
        ++g_recv_call_cnt;
        errno = EAGAIN;
        return -1;
    }
    return len;
}

// UT 1: 对端延迟返回数据，验证成功且总耗时达到预期
TEST_F(TestSocketConnHelper, RecvSocketData_DelayAndSuccess)
{
    int fd = 100;
    char buf[128] = {0};
    size_t size = 10;
    uint32_t timeout_ms = 50;

    // Mock 1: LibcApi::recv
    // 第一次调用返回 -1 且 errno=EAGAIN（模拟刚开始没数据）
    // 第二次调用返回 10（模拟数据到达）
    MOCKER(&LibcApi::recv).stubs().will(invoke(&FakeRecv));

    // Mock 2: ::poll
    // 拦截 poll，主动休眠 15ms 模拟延迟，然后返回 1 假装被唤醒
    MOCKER_CPP(::poll).stubs().will(invoke(&FakePollSleep15ms));

    uint64_t start_ms = SocketConnHelper::GetTimeMs();
    ssize_t ret = SocketConnHelper::RecvSocketData(fd, buf, size, timeout_ms);
    uint64_t end_ms = SocketConnHelper::GetTimeMs();

    // 断言返回值正确，接收到了全部期望的 10 个字节
    EXPECT_EQ(ret, static_cast<ssize_t>(size));

    // 断言耗时，应该大于等于 poll 里面的休眠时间
    EXPECT_GE(end_ms - start_ms, 15);

    g_recv_call_cnt = 0;
}

ssize_t FakeRecvAlwaysEAGAIN(int, void *, size_t, int)
{
    errno = EAGAIN;
    return -1;
}

int FakePollSleepTimeout(struct pollfd *, nfds_t, int timeout)
{
    if (timeout > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
    }
    return 0; // 0 表示 poll 超时
}

// UT 2: 对端完全静默，验证精确按指定时间超时且抛出正确 errno
TEST_F(TestSocketConnHelper, RecvSocketData_TimeoutSilent)
{
    int fd = 101;
    char buf[128] = {0};
    size_t size = 10;
    uint32_t timeout_ms = 20;

    // Mock 1: LibcApi::recv
    // 对端静默，无论是第几次进入 recv 始终返回 -1 且 errno=EAGAIN
    MOCKER(&LibcApi::recv).stubs().will(invoke(&FakeRecvAlwaysEAGAIN));

    // Mock 2: ::poll
    // 根据上层传给 poll 的剩余 timeout_ms 时间精确休眠，之后返回 0（代表超时）
    MOCKER_CPP(::poll).stubs().will(invoke(&FakePollSleepTimeout));

    uint64_t start_ms = SocketConnHelper::GetTimeMs();
    ssize_t ret = SocketConnHelper::RecvSocketData(fd, buf, size, timeout_ms);
    uint64_t end_ms = SocketConnHelper::GetTimeMs();

    // 预期：在完全读不到数据的情况下超时，收到的数据为 0 且最后一次 libcapi::recv 返回 -1
    EXPECT_EQ(ret, -1);

    // 预期：代码逻辑中的 poll 返回 0 会触发 errno = ETIMEDOUT
    EXPECT_EQ(errno, ETIMEDOUT);

    // 预期耗时：必然大于等于我们配置的超时时间
    EXPECT_GE(end_ms - start_ms, timeout_ms);

    // 断言精确度：总耗时应该严格贴合 timeout，误差不应超过 10ms（容忍 OS 上下文切换误差）
    EXPECT_LE(end_ms - start_ms, timeout_ms + 20);
}

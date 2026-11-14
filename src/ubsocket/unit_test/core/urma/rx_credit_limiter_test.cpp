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

#include <atomic>
#include <thread>

#include "fc/rx_credit_limiter.h"

using namespace ock::ubs::urma;

namespace {
std::atomic<int> g_drain_calls{0};
std::atomic<int> g_drain_last_fd{-1};
std::atomic<uint64_t> g_drain_last_identity{0};
std::atomic<int> g_drain_fail_fd{-1};

std::atomic<int> g_notify_calls{0};
std::atomic<int> g_notify_last_fd{-1};
std::atomic<int> g_notify_fail_fd{-1};

bool DrainHookOk(int fd, uint64_t identity)
{
    g_drain_calls.fetch_add(1);
    g_drain_last_fd.store(fd);
    g_drain_last_identity.store(identity);
    return fd != g_drain_fail_fd.load();
}

int NotifyHookOk(int fd)
{
    g_notify_calls.fetch_add(1);
    g_notify_last_fd.store(fd);
    return fd == g_notify_fail_fd.load() ? -1 : 0;
}

void ResetHooks()
{
    g_drain_calls.store(0);
    g_drain_last_fd.store(-1);
    g_drain_last_identity.store(0);
    g_drain_fail_fd.store(-1);
    g_notify_calls.store(0);
    g_notify_last_fd.store(-1);
    g_notify_fail_fd.store(-1);
}

constexpr int FD_A = 1001;
constexpr int FD_B = 1002;
constexpr uint64_t ID_A = 11;
constexpr uint64_t ID_B = 22;
} // namespace

class TestRxCreditLimiter : public testing::Test {
protected:
    void SetUp() override
    {
        /* 泄漏式单例跨用例共享: 重置开关/记账/钩子, 并清掉本用例可能残留的等待条目。 */
        ResetHooks();
        RxCreditLimiter::Instance().Configure(false, 0);
        RxCreditLimiter::Instance().SetHooks(nullptr, nullptr);
        RxCreditLimiter::Instance().Unpark(FD_A, ID_A);
        RxCreditLimiter::Instance().Unpark(FD_B, ID_B);
    }

    void TearDown() override
    {
        RxCreditLimiter::Instance().Unpark(FD_A, ID_A);
        RxCreditLimiter::Instance().Unpark(FD_B, ID_B);
        RxCreditLimiter::Instance().SetHooks(nullptr, nullptr);
        RxCreditLimiter::Instance().Configure(false, 0);
    }
};

TEST_F(TestRxCreditLimiter, DisabledGrantsEverything)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(false, 4);
    EXPECT_FALSE(limiter.Enabled());
    EXPECT_EQ(limiter.Acquire(1000), 1000U);
    limiter.Release(1000); /* 关闭时 Release 是 no-op, 不得崩溃 */
    EXPECT_EQ(limiter.Acquire(1), 1U);
}

TEST_F(TestRxCreditLimiter, AcquireTruncatesToAvailable)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(true, 10);
    EXPECT_TRUE(limiter.Enabled());
    EXPECT_EQ(limiter.Acquire(4), 4U);
    EXPECT_EQ(limiter.Acquire(8), 6U); /* 只剩 6 */
    EXPECT_EQ(limiter.Acquire(1), 0U); /* 已耗尽 */
    limiter.Release(10); /* 归还本次借出的全部 10 个(4+6) */
    EXPECT_EQ(limiter.Acquire(10), 10U);
}

TEST_F(TestRxCreditLimiter, ReleaseBelowZeroIsClamped)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(true, 8);
    EXPECT_EQ(limiter.Acquire(8), 8U);
    limiter.Release(100); /* 下溢钳到 0 */
    EXPECT_EQ(limiter.Acquire(8), 8U);
}

TEST_F(TestRxCreditLimiter, ConfigureZeroLimitFallsBackToDefault)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(true, 0);
    EXPECT_EQ(limiter.Acquire(128), 128U);
    EXPECT_EQ(limiter.Acquire(1), 0U);
}

TEST_F(TestRxCreditLimiter, NewIdentityIsMonotonic)
{
    auto first = RxCreditLimiter::NewIdentity();
    auto second = RxCreditLimiter::NewIdentity();
    EXPECT_LT(first, second);
    EXPECT_NE(first, 0U);
}

TEST_F(TestRxCreditLimiter, ParkIsIdempotentAndUnparkMatchesIdentity)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Park(FD_A, ID_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.Park(FD_A, ID_A); /* 同 fd 覆盖, 不重复登记 */
    limiter.Park(FD_B, ID_B);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.Unpark(FD_A, ID_A + 1); /* identity 不匹配: 不删 */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.Unpark(FD_A, ID_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.Unpark(FD_B, ID_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestRxCreditLimiter, PumpNotifiesEachWaiterOnceUntilCleared)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(true, 1);
    limiter.SetHooks(&DrainHookOk, &NotifyHookOk);
    EXPECT_EQ(limiter.Acquire(1), 1U);

    limiter.Park(FD_A, ID_A);
    limiter.Park(FD_B, ID_B);
    limiter.Release(1);
    EXPECT_EQ(g_notify_calls.load(), 2);

    /* wake_pending 已置位: 再次释放不重复通知 */
    limiter.Release(1);
    EXPECT_EQ(g_notify_calls.load(), 2);

    limiter.ClearWakePending(FD_A, ID_A);
    limiter.ClearWakePending(FD_B, ID_B);
    limiter.Release(1);
    EXPECT_EQ(g_notify_calls.load(), 4);
}

TEST_F(TestRxCreditLimiter, PumpRetriesAfterNotifyFailure)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Configure(true, 1);
    limiter.SetHooks(nullptr, &NotifyHookOk);
    limiter.Park(FD_A, ID_A);
    g_notify_fail_fd.store(FD_A);

    limiter.Release(1);
    EXPECT_EQ(g_notify_calls.load(), 1);

    /* 失败已清标记: 下次释放重试 */
    g_notify_fail_fd.store(-1);
    limiter.Release(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
}

TEST_F(TestRxCreditLimiter, DrainOwnThreadOnlyDrainsOwnerThread)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.SetHooks(&DrainHookOk, nullptr);
    limiter.Park(FD_A, ID_A); /* owner = 本线程 */

    std::atomic<bool> parked{false};
    std::atomic<bool> quit{false};
    std::thread other([&]() {
        limiter.Park(FD_B, ID_B); /* owner = 工作线程 */
        parked.store(true);
        while (!quit.load()) {
            std::this_thread::yield();
        }
    });
    while (!parked.load()) {
        std::this_thread::yield();
    }

    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 1);
    EXPECT_EQ(g_drain_last_fd.load(), FD_A);
    EXPECT_EQ(g_drain_last_identity.load(), ID_A);

    quit.store(true);
    other.join();
}

TEST_F(TestRxCreditLimiter, DrainOwnThreadUnparksOnFailure)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.SetHooks(&DrainHookOk, nullptr);
    limiter.Park(FD_A, ID_A);
    g_drain_fail_fd.store(FD_A);

    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 1);
    EXPECT_FALSE(limiter.HasWaiters()); /* 连接已失效: 注销等待条目 */
}

TEST_F(TestRxCreditLimiter, DrainOwnThreadIsNoopWithoutHook)
{
    auto &limiter = RxCreditLimiter::Instance();
    limiter.Park(FD_A, ID_A);
    limiter.DrainOwnThread(); /* 无钩子: 不崩溃、不清理 */
    EXPECT_TRUE(limiter.HasWaiters());
}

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

#include "fc/urma_fc_rx_credit_limiter.h"

using namespace ock::ubs::urma;

namespace {
std::atomic<int> g_drain_calls{0};
std::atomic<int> g_drain_last_fd{-1};
std::atomic<uint64_t> g_drain_last_generation{0};
std::atomic<int> g_drain_fail_fd{-1};

std::atomic<int> g_notify_calls{0};
std::atomic<int> g_notify_last_fd{-1};
std::atomic<int> g_notify_fail_fd{-1};

bool DrainHookOk(int fd, uint64_t sockGeneration)
{
    g_drain_calls.fetch_add(1);
    g_drain_last_fd.store(fd);
    g_drain_last_generation.store(sockGeneration);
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
    g_drain_last_generation.store(0);
    g_drain_fail_fd.store(-1);
    g_notify_calls.store(0);
    g_notify_last_fd.store(-1);
    g_notify_fail_fd.store(-1);
}

constexpr int FD_A = 1001;
constexpr int FD_B = 1002;
constexpr uint64_t GEN_A = 11;
constexpr uint64_t GEN_B = 22;
} // namespace

class TestUrmaFcRxCreditLimiter : public testing::Test {
protected:
    void SetUp() override
    {
        /* 泄漏式单例跨用例共享: 关门+重置开关/记账/钩子, 并清掉本用例可能残留的等待条目。 */
        ResetHooks();
        UrmaFcRxCreditLimiter::Instance().Init(false, 0, nullptr, nullptr, nullptr);
        UrmaFcRxCreditLimiter::Instance().Deactivate();
        UrmaFcRxCreditLimiter::Instance().UnparkSocket(FD_A, GEN_A);
        UrmaFcRxCreditLimiter::Instance().UnparkSocket(FD_B, GEN_B);
    }

    void TearDown() override
    {
        UrmaFcRxCreditLimiter::Instance().UnparkSocket(FD_A, GEN_A);
        UrmaFcRxCreditLimiter::Instance().UnparkSocket(FD_B, GEN_B);
        UrmaFcRxCreditLimiter::Instance().Deactivate();
        UrmaFcRxCreditLimiter::Instance().Init(false, 0, nullptr, nullptr, nullptr);
    }
};

TEST_F(TestUrmaFcRxCreditLimiter, DisabledGrantsEverything)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(false, 4, nullptr, nullptr, nullptr);
    EXPECT_FALSE(limiter.Enabled());
    EXPECT_EQ(limiter.AcquireCredit(1000), 1000U);
    limiter.ReleaseCredit(1000); /* 关闭时 ReleaseCredit 是 no-op, 不得崩溃 */
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
}

TEST_F(TestUrmaFcRxCreditLimiter, AcquireCreditTruncatesToAvailable)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 10, nullptr, nullptr, nullptr);
    EXPECT_TRUE(limiter.Enabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.AcquireCredit(8), 6U); /* 只剩 6 */
    EXPECT_EQ(limiter.AcquireCredit(1), 0U); /* 已耗尽 */
    limiter.ReleaseCredit(10);               /* 归还本次借出的全部 10 个(4+6) */
    EXPECT_EQ(limiter.AcquireCredit(10), 10U);
}

TEST_F(TestUrmaFcRxCreditLimiter, ReleaseCreditBelowZeroIsClamped)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 8, nullptr, nullptr, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
    limiter.ReleaseCredit(100); /* 下溢钳到 0 */
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
}

TEST_F(TestUrmaFcRxCreditLimiter, ParkIsIdempotentAndUnparkSocketMatchesGeneration)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.ParkSocket(FD_A, GEN_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.ParkSocket(FD_A, GEN_A); /* 同 fd 覆盖, 不重复登记 */
    limiter.ParkSocket(FD_B, GEN_B);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocket(FD_A, GEN_A + 1); /* sockGeneration 不匹配: 不删 */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_A, GEN_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_B, GEN_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadNotifiesEachWaiterOnceUntilCleared)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1, &DrainHookOk, &NotifyHookOk, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);

    limiter.ParkSocket(FD_A, GEN_A);
    limiter.ParkSocket(FD_B, GEN_B);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);

    /* wake_pending 已置位: 再次释放不重复通知 */
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);

    limiter.ClearWakePending(FD_A, GEN_A);
    limiter.ClearWakePending(FD_B, GEN_B);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 4);
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadRetriesAfterNotifyFailure)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1, nullptr, &NotifyHookOk, nullptr);
    limiter.ParkSocket(FD_A, GEN_A);
    g_notify_fail_fd.store(FD_A);

    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);

    /* 失败已清标记: 下次释放重试 */
    g_notify_fail_fd.store(-1);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
}

TEST_F(TestUrmaFcRxCreditLimiter, DrainOwnThreadOnlyDrainsOwnerThread)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 0, &DrainHookOk, nullptr, nullptr);
    limiter.ParkSocket(FD_A, GEN_A); /* owner = 本线程 */

    std::atomic<bool> parked{false};
    std::atomic<bool> quit{false};
    std::thread other([&]() {
        limiter.ParkSocket(FD_B, GEN_B); /* owner = 工作线程 */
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
    EXPECT_EQ(g_drain_last_generation.load(), GEN_A);

    quit.store(true);
    other.join();
}

TEST_F(TestUrmaFcRxCreditLimiter, DrainOwnThreadUnparksOnFailure)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 0, &DrainHookOk, nullptr, nullptr);
    limiter.ParkSocket(FD_A, GEN_A);
    g_drain_fail_fd.store(FD_A);

    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 1);
    EXPECT_FALSE(limiter.HasWaiters()); /* 连接已失效: 注销等待条目 */
}

TEST_F(TestUrmaFcRxCreditLimiter, DrainOwnThreadIsNoopWhenDeactivated)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 8, &DrainHookOk, nullptr, nullptr);
    limiter.Deactivate(); /* teardown 关门: 钩子保持安装但读者全部早退 */
    limiter.ParkSocket(FD_A, GEN_A);
    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 0); /* 门闸已关: 未排空 */
    EXPECT_TRUE(limiter.HasWaiters()); /* 不崩溃、不清理 */
}

/* ===================== 定向唤醒 (多 poller) ===================== */

namespace {
std::atomic<int> g_wake_owners_calls{0};
std::atomic<bool> g_wake_owners_fail{false};

bool WakeOwnersHook(const std::vector<std::thread::id> &owners)
{
    g_wake_owners_calls.fetch_add(1);
    return owners.size() == 1 && !g_wake_owners_fail.load(); /* 聚合去重后应恰一个属主 */
}
} // namespace

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadWakeOwnersAggregatesAndDedupsUntilServiced)
{
    g_wake_owners_calls.store(0);
    g_wake_owners_fail.store(false);
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 16, nullptr, nullptr, &WakeOwnersHook);
    limiter.ParkSocket(FD_A, GEN_A);
    limiter.ParkSocket(FD_B, GEN_B); /* 同线程 (owner=测试主线程) 名下两个等待连接 */

    /* 释放线程 != owner (如拆链路径的应用线程): 定向唤醒恰一次 (owner 聚合)。 */
    std::thread releaser([&limiter]() { limiter.ReleaseCredit(4); });
    releaser.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* waiter 级 wake_pending 去重: 未结算前不再唤醒。 */
    std::thread releaser2([&limiter]() { limiter.ReleaseCredit(4); });
    releaser2.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* 结算 (清除标记) 后: 释放线程 == owner 时跳过环回唤醒 (其名下等待者由
     * 本线程批尾 DrainOwnThread 结算)——标记置位但钩子零调用。 */
    limiter.ClearWakePending(FD_A, GEN_A);
    limiter.ClearWakePending(FD_B, GEN_B);
    limiter.ReleaseCredit(4);
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* 再结算后跨线程释放恢复定向唤醒。 */
    limiter.ClearWakePending(FD_A, GEN_A);
    limiter.ClearWakePending(FD_B, GEN_B);
    std::thread releaser3([&limiter]() { limiter.ReleaseCredit(4); });
    releaser3.join();
    EXPECT_EQ(2, g_wake_owners_calls.load());

    limiter.UnparkSocket(FD_A, GEN_A);
    limiter.UnparkSocket(FD_B, GEN_B);
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadWakeOwnersFailureRollsBackAllMarks)
{
    g_wake_owners_calls.store(0);
    g_wake_owners_fail.store(false);
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 16, nullptr, nullptr, &WakeOwnersHook);
    limiter.ParkSocket(FD_A, GEN_A);
    limiter.ParkSocket(FD_B, GEN_B);
    g_wake_owners_fail.store(true);

    std::thread releaser([&limiter]() { limiter.ReleaseCredit(4); }); /* 失败: 标记整体回滚 */
    releaser.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    g_wake_owners_fail.store(false);
    std::thread releaser2([&limiter]() { limiter.ReleaseCredit(4); }); /* 回滚后可再次唤醒 */
    releaser2.join();
    EXPECT_EQ(2, g_wake_owners_calls.load());

    limiter.UnparkSocket(FD_A, GEN_A);
    limiter.UnparkSocket(FD_B, GEN_B);
}

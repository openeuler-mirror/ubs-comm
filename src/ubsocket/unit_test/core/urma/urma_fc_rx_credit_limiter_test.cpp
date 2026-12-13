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
        /* The leaky singleton is shared across cases: close the gate, reset the
         * switch/accounting/hooks, and clear any wait entries left by this case. */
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
    limiter.ReleaseCredit(1000); /* ReleaseCredit is a no-op when disabled; it must not crash */
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
}

TEST_F(TestUrmaFcRxCreditLimiter, AcquireCreditTruncatesToAvailable)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 10, nullptr, nullptr, nullptr);
    EXPECT_TRUE(limiter.Enabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.AcquireCredit(8), 6U); /* only 6 left */
    EXPECT_EQ(limiter.AcquireCredit(1), 0U); /* exhausted */
    limiter.ReleaseCredit(10);               /* return all 10 credits taken (4+6) */
    EXPECT_EQ(limiter.AcquireCredit(10), 10U);
}

TEST_F(TestUrmaFcRxCreditLimiter, ReleaseCreditBelowZeroIsClamped)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 8, nullptr, nullptr, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
    limiter.ReleaseCredit(100); /* underflow clamps to 0 */
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
}

TEST_F(TestUrmaFcRxCreditLimiter, ParkIsIdempotentAndUnparkSocketMatchesGeneration)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.ParkSocket(FD_A, GEN_A, 1);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.ParkSocket(FD_A, GEN_A, 1); /* same fd overwrites, no duplicate entry */
    limiter.ParkSocket(FD_B, GEN_B, 1);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocket(FD_A, GEN_A + 1); /* sockGeneration mismatch: not removed */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_A, GEN_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_B, GEN_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadNotifiesEachWaiterOnceUntilCleared)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 2, &DrainHookOk, &NotifyHookOk, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(2), 2U);

    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ParkSocket(FD_B, GEN_B, 1);
    limiter.ReleaseCredit(2);
    EXPECT_EQ(g_notify_calls.load(), 2);

    /* wake_pending is set: a further release does not notify again */
    limiter.ReleaseCredit(2);
    EXPECT_EQ(g_notify_calls.load(), 2);

    limiter.ClearWakePending(FD_A, GEN_A);
    limiter.ClearWakePending(FD_B, GEN_B);
    limiter.ReleaseCredit(2);
    EXPECT_EQ(g_notify_calls.load(), 4);
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadReservesWakeWithinBudget)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 4, nullptr, &NotifyHookOk, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);

    limiter.ParkSocket(FD_A, GEN_A, 3); /* demand exceeds the released amount */
    limiter.ParkSocket(FD_B, GEN_B, 2);
    limiter.ReleaseCredit(2);
    /* The release only pays for one wake: the selected waiter is charged both credits up front
     * (its reservation), so waking a second owner would over-commit the pool. */
    EXPECT_EQ(g_notify_calls.load(), 1);

    /* The pool looks empty to everybody else, but the woken owner finds its credits. */
    EXPECT_EQ(limiter.AcquireCredit(2), 0U);
    const int woken = g_notify_last_fd.load();
    const uint32_t generation = (woken == FD_A) ? GEN_A : GEN_B;
    EXPECT_EQ(limiter.AcquireCreditForWaiter(woken, generation, 2), 2U);
}

TEST_F(TestUrmaFcRxCreditLimiter, GrantReportsReservationBackedCredit)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 4, nullptr, &NotifyHookOk, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(2), 2U);

    /* No reservation outstanding for this connection: a plain pool grant carries no wake mark. */
    auto plain = limiter.AcquireCreditForWaiter(FD_B, GEN_B, 0, 2, 2, nullptr);
    EXPECT_EQ(plain.wrs, 2U);
    EXPECT_FALSE(plain.fromReservation);

    /* A release that pays this waiter's whole demand reserves it up front; consuming that
     * reservation is what lets a parked chain accept a grant below its own floor. */
    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);
    auto reserved = limiter.AcquireCreditForWaiter(FD_A, GEN_A, 0, 1, 1, nullptr);
    EXPECT_EQ(reserved.wrs, 1U);
    EXPECT_TRUE(reserved.fromReservation);

    limiter.UnparkSocket(FD_A, GEN_A);
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadWakesRoundRobinWithinBudget)
{
    constexpr int FD_C = 1003;
    constexpr uint64_t GEN_C = 33;
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 8, nullptr, &NotifyHookOk, nullptr);
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);

    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ParkSocket(FD_B, GEN_B, 1);
    limiter.ParkSocket(FD_C, GEN_C, 1);

    /* A wake only happens once a waiter's whole pending demand is affordable: one released credit
     * pays for one waiter's single-WR demand, so each release wakes one waiter; the round-robin
     * cursor must visit a different waiter each time. */
    int visited[3] = {-1, -1, -1};
    for (int round = 0; round < 3; ++round) {
        limiter.ReleaseCredit(1);
        const int fd = g_notify_last_fd.load();
        visited[round] = fd;
        const uint32_t generation = (fd == FD_A) ? GEN_A : ((fd == FD_B) ? GEN_B : GEN_C);
        limiter.ClearWakePending(fd, generation);
        EXPECT_EQ(limiter.AcquireCreditForWaiter(fd, generation, 1), 1U);
    }
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_NE(visited[0], visited[1]);
    EXPECT_NE(visited[1], visited[2]);
    EXPECT_NE(visited[0], visited[2]);

    limiter.UnparkSocket(FD_C, GEN_C);
}

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadRetriesAfterNotifyFailure)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1, nullptr, &NotifyHookOk, nullptr);
    limiter.ParkSocket(FD_A, GEN_A, 1);
    g_notify_fail_fd.store(FD_A);

    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);

    /* the failure cleared the mark: the next release retries */
    g_notify_fail_fd.store(-1);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
}

TEST_F(TestUrmaFcRxCreditLimiter, DrainOwnThreadOnlyDrainsOwnerThread)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 0, &DrainHookOk, nullptr, nullptr);
    limiter.ParkSocket(FD_A, GEN_A, 1); /* owner = this thread */

    std::atomic<bool> parked{false};
    std::atomic<bool> quit{false};
    std::thread other([&]() {
        limiter.ParkSocket(FD_B, GEN_B, 1); /* owner = the worker thread */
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
    limiter.ParkSocket(FD_A, GEN_A, 1);
    g_drain_fail_fd.store(FD_A);

    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 1);
    EXPECT_FALSE(limiter.HasWaiters()); /* the connection is stale: the wait entry is removed */
}

TEST_F(TestUrmaFcRxCreditLimiter, DrainOwnThreadIsNoopWhenDeactivated)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 8, &DrainHookOk, nullptr, nullptr);
    limiter.Deactivate(); /* teardown closes the gate: hooks stay installed, readers exit early */
    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.DrainOwnThread();
    EXPECT_EQ(g_drain_calls.load(), 0); /* gate closed: nothing drained */
    EXPECT_TRUE(limiter.HasWaiters());  /* no crash, no cleanup */
}

/* ===================== directed wake-up (multi-poller) ===================== */

namespace {
std::atomic<int> g_wake_owners_calls{0};
std::atomic<bool> g_wake_owners_fail{false};

bool WakeOwnersHook(const std::vector<std::thread::id> &owners)
{
    g_wake_owners_calls.fetch_add(1);
    return owners.size() == 1 && !g_wake_owners_fail.load(); /* exactly one owner expected after aggregation */
}
} // namespace

TEST_F(TestUrmaFcRxCreditLimiter, NotifyOtherThreadWakeOwnersAggregatesAndDedupsUntilServiced)
{
    g_wake_owners_calls.store(0);
    g_wake_owners_fail.store(false);
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 16, nullptr, nullptr, &WakeOwnersHook);
    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ParkSocket(FD_B, GEN_B, 1); /* two waiting connections under the same thread (owner = test main thread) */

    /* Releasing thread != owner (e.g. the app thread on a teardown path): exactly one directed
     * wake (owner aggregation). */
    std::thread releaser([&limiter]() { limiter.ReleaseCredit(4); });
    releaser.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* waiter-level wake_pending de-dup: no further wake until serviced. */
    std::thread releaser2([&limiter]() { limiter.ReleaseCredit(4); });
    releaser2.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* After servicing (marks cleared): when the releasing thread == owner, the loopback
     * wake is skipped (its waiters are settled by this thread's batch-tail DrainOwnThread)
     * - the marks are set but the hook is never invoked. */
    limiter.ClearWakePending(FD_A, GEN_A);
    limiter.ClearWakePending(FD_B, GEN_B);
    limiter.ReleaseCredit(4);
    EXPECT_EQ(1, g_wake_owners_calls.load());

    /* After servicing again, a cross-thread release resumes the directed wake. */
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
    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ParkSocket(FD_B, GEN_B, 1);
    g_wake_owners_fail.store(true);

    std::thread releaser([&limiter]() { limiter.ReleaseCredit(4); }); /* failure: all marks rolled back */
    releaser.join();
    EXPECT_EQ(1, g_wake_owners_calls.load());

    g_wake_owners_fail.store(false);
    std::thread releaser2([&limiter]() { limiter.ReleaseCredit(4); }); /* after the rollback the wake works again */
    releaser2.join();
    EXPECT_EQ(2, g_wake_owners_calls.load());

    limiter.UnparkSocket(FD_A, GEN_A);
    limiter.UnparkSocket(FD_B, GEN_B);
}

namespace {
constexpr uint64_t MIB = 1024ULL * 1024ULL;

/* Prefix sums of n WRs with uniform size. */
std::vector<uint64_t> UniformCumBytes(uint32_t n, uint64_t perWr)
{
    std::vector<uint64_t> cum;
    cum.reserve(n + 1U);
    cum.push_back(0);
    for (uint32_t i = 0; i < n; ++i) {
        cum.push_back(cum.back() + perWr);
    }
    return cum;
}
} // namespace

TEST_F(TestUrmaFcRxCreditLimiter, ExactCumBytesFitsWholeByteWindow)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1024, 8 * MIB, nullptr, nullptr, nullptr);
    auto cum = UniformCumBytes(10, MIB);

    /* 8MiB window and eight exact 1MiB WRs: all eight fit (a mean estimate would allow only 7). */
    auto grant = limiter.AcquireCredit(0, 10, 10, cum.data());
    EXPECT_EQ(8U, grant.wrs);
    EXPECT_EQ(8 * MIB, grant.bytes);

    /* The window is full: the next batch is refused. */
    EXPECT_EQ(0U, limiter.AcquireCredit(8, 2, 2, cum.data()).wrs);

    /* Returning the exact bytes re-opens room for exactly two more. */
    limiter.ReleaseCredit(8, 8 * MIB);
    grant = limiter.AcquireCredit(8, 2, 2, cum.data());
    EXPECT_EQ(2U, grant.wrs);
    EXPECT_EQ(2 * MIB, grant.bytes);
    limiter.ReleaseCredit(2, 2 * MIB);
}

TEST_F(TestUrmaFcRxCreditLimiter, CumBytesChargesOnlyTheGrantedPrefix)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1024, 5 * MIB / 2, nullptr, nullptr, nullptr); /* 2.5MiB */
    auto cum = UniformCumBytes(4, MIB);

    auto grant = limiter.AcquireCredit(0, 4, 4, cum.data());
    EXPECT_EQ(2U, grant.wrs);
    EXPECT_EQ(2 * MIB, grant.bytes);
    limiter.ReleaseCredit(grant.wrs, grant.bytes);
}

TEST_F(TestUrmaFcRxCreditLimiter, ByteWindowStillAdmitsOneWrToAvoidStarvation)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 1024, 64 * 1024, nullptr, nullptr, nullptr); /* 64KiB window */
    auto cum = UniformCumBytes(2, MIB); /* each WR alone is larger than the whole window */

    /* Empty pool: one WR is admitted anyway, otherwise the chain could never start. */
    auto grant = limiter.AcquireCredit(0, 1, 2, cum.data());
    EXPECT_EQ(1U, grant.wrs);
    EXPECT_EQ(MIB, grant.bytes);

    /* Pool not empty: the oversized WR is refused until the in-flight one returns. */
    EXPECT_EQ(0U, limiter.AcquireCredit(1, 1, 1, cum.data()).wrs);

    limiter.ReleaseCredit(grant.wrs, grant.bytes);
    EXPECT_EQ(1U, limiter.AcquireCredit(1, 1, 1, cum.data()).wrs);
}

TEST_F(TestUrmaFcRxCreditLimiter, WrDimensionStillCapsWhenBytesAllow)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 2, 8 * MIB, nullptr, nullptr, nullptr);
    auto cum = UniformCumBytes(4, MIB);

    auto grant = limiter.AcquireCredit(0, 4, 4, cum.data());
    EXPECT_EQ(2U, grant.wrs);
    EXPECT_EQ(2 * MIB, grant.bytes);
    EXPECT_EQ(0U, limiter.AcquireCredit(2, 2, 2, cum.data()).wrs);
    limiter.ReleaseCredit(grant.wrs, grant.bytes);
}

TEST_F(TestUrmaFcRxCreditLimiter, DisabledGrantsEverythingWithExactBytes)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(false, 4, 8 * MIB, nullptr, nullptr, nullptr);
    auto cum = UniformCumBytes(4, MIB);

    auto grant = limiter.AcquireCredit(0, 4, 4, cum.data());
    EXPECT_EQ(4U, grant.wrs);
    EXPECT_EQ(4 * MIB, grant.bytes);
    limiter.ReleaseCredit(grant.wrs, grant.bytes); /* no-op when disabled, must not crash */
}

TEST_F(TestUrmaFcRxCreditLimiter, ShardRecyclesCreditsWithoutPoolTouch)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    /* Limits exactly fit one chain, so "the shard absorbed it" is observable from the pool. */
    limiter.Init(true, 4, 4 * MIB, nullptr, nullptr, WakeOwnersHook);
    limiter.ShardFlushThread();
    auto cum = UniformCumBytes(4, MIB);

    auto g0 = limiter.AcquireCredit(0, 4, 4, cum.data());
    ASSERT_EQ(4U, g0.wrs);
    EXPECT_TRUE(limiter.ShardGiveBack(g0.wrs, g0.bytes));
    auto grant = limiter.ShardAdmit(4, 4 * MIB);
    EXPECT_EQ(4U, grant.wrs);
    EXPECT_EQ(4 * MIB, grant.bytes);
    EXPECT_FALSE(grant.fromReservation);
    /* Served from the shard: the pool stays exhausted, nothing leaked back. */
    EXPECT_EQ(0U, limiter.AcquireCredit(0, 1, 1, cum.data()).wrs);

    /* Release + serve again (zero pool interaction), then flush makes the pool whole. */
    EXPECT_TRUE(limiter.ShardGiveBack(grant.wrs, grant.bytes));
    EXPECT_EQ(4U, limiter.ShardAdmit(4, 4 * MIB).wrs);
    EXPECT_TRUE(limiter.ShardGiveBack(4, 4 * MIB));
    limiter.ShardFlushThread();
    EXPECT_EQ(4U, limiter.AcquireCredit(0, 4, 4, cum.data()).wrs);
}

TEST_F(TestUrmaFcRxCreditLimiter, ShardServeNeedsBothDimensions)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 2, 2 * MIB, nullptr, nullptr, WakeOwnersHook);
    limiter.ShardFlushThread();
    auto cum = UniformCumBytes(2, MIB);

    auto g0 = limiter.AcquireCredit(0, 2, 2, cum.data());
    ASSERT_EQ(2U, g0.wrs);
    EXPECT_TRUE(limiter.ShardGiveBack(g0.wrs, g0.bytes));
    /* Byte balance short: decline and flush (the pool was fully used). */
    EXPECT_EQ(0U, limiter.ShardAdmit(2, 2 * MIB + 1).wrs);
    EXPECT_EQ(2U, limiter.AcquireCredit(0, 2, 2, cum.data()).wrs);

    /* Symmetric WR-short decline. */
    EXPECT_TRUE(limiter.ShardGiveBack(2, 2 * MIB));
    EXPECT_EQ(0U, limiter.ShardAdmit(3, MIB).wrs);
    EXPECT_EQ(2U, limiter.AcquireCredit(0, 2, 2, cum.data()).wrs);
}

TEST_F(TestUrmaFcRxCreditLimiter, ShardDeclinesAndFlushesWhenWaitersExist)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 2, 2 * MIB, DrainHookOk, NotifyHookOk, WakeOwnersHook);
    limiter.ShardFlushThread();
    auto cum = UniformCumBytes(2, MIB);
    auto g0 = limiter.AcquireCredit(0, 2, 2, cum.data());
    ASSERT_EQ(2U, g0.wrs);
    EXPECT_TRUE(limiter.ShardGiveBack(g0.wrs, g0.bytes));
    EXPECT_EQ(0U, limiter.AcquireCredit(0, 1, 1, cum.data()).wrs); /* pool fully used */

    /* The waiter's byte demand (8 MiB) exceeds the flush, so the demand-matched wake cannot
     * pre-reserve it and the probe below can see whether the admit decline flushed. */
    limiter.ParkSocket(FD_A, GEN_A, 2, 8 * MIB);
    EXPECT_EQ(0U, limiter.ShardAdmit(1, MIB).wrs);
    EXPECT_EQ(2U, limiter.AcquireCredit(0, 2, 2, cum.data()).wrs); /* admit flushed the hoard */
    EXPECT_FALSE(limiter.ShardGiveBack(1, MIB));
    limiter.UnparkSocket(FD_A, GEN_A);
    limiter.ReleaseCredit(2, 2 * MIB);

    /* Waiters gone: the cache re-engages. */
    EXPECT_TRUE(limiter.ShardGiveBack(g0.wrs, g0.bytes));
    EXPECT_EQ(2U, limiter.ShardAdmit(2, 2 * MIB).wrs);
    limiter.ShardFlushThread();
}

TEST_F(TestUrmaFcRxCreditLimiter, ShardStaysOffWithoutWakeOwnersHook)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 4, 4 * MIB, nullptr, NotifyHookOk, nullptr); /* EPOLL mode */
    limiter.ShardFlushThread();
    auto cum = UniformCumBytes(4, MIB);

    EXPECT_FALSE(limiter.ShardGiveBack(4, 4 * MIB)); /* declined: cache off */
    EXPECT_EQ(0U, limiter.ShardAdmit(4, 4 * MIB).wrs);
    EXPECT_EQ(4U, limiter.AcquireCredit(0, 4, 4, cum.data()).wrs);
}

TEST_F(TestUrmaFcRxCreditLimiter, ParkStatCountsEventsAndKeepsMaxDuration)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 10, 0, nullptr, nullptr, nullptr);
    EXPECT_FALSE(limiter.StatEnabled()); /* default off: reports are no-ops */
    limiter.ReportSlotParked(false);
    const uint64_t baseCount = limiter.ParkCount();
    const uint64_t baseRepeat = limiter.RepeatParkCount();
    EXPECT_EQ(limiter.ParkCount(), baseCount); /* still not counted while disabled */
    limiter.SetStatEnabled(true);
    const uint64_t baseMax = limiter.MaxParkDurationNs();
    const uint64_t baseTotal = limiter.TotalParkDurationNs();
    limiter.ReportSlotParked(false);
    limiter.ReportSlotParked(true);
    EXPECT_EQ(limiter.ParkCount(), baseCount + 2U);
    EXPECT_EQ(limiter.RepeatParkCount(), baseRepeat + 1U);
    limiter.ReportSlotResumed(100);
    limiter.ReportSlotResumed(300);
    limiter.ReportSlotResumed(200); /* below the running max, must not lower it */
    EXPECT_EQ(limiter.MaxParkDurationNs(), (baseMax >= 300U) ? baseMax : 300U);
    EXPECT_EQ(limiter.TotalParkDurationNs(), baseTotal + 600U);

    /* parkedWaiters is the live wait-table size; wakeCount moves only on real wakes. */
    const uint64_t baseWake = limiter.WakeCount();
    limiter.Init(true, 4, 0, nullptr, &NotifyHookOk, nullptr);
    limiter.AcquireCredit(4);
    limiter.ParkSocket(FD_A, GEN_A, 2);
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    limiter.ReleaseCredit(2); /* affordable: wakes FD_A (demand 2) */
    EXPECT_EQ(limiter.WakeCount(), baseWake + 1U);
    limiter.UnparkSocket(FD_A, GEN_A);
    EXPECT_EQ(limiter.WaitingCount(), 0U);
    limiter.SetStatEnabled(false); /* don't leak the switch into later cases */
}

TEST_F(TestUrmaFcRxCreditLimiter, ZeroGrantCountsPoolExhaustedAdmissions)
{
    auto &limiter = UrmaFcRxCreditLimiter::Instance();
    limiter.Init(true, 2, 0, nullptr, nullptr, nullptr);
    limiter.SetStatEnabled(true);
    /* Leaky singleton: assert deltas over the baseline. */
    const uint64_t baseZero = limiter.ZeroGrantCount();
    limiter.AcquireCredit(2); /* exhaust the pool */
    EXPECT_EQ(limiter.AcquireCredit(0, 2, 2, nullptr).wrs, 0U); /* take == 0: pool exhausted */
    EXPECT_EQ(limiter.ZeroGrantCount(), baseZero + 1U);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(limiter.AcquireCredit(0, 1, 1, nullptr).wrs, 1U); /* partial grant: not a zero grant */
    EXPECT_EQ(limiter.ZeroGrantCount(), baseZero + 1U);
}

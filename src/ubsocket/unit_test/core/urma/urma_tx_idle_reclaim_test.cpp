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
#include <tuple>
#include <vector>

#include "common/ubsocket_defines.h"
#include "core/urma/fc/urma_fc_tx_credit_limiter.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"

using namespace ock::ubs::urma;

namespace {
constexpr int TEST_FD = 9001;

int DummyNotify(int, uint64_t)
{
    return 0;
}
} // namespace

class TxIdleReclaimTest : public testing::Test {
protected:
    void SetUp() override
    {
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(true, 1024 * 1024, &DummyNotify);
        UrmaFcTxCreditLimiter::Instance().SetStatEnabled(true);
        UrmaFcTxCreditLimiter::Instance().SetShardChunkBytes(0);
        UrmaFcTxCreditLimiter::Instance().SetReleaseFoldThreshold(0);
    }
    void TearDown() override
    {
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
    }
};

TEST_F(TxIdleReclaimTest, ChargeAndAckCancelOut)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(1000, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
    sock.TxCredit().DecreaseTxInflight(1000);
    EXPECT_EQ(0, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, DecreaseTxInflightClampsToTracked)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(400U, sock.TxCredit().DecreaseTxInflight(400));
    EXPECT_EQ(600, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
    /* Request more than tracked: claim everything that is left. */
    EXPECT_EQ(600U, sock.TxCredit().DecreaseTxInflight(10000));
    EXPECT_EQ(0, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
    /* Already drained: no negative balance, no claim. */
    EXPECT_EQ(0U, sock.TxCredit().DecreaseTxInflight(100));
}

TEST_F(TxIdleReclaimTest, DecreaseTxInflightZeroBytesIsNoop)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().IncreaseTxInflight(500);
    EXPECT_EQ(0U, sock.TxCredit().DecreaseTxInflight(0));
    EXPECT_EQ(500, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
}

/* Error path drains first; a late ACK for the same bytes must not return credit again. */
TEST_F(TxIdleReclaimTest, AckAfterErrorDrainDoesNotDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.TxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(1000U, limiter.OutstandingBytes());

    sock.TxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));

    /* Late ACK mirrors ReleaseHeadBlockRefs: claim returns 0, so nothing is released. */
    const uint64_t claimed = sock.TxCredit().DecreaseTxInflight(1000);
    EXPECT_EQ(0U, claimed);
    if (claimed != 0) {
        sock.TxCredit().ReleaseTxCreditWithLedger(claimed, true);
    }
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* ACK first; the later error drain sees nothing and does not release again. */
TEST_F(TxIdleReclaimTest, ErrorDrainAfterAckDoesNotDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.TxCredit().IncreaseTxInflight(1000);

    const uint64_t claimed = sock.TxCredit().DecreaseTxInflight(1000);
    ASSERT_EQ(1000U, claimed);
    sock.TxCredit().ReleaseTxCreditWithLedger(claimed, true);
    EXPECT_EQ(0U, limiter.OutstandingBytes());

    sock.TxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(TxIdleReclaimTest, PartialAckThenErrorDrainsResidual)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.TxCredit().IncreaseTxInflight(1000);

    const uint64_t acked = sock.TxCredit().DecreaseTxInflight(400);
    ASSERT_EQ(400U, acked);
    sock.TxCredit().ReleaseTxCreditWithLedger(acked, true);
    EXPECT_EQ(600U, limiter.OutstandingBytes());

    sock.TxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* Concurrent ACK claims racing the error drain: each charged byte is claimed by exactly one
 * side, so the pool still owes exactly the bytes the racers are holding (no double release). */
TEST_F(TxIdleReclaimTest, ConcurrentClaimsWithErrorDrainAccountEachByteOnce)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kTotal = 100000;
    constexpr int kThreads = 4;
    constexpr uint64_t kPer = kTotal / kThreads;

    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(kTotal, limiter.AcquireCredit(kTotal));
    sock.TxCredit().IncreaseTxInflight(kTotal);

    std::atomic<uint64_t> totalClaimed{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&sock, &totalClaimed]() {
            totalClaimed.fetch_add(sock.TxCredit().DecreaseTxInflight(kPer), std::memory_order_relaxed);
        });
    }
    sock.TxCredit().ReleaseInFlightTxCredit();
    for (auto &t : threads) {
        t.join();
    }

    EXPECT_EQ(0, sock.TxCredit().inflightCredit.load(std::memory_order_relaxed));
    EXPECT_LE(totalClaimed.load(std::memory_order_relaxed), kTotal);
    /* Drained bytes left the pool; the bytes claimed by the racers are still owed by it. */
    EXPECT_EQ(totalClaimed.load(std::memory_order_relaxed), limiter.OutstandingBytes());
}

TEST_F(TxIdleReclaimTest, ReclaimIdleCreditCreditsLedger)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().ReclaimIdleCredit(500);
    EXPECT_EQ(500, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, ReleaseWithLedgerConsumesReclaimedFirst)
{
    UrmaSocket sock(TEST_FD);
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_EQ(800, limiter.AcquireCredit(800));
    sock.TxCredit().ReclaimIdleCredit(800);
    limiter.ReleaseCredit(800);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    sock.TxCredit().ReleaseTxCreditWithLedger(800, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, ReleaseWithLedgerPartialConsumeThenPool)
{
    UrmaSocket sock(TEST_FD);
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.TxCredit().ReclaimIdleCredit(1000);
    limiter.ReleaseCredit(1000);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    sock.TxCredit().ReleaseTxCreditWithLedger(400, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(600, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
    sock.TxCredit().ReleaseTxCreditWithLedger(400, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(200, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, ReleaseWithLedgerNoReclaimedGoesToPool)
{
    UrmaSocket sock(TEST_FD);
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_EQ(300, limiter.AcquireCredit(300));
    EXPECT_EQ(300U, limiter.OutstandingBytes());
    sock.TxCredit().ReleaseTxCreditWithLedger(300, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(TxIdleReclaimTest, ReleaseWithLedgerZeroBytesIsNoop)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().ReleaseTxCreditWithLedger(0, false);
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, BeginReclaimIdleExclusiveGuard)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    EXPECT_TRUE(limiter.BeginReclaimIdle(0));
    EXPECT_FALSE(limiter.BeginReclaimIdle(0));
    limiter.EndReclaimIdle();
    EXPECT_TRUE(limiter.BeginReclaimIdle(0));
    limiter.EndReclaimIdle();
}

TEST_F(TxIdleReclaimTest, BeginReclaimIdleRateLimited)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    EXPECT_TRUE(limiter.BeginReclaimIdle(0));
    limiter.EndReclaimIdle();
    /* With a huge minInterval, the second call should be rate-limited out */
    EXPECT_FALSE(limiter.BeginReclaimIdle(100000000000ULL));
}

TEST_F(TxIdleReclaimTest, IdleReclaimCountIncrements)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    const uint64_t before = limiter.IdleReclaimCount();
    limiter.IncIdleReclaimCount();
    EXPECT_EQ(before + 1, limiter.IdleReclaimCount());
}

TEST_F(TxIdleReclaimTest, FullReclaimScenario)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(4096, limiter.AcquireCredit(4096));
    EXPECT_EQ(4096U, limiter.OutstandingBytes());
    sock.TxCredit().ReclaimIdleCredit(4096);
    limiter.ReleaseCredit(4096);
    limiter.IncIdleReclaimCount();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(4096, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
    sock.TxCredit().ReleaseTxCreditWithLedger(4096, false);
    sock.TxCredit().DecreaseTxInflight(4096);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, ClosePathNoDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    EXPECT_EQ(1000U, limiter.OutstandingBytes());
    sock.TxCredit().ReleaseTxCreditWithLedger(1000, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(TxIdleReclaimTest, ReclaimThenCloseNoDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(500, limiter.AcquireCredit(500));
    sock.TxCredit().ReclaimIdleCredit(500);
    limiter.ReleaseCredit(500);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    sock.TxCredit().DecreaseTxInflight(500);
    sock.TxCredit().ReleaseTxCreditWithLedger(500, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(TxIdleReclaimTest, ReclaimIdleCreditAccumulates)
{
    UrmaSocket sock(TEST_FD);
    sock.TxCredit().ReclaimIdleCredit(300);
    sock.TxCredit().ReclaimIdleCredit(200);
    EXPECT_EQ(500, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
    sock.TxCredit().ReleaseTxCreditWithLedger(500, false);
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

TEST_F(TxIdleReclaimTest, CollectIdleWaitersReturnsParkedDemand)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD); /* the wait registration is embedded in its socket */
    limiter.ParkSocket(sock.TxCredit().waiter, TEST_FD, 1, 4096);
    std::vector<std::tuple<int, uint64_t, uint64_t>> idle;
    limiter.CollectIdleWaiters(0, idle);
    ASSERT_FALSE(idle.empty());
    EXPECT_EQ(TEST_FD, std::get<0>(idle[0]));
    EXPECT_EQ(4096U, std::get<2>(idle[0]));
    limiter.UnparkSocket(sock.TxCredit().waiter);
}

/* Regression: reclaim releases park demand (wantBytes) that was NEVER acquired from the pool.
 * ReleaseCredit must clamp to the actual used_ and return only the real freed amount.
 * The ledger must be credited with the actual freed amount, not wantBytes, otherwise future
 * ACKs are absorbed by an over-credited ledger and credit never returns to the pool. */
TEST_F(TxIdleReclaimTest, ReclaimUnderflowCreditsLedgerWithActualReleaseOnly)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    /* Pool has 1MB. Acquire only 492 bytes so used_ = 492. */
    ASSERT_EQ(492, limiter.AcquireCredit(492));
    EXPECT_EQ(492U, limiter.OutstandingBytes());
    /* Reclaim wants 1MB (>> used_). ReleaseCredit(fromReclaim=true) must clamp to 492. */
    const uint64_t actual = limiter.ReleaseCredit(1024 * 1024, true);
    EXPECT_EQ(492U, actual);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    /* Ledger must be credited with 492 (actual), not 1MB (wantBytes). */
    sock.TxCredit().ReclaimIdleCredit(actual);
    EXPECT_EQ(492, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
    /* Later ACK for 492 bytes: ledger absorbs 492, 0 goes to pool. Correct — reclaim released
     * exactly 492 from the pool, so the ACK's 492 must not double-return. */
    sock.TxCredit().ReleaseTxCreditWithLedger(492, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

/* Regression: if reclaim credits ledger with wantBytes (bug), a later ACK is fully absorbed
 * and credit never returns to the pool — proving the underflow bug's cascading effect. */
TEST_F(TxIdleReclaimTest, ReclaimOvercreditedLedgerAbsorbsAckAndFreezesPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(492, limiter.AcquireCredit(492));
    /* Bug: credit ledger with full wantBytes (1MB) instead of actual (492). */
    const uint64_t wantBytes = 1024 * 1024;
    sock.TxCredit().ReclaimIdleCredit(wantBytes);
    limiter.ReleaseCredit(wantBytes, true); /* underflow: clamps to 0, frees only 492 */
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    /* Socket acquires fresh credit and sends. ACK returns 1MB. */
    ASSERT_EQ(1024 * 1024, limiter.AcquireCredit(1024 * 1024));
    EXPECT_EQ(1024 * 1024, limiter.OutstandingBytes());
    sock.TxCredit().ReleaseTxCreditWithLedger(1024 * 1024, false);
    /* BUG: ledger (1MB) absorbs the entire ACK → pool stays at 1MB instead of returning to 0.
     * This test documents the bug; the fix credits ledger with actualReleased (492), so a
     * 1MB ACK would return 1MB - 492 to the pool. */
    EXPECT_EQ(1024 * 1024, limiter.OutstandingBytes()); /* frozen: credit never returned */
    EXPECT_EQ(0, sock.TxCredit().reclaimedCredit.load(std::memory_order_relaxed));
}

/* ReleaseCredit returns actual freed amount for normal (non-reclaim) calls too. */
TEST_F(TxIdleReclaimTest, ReleaseCreditReturnsActualFreed)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    EXPECT_EQ(600U, limiter.ReleaseCredit(600, false));
    EXPECT_EQ(400U, limiter.OutstandingBytes());
    EXPECT_EQ(400U, limiter.ReleaseCredit(600, false)); /* underflow: clamps, frees 400 */
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

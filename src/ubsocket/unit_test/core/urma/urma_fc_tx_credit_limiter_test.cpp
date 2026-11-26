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

#include "fc/urma_fc_tx_credit_limiter.h"

using namespace ock::ubs::urma;

namespace {
std::atomic<int> g_notify_calls{0};
std::atomic<int> g_notify_last_fd{-1};
std::atomic<uint64_t> g_notify_last_generation{0};
std::atomic<int> g_notify_fail_fd{-1};
std::atomic<int> g_notify_mode{0}; /* one-shot: 1 = re-park the fd, 2 = close the gate */
constexpr int kMaxWakeSeq = 8;
int g_notify_seq_fds[kMaxWakeSeq] = {}; /* wake order, written by the hook under the test's control */

int NotifyHook(int fd, uint64_t sockGeneration)
{
    const int slot = g_notify_calls.fetch_add(1);
    g_notify_last_fd.store(fd);
    g_notify_last_generation.store(sockGeneration);
    if (slot < kMaxWakeSeq) {
        g_notify_seq_fds[slot] = fd;
    }
    /* Reentrancy check: notify runs unlocked, so an owner may re-park (or teardown may close the
     * gate) before the failure handler puts a target back. */
    const int mode = g_notify_mode.exchange(0);
    if (mode == 1) {
        UrmaFcTxCreditLimiter::Instance().ParkSocket(fd, sockGeneration, 64 * 1024);
    } else if (mode == 2) {
        UrmaFcTxCreditLimiter::Instance().Deactivate();
    }
    return fd == g_notify_fail_fd.load() ? -1 : 0;
}

void ResetHooks()
{
    g_notify_calls.store(0);
    g_notify_last_fd.store(-1);
    g_notify_last_generation.store(0);
    g_notify_fail_fd.store(-1);
    g_notify_mode.store(0);
    for (int i = 0; i < kMaxWakeSeq; ++i) {
        g_notify_seq_fds[i] = -1;
    }
}

constexpr int FD_A = 2001;
constexpr int FD_B = 2002;
constexpr int FD_C = 2003;
constexpr uint64_t GEN_A = 11;
constexpr uint64_t GEN_B = 22;
constexpr uint64_t GEN_C = 33;
} // namespace

class TestUrmaFcTxCreditLimiter : public testing::Test {
protected:
    void SetUp() override
    {
        /* The leaky singleton is shared across cases: reset the switch, the accounting, the
         * shard configs (borrow chunk + release fold threshold) and the wait table (Init
         * clears it) before every case. */
        ResetHooks();
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
        UrmaFcTxCreditLimiter::Instance().SetShardChunkBytes(0);
        UrmaFcTxCreditLimiter::Instance().SetReleaseFoldThreshold(0);
        /* Every counter is stat-gated now: turn the collection on by default so the
         * per-case counter assertions keep seeing the events; the dark path has its
         * own dedicated case below. */
        UrmaFcTxCreditLimiter::Instance().SetStatEnabled(true);
        UrmaFcTxCreditLimiter::Instance().Deactivate();
    }

    void TearDown() override
    {
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
    }
};

TEST_F(TestUrmaFcTxCreditLimiter, DisabledGrantsEverything)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(false, 4, &NotifyHook);
    EXPECT_FALSE(limiter.Enabled());
    EXPECT_FALSE(limiter.Active());
    EXPECT_TRUE(limiter.CanAcquire(1000));
    EXPECT_EQ(limiter.AcquireCredit(1000), 1000U);
    limiter.ReleaseCredit(1000); /* a no-op when disabled; must not crash */
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
}

TEST_F(TestUrmaFcTxCreditLimiter, AcquireCreditZeroShortCircuits)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(0), 0U); /* byte-free plan: neither consumes nor counts a deny */
    EXPECT_EQ(limiter.AcquireCredit(1), 1U); /* the window is still free */
}

/* All-or-nothing: a batch that does not fit is denied whole, never partially admitted. */
TEST_F(TestUrmaFcTxCreditLimiter, AcquireCreditIsAllOrNothing)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    EXPECT_TRUE(limiter.Enabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.AcquireCredit(8), 0U); /* 8 > 6 left: denied, the 6 stay unused */
    EXPECT_TRUE(limiter.CanAcquire(6));
    EXPECT_FALSE(limiter.CanAcquire(7));
    EXPECT_EQ(limiter.AcquireCredit(6), 6U);
    EXPECT_EQ(limiter.AcquireCredit(1), 0U); /* exhausted */
    limiter.ReleaseCredit(10);               /* return everything in flight */
    EXPECT_EQ(limiter.AcquireCredit(10), 10U);
}

/* A single message larger than the whole window is granted in full only while the pool is empty. */
/* UBS_FC_STAT_ENABLE off (default): the park-duration/repeat accounting must stay dark. */
/* ---- Pre-borrow shard (UBS_FC_TX_CREDIT_SHARD_CHUNK) ---- */

TEST_F(TestUrmaFcTxCreditLimiter, ShardDisabledFallsBackToPoolPath)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(0); /* default: disabled */
    EXPECT_FALSE(limiter.ShardEnabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.BorrowCount(), 0U);
    EXPECT_EQ(limiter.CurrentAccountSlot(), -1);
}

TEST_F(TestUrmaFcTxCreditLimiter, ShardBorrowAmortizesPoolCas)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    EXPECT_EQ(limiter.AcquireCredit(3), 3U); /* borrow chunk 4, spend 3, residual 1 */
    EXPECT_EQ(limiter.BorrowCount(), 1U);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U); /* account hit: zero pool CAS */
    EXPECT_EQ(limiter.BorrowCount(), 1U);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U); /* residual spent: borrow again */
    EXPECT_EQ(limiter.BorrowCount(), 2U);
    EXPECT_EQ(limiter.OutstandingBytes(), 8U);
}

TEST_F(TestUrmaFcTxCreditLimiter, ShardReleaseGoesToPoolWhenNoWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    EXPECT_EQ(limiter.AcquireCredit(3), 3U);  /* borrow chunk 4, spend 3, residual 1 */
    EXPECT_EQ(limiter.BorrowCount(), 1U);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);  /* account hit, residual 0 */
    EXPECT_EQ(limiter.BorrowCount(), 1U);
    /* Threshold 0 (fixture reset): every ReleaseCreditEx folds at once = the plain pool */
    limiter.ReleaseCreditEx(4);
    EXPECT_EQ(limiter.OutstandingBytes(), 0U);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);  /* re-borrow chunk 4 */
    EXPECT_EQ(limiter.BorrowCount(), 2U);
    EXPECT_EQ(limiter.OutstandingBytes(), 4U);
}

TEST_F(TestUrmaFcTxCreditLimiter, ShardReleaseGoesToPoolWhenWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    limiter.ParkSocket(FD_A, GEN_A, 2); /* a waiter forces the exact pool view */
    limiter.ReleaseCreditEx(4);
    EXPECT_EQ(limiter.WaitingCount(), 0U); /* matched wake fired (pool path) */
    EXPECT_EQ(limiter.OutstandingBytes(), 0U);
}

TEST_F(TestUrmaFcTxCreditLimiter, ShardReclaimDrainsAccounts)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    EXPECT_EQ(limiter.AcquireCredit(3), 3U); /* borrow chunk 4, residual 1 */
    limiter.ShardReclaimAll();
    EXPECT_EQ(limiter.OutstandingBytes(), 3U); /* residual folded back into the pool */
    EXPECT_EQ(limiter.ReclaimCount(), 1U);
}

TEST_F(TestUrmaFcTxCreditLimiter, ShardFoldBackOnDeny)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(8);
    EXPECT_EQ(limiter.AcquireCredit(3), 3U); /* borrow chunk 8, residual 5 */
    EXPECT_EQ(limiter.AcquireCredit(8), 0U); /* denied: residual folded back first */
    EXPECT_EQ(limiter.FoldBackCount(), 1U);
    EXPECT_EQ(limiter.DenyCount(), 2U);      /* chunk borrow deny + retry deny */
    limiter.ReleaseCredit(3);
    EXPECT_EQ(limiter.AcquireCredit(8), 8U); /* empty pool: chunk re-borrowed */
}

/* ---- Poller release shard (SetReleaseFoldThreshold) ---- */

/* Threshold 0: every ReleaseCreditEx folds straight into the pool (= the no-shard baseline). */
TEST_F(TestUrmaFcTxCreditLimiter, ReleaseShardThresholdZeroFoldsDirectToPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(0);
    EXPECT_FALSE(limiter.ReleaseShardEnabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U); /* borrow chunk 4, spend 4 */
    limiter.ReleaseCreditEx(4);
    EXPECT_EQ(limiter.OutstandingBytes(), 0U); /* folded straight into the pool */
    EXPECT_EQ(limiter.ReleaseFoldCount(), 1U);
    EXPECT_EQ(limiter.ReleaseShardResidual(), 0U);
}

/* Below threshold: ack bytes stay in this thread's shard, pool view unchanged; a drain restores it. */
TEST_F(TestUrmaFcTxCreditLimiter, ReleaseShardAccumulatesBelowThreshold)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(8);
    EXPECT_TRUE(limiter.ReleaseShardEnabled());
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    limiter.ReleaseCreditEx(2);
    EXPECT_EQ(limiter.ReleaseFoldCount(), 0U);
    EXPECT_EQ(limiter.ReleaseShardResidual(), 2U);
    EXPECT_EQ(limiter.OutstandingBytes(), 4U); /* shard residual keeps the pool view unchanged */
    limiter.DrainAllReleaseShards();
    EXPECT_EQ(limiter.OutstandingBytes(), 2U); /* drained back: pool view exact again */
    EXPECT_EQ(limiter.ReleaseShardResidual(), 0U);
}

/* Crossing the threshold folds once; the folded bytes are the shard's full balance. */
TEST_F(TestUrmaFcTxCreditLimiter, ReleaseShardFoldsAtThreshold)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(8);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U); /* pool full: used 8, all in flight */
    limiter.ReleaseCreditEx(3);
    EXPECT_EQ(limiter.ReleaseFoldCount(), 0U);
    limiter.ReleaseCreditEx(3);
    limiter.ReleaseCreditEx(2); /* 3+3+2 = 8 >= threshold: fold fires on this call */
    EXPECT_EQ(limiter.ReleaseFoldCount(), 1U);
    EXPECT_EQ(limiter.OutstandingBytes(), 0U);
    EXPECT_EQ(limiter.ReleaseShardResidual(), 0U);
}

/* Tier-1: the acquire slow path drains all shards, then the exact view admits. */
TEST_F(TestUrmaFcTxCreditLimiter, AcquireSlowPathDrainsReleaseShards)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(8);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U); /* pool full: used 8 */
    limiter.ReleaseCreditEx(3);              /* ack lands in the shard; pool still shows 8 */
    EXPECT_EQ(limiter.OutstandingBytes(), 8U);
    EXPECT_EQ(limiter.AcquireCredit(4), 0U); /* deny: shard drains on the slow path */
    EXPECT_EQ(limiter.OutstandingBytes(), 5U); /* drained residual back in the pool view */
    EXPECT_EQ(limiter.AcquireCredit(3), 3U); /* exact view admits now */
}

/* Park reclaim covers both tiers: writer account + release shard residuals. */
TEST_F(TestUrmaFcTxCreditLimiter, ShardReclaimAllCoversReleaseShards)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(8);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U); /* borrow 4, spend 4 */
    EXPECT_EQ(limiter.AcquireCredit(2), 2U); /* borrow 4, spend 2: account residual 2 */
    limiter.ReleaseCreditEx(3);              /* ack: shard residual 3 */
    limiter.ShardReclaimAll();
    EXPECT_EQ(limiter.ReclaimCount(), 1U);   /* writer-account tier */
    EXPECT_EQ(limiter.OutstandingBytes(), 3U); /* used == inflight; both tiers folded */
    EXPECT_EQ(limiter.ReleaseShardResidual(), 0U);
    EXPECT_EQ(limiter.ReleaseFoldCount(), 0U); /* drain is a reclaim, not a threshold fold */
}

/* Gate close folds every shard residual out of the ledger (ReleaseCredit would early-return). */
TEST_F(TestUrmaFcTxCreditLimiter, DeactivateFoldsReleaseShardResidual)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetShardChunkBytes(4);
    limiter.SetReleaseFoldThreshold(8);
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    limiter.ReleaseCreditEx(2); /* shard residual 2, below threshold */
    limiter.Deactivate();
    EXPECT_EQ(limiter.OutstandingBytes(), 2U); /* residual folded out: used == inflight */
}

/* UBS_FC_STAT_ENABLE off: EVERY counter stays dark - the data plane pays no stat work. */
TEST_F(TestUrmaFcTxCreditLimiter, StatDisabledKeepsAllCountersDark)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetStatEnabled(false);
    EXPECT_FALSE(limiter.StatEnabled());
    limiter.SetShardChunkBytes(4);
    /* Max/Total park durations are process-lifetime accumulators: assert the dark activity
     * adds NOTHING (delta assertion), never absolute values (earlier cases already grew them). */
    const uint64_t maxBefore = limiter.MaxParkDurationNs();
    const uint64_t totalBefore = limiter.TotalParkDurationNs();
    EXPECT_EQ(limiter.AcquireCredit(6), 6U);
    EXPECT_EQ(limiter.AcquireCredit(8), 0U);  /* denied: shard borrow fails on the low pool */
    limiter.ParkSocket(FD_A, GEN_A, 8);       /* parked without the KPI switch */
    limiter.ReleaseCredit(6);                 /* frees 6, wakes fd A */
    EXPECT_EQ(limiter.ParkCount(), 0U);
    EXPECT_EQ(limiter.RepeatParkCount(), 0U);
    EXPECT_EQ(limiter.MaxParkDurationNs(), maxBefore);
    EXPECT_EQ(limiter.TotalParkDurationNs(), totalBefore);
    EXPECT_EQ(limiter.WakeCount(), 0U);
    EXPECT_EQ(limiter.DenyCount(), 0U);
    EXPECT_EQ(limiter.GateSkipCount(), 0U);
    EXPECT_EQ(limiter.MatchMissCount(), 0U);
    EXPECT_EQ(limiter.BorrowCount(), 0U);
    EXPECT_EQ(limiter.FoldBackCount(), 0U);
    EXPECT_EQ(limiter.ReleaseFoldCount(), 0U);
    EXPECT_EQ(limiter.WaitingCount(), 0U); /* functional state: taken by the matched release */
}

/* UBS_FC_STAT_ENABLE on: park/repeat/duration accounting and the export getters light up. */
TEST_F(TestUrmaFcTxCreditLimiter, StatEnabledTracksParkRepeatAndDuration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    limiter.SetStatEnabled(true);
    EXPECT_TRUE(limiter.StatEnabled());
    limiter.AcquireCredit(6);
    EXPECT_EQ(limiter.AcquireCredit(8), 0U);
    const uint64_t totalBefore = limiter.TotalParkDurationNs();
    limiter.ParkSocket(FD_A, GEN_A, 8); /* first park of fd A */
    limiter.AcquireCredit(8);           /* denied again: the pool still holds 6 */
    limiter.ParkSocket(FD_A, GEN_A, 8); /* re-park on the live entry: repeat */
    EXPECT_EQ(limiter.ParkCount(), 2U);
    EXPECT_EQ(limiter.RepeatParkCount(), 1U);
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    limiter.ReleaseCredit(6); /* free window now fits the demand: matched wake */
    EXPECT_EQ(limiter.WakeCount(), 1U);
    EXPECT_EQ(limiter.WaitingCount(), 0U);
    EXPECT_GT(limiter.TotalParkDurationNs(), totalBefore); /* the matched park got accounted */
    EXPECT_EQ(limiter.GateSkipCount(), 0U); /* available 10 was never below min_want 8 */
}

TEST_F(TestUrmaFcTxCreditLimiter, OversizeGrantedOnlyWhenEmpty)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(400), 400U); /* empty pool: bounded overshoot */
    EXPECT_EQ(limiter.AcquireCredit(1), 0U);     /* once in flight the normal limit holds */
    limiter.ReleaseCredit(400);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
}

TEST_F(TestUrmaFcTxCreditLimiter, CanAcquireIsRacyHint)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    EXPECT_TRUE(limiter.CanAcquire(1 << 20)); /* empty pool: oversize would be granted */
    EXPECT_EQ(limiter.AcquireCredit(4), 4U);
    EXPECT_FALSE(limiter.CanAcquire(1));
}

TEST_F(TestUrmaFcTxCreditLimiter, ReleaseCreditBelowZeroIsClamped)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
    limiter.ReleaseCredit(100); /* underflow clamps to 0 */
    EXPECT_EQ(limiter.AcquireCredit(8), 8U);
}

TEST_F(TestUrmaFcTxCreditLimiter, ReleaseCreditWithoutOutstandingBytesDoesNotWake)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    limiter.ParkSocket(FD_A, GEN_A, 1);
    limiter.ReleaseCredit(1); /* nothing outstanding: freed == 0, no wake-up */
    EXPECT_EQ(g_notify_calls.load(), 0);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocket(FD_A, GEN_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, ParkIsIdempotentAndUnparkSocketMatchesGeneration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    EXPECT_NE(limiter.ParkSocket(FD_A, GEN_A, 1), 0U);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.ParkSocket(FD_A, GEN_A, 2); /* same fd overwrites its entry */
    limiter.ParkSocket(FD_B, GEN_B, 1);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocket(FD_A, GEN_A + 1); /* sockGeneration mismatch: not removed */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_A, GEN_A);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_B, GEN_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Close path: UnparkSocketAny takes an entry whose generation no longer matches - the
 * notify-failure reinsert orphan (review B3-04) - while UnparkSocket correctly leaves it. */
TEST_F(TestUrmaFcTxCreditLimiter, UnparkSocketAnyRemovesStaleGenerationEntry)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    EXPECT_GT(limiter.ParkSocket(FD_A, GEN_A, 4), 0U);
    limiter.UnparkSocket(FD_A, GEN_A + 1); /* generation mismatch: the orphan lingers */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketAny(FD_A); /* the fd is dying: any entry on it goes */
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(limiter.AcquireCredit(10), 10U); /* pool fully admittable again */
}

TEST_F(TestUrmaFcTxCreditLimiter, UnparkSocketIfEpochKeepsNewerRegistration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    const uint64_t first = limiter.ParkSocket(FD_A, GEN_A, 1);
    const uint64_t second = limiter.ParkSocket(FD_A, GEN_A, 1); /* another writer parked after us */
    EXPECT_NE(first, second);

    /* The stale epoch must not remove the live registration of the other writer. */
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A, first);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A, 0); /* 0 == not parked: no-op */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A + 1, second); /* generation mismatch */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A, second);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, SmallReleaseCreditWakesOneWaiterWithFdAndGeneration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 256 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(256 * 1024), 256 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1);

    limiter.ReleaseCredit(1); /* one byte free: a 1-byte demand still fits */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_EQ(g_notify_last_generation.load(), GEN_A);
    EXPECT_FALSE(limiter.HasWaiters()); /* taken out of the table by the release */

    /* A release with no waiters must not invoke the hook; a failed notify re-inserts the entry. */
    limiter.ParkSocket(FD_B, GEN_B, 1);
    g_notify_fail_fd.store(FD_B);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(FD_B, GEN_B);
}

/* Demand-aware wake-up: a 1MB free wakes only one 1MB waiter instead of a fixed slice budget. */
TEST_F(TestUrmaFcTxCreditLimiter, WakesOnlyWaitersWhoseDemandFits)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1024 * 1024);
    limiter.ParkSocket(FD_B, GEN_B, 1024 * 1024);
    limiter.ParkSocket(FD_C, GEN_C, 1024 * 1024);

    limiter.ReleaseCredit(1024 * 1024); /* room for exactly one 1MB batch */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A); /* the scan starts at the table head */
    EXPECT_TRUE(limiter.HasWaiters());
}

/* Two waiters fit into a 2MB free and both are woken; the third one stays. */
TEST_F(TestUrmaFcTxCreditLimiter, TwoWaitersWokenWhenBothFit)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2 * 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1024 * 1024);
    limiter.ParkSocket(FD_B, GEN_B, 1024 * 1024);
    limiter.ParkSocket(FD_C, GEN_C, 1024 * 1024);

    limiter.ReleaseCredit(2 * 1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_seq_fds[0], FD_A); /* A then B, in fd order */
    EXPECT_EQ(g_notify_seq_fds[1], FD_B);
    EXPECT_TRUE(limiter.HasWaiters());
}

/* Mixed demands are packed greedily in fd order: the small waiter at the head is woken first, the
 * rest of the budget is then too small for the 1MB waiters, which must not be woken speculatively. */
TEST_F(TestUrmaFcTxCreditLimiter, MixedDemandFillsRemainingBudget)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 256 * 1024);
    limiter.ParkSocket(FD_B, GEN_B, 1024 * 1024);
    limiter.ParkSocket(FD_C, GEN_C, 1024 * 1024);

    limiter.ReleaseCredit(1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_TRUE(limiter.HasWaiters());
}

/* An oversize waiter is skipped while the pool is non-empty (so it cannot block others) and is
 * woken once the pool drains to zero. */
TEST_F(TestUrmaFcTxCreditLimiter, OversizeWaiterWokenOnlyOnEmptyPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    limiter.ParkSocket(FD_A, GEN_A, 200); /* oversize: 200 > 100 */
    limiter.ParkSocket(FD_B, GEN_B, 50);

    limiter.ReleaseCredit(50); /* pool still holds 50: only the 50-byte waiter fits */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(50); /* pool now empty: the oversize waiter gets its turn */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* An oversize waiter sharing an emptying pool must not starve the normal waiters: they are matched
 * first (an oversize batch needs the whole empty pool), and only a round with no normal match hands
 * the window to the oversize one. */
TEST_F(TestUrmaFcTxCreditLimiter, EmptyPoolPrefersNormalWaitersOverOversize)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    limiter.ParkSocket(FD_A, GEN_A, 200); /* oversize */
    limiter.ParkSocket(FD_B, GEN_B, 50);
    limiter.ParkSocket(FD_C, GEN_C, 50);

    limiter.ReleaseCredit(100); /* pool reaches zero: the two normal waiters share it, A stays */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_seq_fds[0], FD_B); /* per-fd order: B then C, never the oversize A */
    EXPECT_EQ(g_notify_seq_fds[1], FD_C);
    EXPECT_TRUE(limiter.HasWaiters());

    /* Once the normal waiters are gone, the next drain gives the oversize batch its turn. */
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    limiter.ReleaseCredit(100);
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* While an oversize batch keeps used above the limit there is no room at all: the release must not
 * even look at the waiters (available == 0 short circuit). */
TEST_F(TestUrmaFcTxCreditLimiter, ReleaseCreditAboveLimitFreezesMatching)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(200), 200U); /* oversize pass-through */
    limiter.ParkSocket(FD_A, GEN_A, 1);

    limiter.ReleaseCredit(1); /* used still 199 >= limit: nothing to wake */
    EXPECT_EQ(g_notify_calls.load(), 0);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(199); /* pool empty: the 1-byte waiter now fits */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, LargeReleaseCreditWakesAllWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 256 * 1024);
    limiter.ParkSocket(FD_B, GEN_B, 256 * 1024);
    limiter.ParkSocket(FD_C, GEN_C, 256 * 1024);

    limiter.ReleaseCredit(1024 * 1024); /* teardown-sized free: everyone fits */
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_EQ(g_notify_seq_fds[0], FD_A);
    EXPECT_EQ(g_notify_seq_fds[1], FD_B);
    EXPECT_EQ(g_notify_seq_fds[2], FD_C);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyKeepsOriginalEpochAndRetries)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    const uint64_t epoch = limiter.ParkSocket(FD_A, GEN_A, 1);
    g_notify_fail_fd.store(FD_A);

    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_TRUE(limiter.HasWaiters()); /* re-inserted with its original epoch */

    /* The original epoch survives the failed notify, so the owner can still drop its own
     * registration after a successful re-check. */
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A, epoch);
    EXPECT_FALSE(limiter.HasWaiters());

    /* A later release retries the wake-up against a fresh registration. */
    limiter.ParkSocket(FD_A, GEN_A, 1);
    g_notify_fail_fd.store(-1);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A failed notify re-inserts the waiter with its demand intact: the next releases keep matching on
 * the real 1MB demand instead of degrading to "any free byte". */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyPreservesDemand)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2 * 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);

    limiter.ReleaseCredit(1024 * 1024); /* notify fails: the entry goes back with its 1MB demand */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_TRUE(limiter.HasWaiters());
    g_notify_fail_fd.store(-1); /* a stale "fail" flag must not mask a successful wake later */

    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ReleaseCredit(512 * 1024); /* 512KB free is below the 1MB demand: must not wake */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(512 * 1024); /* 1MB free matches the demand again */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A re-park on the same fd replaces the recorded demand: the wake matching uses the latest one,
 * and the stale epoch can no longer remove the newer registration. */
TEST_F(TestUrmaFcTxCreditLimiter, ReparkOverwritesDemand)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2 * 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    const uint64_t first = limiter.ParkSocket(FD_A, GEN_A, 2 * 1024 * 1024);
    const uint64_t second = limiter.ParkSocket(FD_A, GEN_A, 64 * 1024);
    EXPECT_NE(first, second);
    limiter.UnparkSocketIfEpoch(FD_A, GEN_A, first); /* stale epoch: must not drop the new entry */
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(1024 * 1024); /* room for the new 64KB demand, not for the stale 2MB one */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, ReleaseCreditWakesRoundRobinAcrossWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    limiter.ParkSocket(FD_A, GEN_A, kUnit);
    limiter.ParkSocket(FD_B, GEN_B, kUnit);

    /* First release leaves room for exactly one 1MB batch and starts at the head of the table. */
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);

    /* Re-park the woken socket and refill the pool so the next release again frees one slot; the
     * scan must resume after A and therefore wake B instead of A again. */
    limiter.ParkSocket(FD_A, GEN_A, kUnit);
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);

    EXPECT_TRUE(limiter.HasWaiters()); /* A was re-parked and is still waiting */
}

/* A writer that re-parks while its failed notify is in flight keeps the newer registration: the
 * failure handler must not resurrect the stale 1MB demand over the refreshed 64KB one. */
TEST_F(TestUrmaFcTxCreditLimiter, ReinsertKeepsNewerReparkAfterFailedNotify)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);
    g_notify_mode.store(1); /* the owner re-parks with a 64KB demand, then the notify fails */

    limiter.ReleaseCredit(1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_TRUE(limiter.HasWaiters());

    /* Only the newer 64KB demand survives: a 128KB free wakes it, a restored 1MB demand would not. */
    g_notify_fail_fd.store(-1);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ReleaseCredit(128 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A teardown that closes the gate while a failed notify is in flight must not be undone by the
 * failure handler re-inserting the target. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyDoesNotRepopulateClosedGate)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    limiter.ParkSocket(FD_A, GEN_A, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);
    g_notify_mode.store(2);

    limiter.ReleaseCredit(1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_FALSE(limiter.Active());
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, DeactivateGrantsEverythingAndClearsWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    limiter.ParkSocket(FD_A, GEN_A, 1);

    limiter.Deactivate();
    EXPECT_FALSE(limiter.Active());
    EXPECT_FALSE(limiter.HasWaiters()); /* teardown drops the wait table */
    EXPECT_EQ(limiter.AcquireCredit(1000), 1000U);
    EXPECT_EQ(limiter.ParkSocket(FD_A, GEN_A, 1), 0U);
    limiter.ReleaseCredit(1); /* closed gate: no accounting, no notify */
    EXPECT_EQ(g_notify_calls.load(), 0);
}

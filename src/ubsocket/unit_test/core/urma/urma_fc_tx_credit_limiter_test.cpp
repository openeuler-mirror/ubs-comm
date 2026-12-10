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
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <tuple>
#include <vector>

#include "core/urma/urma_socket.h"
#include "fc/urma_fc_tx_credit_limiter.h"

using namespace ock::ubs::urma;

namespace {
std::atomic<int> g_notify_calls{0};
std::atomic<int> g_notify_last_fd{-1};
std::atomic<uint64_t> g_notify_last_generation{0};
std::atomic<int> g_notify_fail_fd{-1};
std::atomic<int> g_notify_mode{0}; /* one-shot: 1 = re-park the owner, 2 = close the gate, 3 = destroy it */
constexpr int kMaxWakeSeq = 8;
int g_notify_seq_fds[kMaxWakeSeq] = {}; /* wake order, written by the hook under the test's control */

/* Stand-in for a UrmaSocket as far as the limiter is concerned: like the real socket it owns its
 * wait registration (UrmaSocket::tx_credit_.waiter). */
struct MockSocket {
    int fd;
    uint64_t generation;
    UrmaTxCreditWaiter waiter;
};

static_assert(sizeof(UrmaTxCreditWaiter) == 56, "one registration per socket: it is paid by every UrmaSocket");

/* The owner the hook re-parks in mode 1; set by the case that uses that mode. */
MockSocket *g_notify_repark_owner = nullptr;

/* A real UrmaSocket built in storage owned by the test, so that the storage can be filled with 0xEE
 * once the socket is gone: a queue that still reached that socket's node would read 0xEE fields. */
struct OwnerSlot {
    alignas(UrmaSocket) std::byte storage[sizeof(UrmaSocket)];
    UrmaSocket *owner = nullptr;

    UrmaSocket *Make(int fd)
    {
        return owner = new (static_cast<void *>(storage)) UrmaSocket(fd);
    }

    void Destroy()
    {
        owner->~UrmaSocket();
        owner = nullptr;
        std::memset(storage, 0xEE, sizeof(storage));
    }
};

/* The slot whose socket the hook destroys in mode 3; set by the case that uses that mode. */
OwnerSlot *g_notify_destroy_slot = nullptr;

uint64_t Park(MockSocket &sock, uint64_t wantBytes, uint64_t heldParkTime = 0, uint64_t *parkTimeOut = nullptr)
{
    return UrmaFcTxCreditLimiter::Instance().ParkSocket(sock.waiter, sock.fd, sock.generation, wantBytes, heldParkTime,
                                                        parkTimeOut);
}

int NotifyHook(int fd, uint64_t sockGeneration)
{
    const int slot = g_notify_calls.fetch_add(1);
    g_notify_last_fd.store(fd);
    g_notify_last_generation.store(sockGeneration);
    if (slot < kMaxWakeSeq) {
        g_notify_seq_fds[slot] = fd;
    }
    /* Reentrancy check: notify runs unlocked, so an owner may re-park, go away, or teardown may close
     * the gate while the release path is still in its notify loop. */
    const int mode = g_notify_mode.exchange(0);
    if (mode == 1) {
        Park(*g_notify_repark_owner, 64 * 1024);
    } else if (mode == 2) {
        UrmaFcTxCreditLimiter::Instance().Deactivate();
    } else if (mode == 3) {
        g_notify_destroy_slot->Destroy();
    }
    return fd == g_notify_fail_fd.load() ? -1 : 0;
}

/* The concurrent case parks sockets on fd numbers kConcurrentFdBase ... + kConcurrentFdSpan only. */
constexpr int kConcurrentFdBase = 3000;
constexpr int kConcurrentThreads = 6;
constexpr int kConcurrentPerThread = 120;
constexpr int kConcurrentFdSpan = kConcurrentThreads * kConcurrentPerThread;
std::atomic<int> g_notify_foreign_fds{0}; /* wake-ups that named an fd outside that range */

/* Wake-up hook for the concurrent case: it counts, remembers the last fd, and counts the wake-ups
 * that name an fd no live socket owns, which is what a queue that still leads to a dead node does. */
int CountingNotifyHook(int fd, uint64_t)
{
    g_notify_calls.fetch_add(1);
    g_notify_last_fd.store(fd);
    if (fd < kConcurrentFdBase || fd >= kConcurrentFdBase + kConcurrentFdSpan) {
        g_notify_foreign_fds.fetch_add(1);
    }
    return 0;
}

void ResetHooks()
{
    g_notify_calls.store(0);
    g_notify_foreign_fds.store(0);
    g_notify_last_fd.store(-1);
    g_notify_last_generation.store(0);
    g_notify_fail_fd.store(-1);
    g_notify_mode.store(0);
    g_notify_repark_owner = nullptr;
    g_notify_destroy_slot = nullptr;
    for (int i = 0; i < kMaxWakeSeq; ++i) {
        g_notify_seq_fds[i] = -1;
    }
}

uint64_t SteadyNowNs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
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
    /* Fresh owners for every case; Init() below hands any registration left behind back unregistered. */
    MockSocket sockA{FD_A, GEN_A};
    MockSocket sockB{FD_B, GEN_B};
    MockSocket sockC{FD_C, GEN_C};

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
    Park(sockA, 2); /* a waiter forces the exact pool view */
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
    Park(sockA, 8);                           /* parked without the KPI switch */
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
    Park(sockA, 8);                     /* first park of fd A */
    limiter.AcquireCredit(8);           /* denied again: the pool still holds 6 */
    Park(sockA, 8);                     /* re-park on the live entry: repeat */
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
    Park(sockA, 1);
    limiter.ReleaseCredit(1); /* nothing outstanding: freed == 0, no wake-up */
    EXPECT_EQ(g_notify_calls.load(), 0);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocket(sockA.waiter);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* One registration per socket: a park on a socket that is still queued keeps the position and takes
 * a fresh park epoch; a socket that never registered is left alone by UnparkSocket. */
TEST_F(TestUrmaFcTxCreditLimiter, ParkOnQueuedSocketRefreshesEpochAndUnparkSocketRemovesIt)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    const uint64_t first = Park(sockA, 1);
    EXPECT_NE(first, 0U);
    EXPECT_TRUE(limiter.HasWaiters());
    const uint64_t second = Park(sockA, 2); /* same socket, still queued */
    EXPECT_NE(second, 0U);
    EXPECT_NE(second, first); /* a fresh park epoch: the first parker no longer owns the registration */
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    Park(sockB, 1);
    EXPECT_EQ(limiter.WaitingCount(), 2U);

    limiter.UnparkSocket(sockC.waiter); /* never registered: nothing to remove */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(sockA.waiter);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocket(sockB.waiter);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Close path: the registration is the socket's own node, so UnparkSocket takes it whatever its state
 * - queued, or woken and unanswered - and hands it back unregistered. */
TEST_F(TestUrmaFcTxCreditLimiter, UnparkSocketRemovesQueuedAndWokenRegistrations)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    EXPECT_GT(Park(sockA, 4), 0U);
    EXPECT_TRUE(sockA.waiter.queued);

    limiter.UnparkSocket(sockA.waiter); /* queued */
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U);
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(limiter.AcquireCredit(10), 10U); /* pool fully admittable again */

    EXPECT_GT(Park(sockA, 4), 0U);
    g_notify_fail_fd.store(FD_A);
    limiter.ReleaseCredit(4); /* woken; the notify fails, so its writer never answers */
    EXPECT_FALSE(sockA.waiter.queued);
    EXPECT_NE(sockA.waiter.parkEpoch, 0U); /* still linked: the node waits for its socket */

    limiter.UnparkSocket(sockA.waiter); /* the socket closes */
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U);
    EXPECT_EQ(sockA.waiter.prev, nullptr);
    EXPECT_EQ(sockA.waiter.next, nullptr);
}

/* A park on a socket that is already queued refreshes the registration in place: only the latest
 * parker's unpark drops it. */
TEST_F(TestUrmaFcTxCreditLimiter, UnparkSocketIfEpochKeepsNewerRegistration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4, &NotifyHook);
    const uint64_t first = Park(sockA, 1);
    const uint64_t repark = Park(sockA, 1); /* still queued: refreshed */
    EXPECT_NE(repark, 0U);
    EXPECT_NE(repark, first);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.UnparkSocketIfEpoch(sockA.waiter, 0); /* 0 == not parked: no-op */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(sockA.waiter, first); /* the superseded parker: no match */
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(sockA.waiter, repark);
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, SmallReleaseCreditWakesOneWaiterWithFdAndGeneration)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 256 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(256 * 1024), 256 * 1024U);
    Park(sockA, 1);

    limiter.ReleaseCredit(1); /* one byte free: a 1-byte demand still fits */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_EQ(g_notify_last_generation.load(), GEN_A);
    EXPECT_FALSE(limiter.HasWaiters()); /* taken out of the queue by the release */

    /* The hook fails for a socket that is gone: its registration stays woken, nobody is waiting. */
    Park(sockB, 1);
    g_notify_fail_fd.store(FD_B);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());
    limiter.UnparkSocket(sockB.waiter);
}

/* Demand-aware wake-up: a 1MB free wakes only one 1MB waiter instead of a fixed slice budget. */
TEST_F(TestUrmaFcTxCreditLimiter, WakesOnlyWaitersWhoseDemandFits)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    Park(sockA, 1024 * 1024);
    Park(sockB, 1024 * 1024);
    Park(sockC, 1024 * 1024);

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
    Park(sockA, 1024 * 1024);
    Park(sockB, 1024 * 1024);
    Park(sockC, 1024 * 1024);

    limiter.ReleaseCredit(2 * 1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_seq_fds[0], FD_A); /* A then B, in fd order */
    EXPECT_EQ(g_notify_seq_fds[1], FD_B);
    EXPECT_TRUE(limiter.HasWaiters());
}

/* Strict gate: the small head is woken while it fits; the next head (1MB) parks the tail for this round. */
TEST_F(TestUrmaFcTxCreditLimiter, MixedDemandFillsRemainingBudget)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    Park(sockA, 256 * 1024);
    Park(sockB, 1024 * 1024);
    Park(sockC, 1024 * 1024);

    limiter.ReleaseCredit(1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_TRUE(limiter.HasWaiters());
}

/* An oversize waiter fits only an empty pool, so on non-empty rounds the normal head is served. */
TEST_F(TestUrmaFcTxCreditLimiter, OversizeWaiterWokenOnlyOnEmptyPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    Park(sockB, 50);
    Park(sockA, 200); /* oversize: 200 > 100, queued behind B */

    limiter.ReleaseCredit(50); /* pool still holds 50: only the 50-byte head fits */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(50); /* pool now empty: the oversize waiter gets its turn */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* An oversize waiter behind normal ones gets the window only once it reaches the head on an empty pool. */
TEST_F(TestUrmaFcTxCreditLimiter, EmptyPoolPrefersNormalWaitersOverOversize)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    Park(sockB, 50);
    Park(sockC, 50);
    Park(sockA, 200); /* oversize, last in line */

    limiter.ReleaseCredit(100); /* pool reaches zero: the two normal heads share it, A stays */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_seq_fds[0], FD_B); /* arrival order: B then C, never the oversize A */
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
    Park(sockA, 1);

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
    Park(sockA, 256 * 1024);
    Park(sockB, 256 * 1024);
    Park(sockC, 256 * 1024);

    limiter.ReleaseCredit(1024 * 1024); /* teardown-sized free: everyone fits */
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_EQ(g_notify_seq_fds[0], FD_A);
    EXPECT_EQ(g_notify_seq_fds[1], FD_B);
    EXPECT_EQ(g_notify_seq_fds[2], FD_C);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A failed notify is not retried and the limiter does not touch the registration again: it stays
 * woken, still owned by its socket, which can drop it with its park epoch or park again in place. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyLeavesTheRegistrationWoken)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    uint64_t parkTime = 0;
    const uint64_t parkEpoch = Park(sockA, 1, 0, &parkTime);
    g_notify_fail_fd.store(FD_A);
    const uint64_t droppedBefore = limiter.WakeDroppedCount();

    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_FALSE(limiter.HasWaiters()); /* woken, not put back into the waiting set */
    EXPECT_EQ(limiter.WakeDroppedCount(), droppedBefore + 1);
    EXPECT_EQ(sockA.waiter.parkEpoch, parkEpoch); /* untouched after the unlock */

    /* No retry: another matching release finds nobody waiting. */
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 1);

    /* The writer comes back and parks again with its parkTime: waiting again at its own node. */
    const uint64_t lostBefore = limiter.WakeLostRaceCount();
    const uint64_t secondEpoch = Park(sockA, 1, parkTime);
    EXPECT_GT(secondEpoch, 0U);
    EXPECT_NE(secondEpoch, parkEpoch);
    EXPECT_TRUE(limiter.HasWaiters());
    EXPECT_EQ(limiter.WakeLostRaceCount(), lostBefore + 1);

    /* The first park epoch is superseded: only the latest parker can drop the registration. */
    limiter.UnparkSocketIfEpoch(sockA.waiter, parkEpoch);
    EXPECT_TRUE(limiter.HasWaiters());
    limiter.UnparkSocketIfEpoch(sockA.waiter, secondEpoch);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A registration whose notify failed is out of the waiting set: later releases do not offer it again,
 * however well its demand would fit. A fresh park by its socket is served normally. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyIsNotRetriedByLaterReleases)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2 * 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    Park(sockA, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);

    limiter.ReleaseCredit(1024 * 1024); /* woken; the notify fails */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(sockA.waiter.wantBytes, 1024 * 1024U); /* the node is simply left as it was */
    g_notify_fail_fd.store(-1);

    limiter.ReleaseCredit(1024 * 1024); /* the whole window is free, but nobody is waiting */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_FALSE(limiter.HasWaiters());

    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    Park(sockA, 64 * 1024); /* the same node parks again, with a new demand */
    EXPECT_EQ(sockA.waiter.wantBytes, 64 * 1024U);
    limiter.ReleaseCredit(64 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A park on a socket that is already queued refreshes the demand in place: a 64KB retry is served by
 * a 64KB free. */
TEST_F(TestUrmaFcTxCreditLimiter, ReparkRefreshesDemandInPlace)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2 * 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * 1024 * 1024), 2 * 1024 * 1024U);
    EXPECT_GT(Park(sockA, 2 * 1024 * 1024), 0U);
    EXPECT_NE(Park(sockA, 64 * 1024), 0U); /* refreshed: the demand is 64KB now */
    EXPECT_EQ(limiter.WaitingCount(), 1U);

    limiter.ReleaseCredit(64 * 1024); /* a 64KB free matches the refreshed demand */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Arrival order with the head woken first; a woken writer that parks again with its parkTime keeps the head. */
TEST_F(TestUrmaFcTxCreditLimiter, ReleaseCreditWakesWaitersInArrivalOrder)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    uint64_t parkTimeA = 0;
    EXPECT_GT(Park(sockA, kUnit, 0, &parkTimeA), 0U);
    Park(sockB, kUnit);

    /* First release leaves room for exactly one 1MB batch: the head A is woken. */
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_EQ(limiter.WaitingCount(), 1U); /* B; A is woken and pending */

    /* A loses the race and parks again with its parkTime: still at the head, ahead of B. */
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit); /* somebody else took the freed unit */
    EXPECT_GT(Park(sockA, kUnit, parkTimeA), 0U);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);

    /* A parks again WITHOUT the parkTime (a later demand): it joins the tail, so the next round is B's. */
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    EXPECT_GT(Park(sockA, kUnit), 0U);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);

    EXPECT_TRUE(limiter.HasWaiters()); /* A is waiting behind B now */
}

/* A park on a socket that is still queued keeps its queue position: a retry does not lose seniority. */
TEST_F(TestUrmaFcTxCreditLimiter, ReparkKeepsQueuePosition)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    Park(sockA, kUnit);
    Park(sockB, kUnit);

    /* A retries while still queued: the entry keeps its place and only takes the new demand. */
    EXPECT_GT(Park(sockA, 64 * 1024), 0U); /* retry while queued: in place */
    EXPECT_EQ(limiter.WaitingCount(), 2U);

    limiter.ReleaseCredit(kUnit); /* one unit free: head A (64KB now) fits and is served first */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_TRUE(limiter.HasWaiters()); /* B: 1MB - 64KB is below its demand, still queued */

    /* B is next once enough budget has drained for its demand. */
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Strict FIFO: an oversize head parks the whole queue behind it until it is served. */
TEST_F(TestUrmaFcTxCreditLimiter, OversizeHeadBlocksSmallerWaiterUntilPoolEmpties)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 100, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(100), 100U);
    Park(sockA, 200); /* oversize head */
    Park(sockB, 50);

    limiter.ReleaseCredit(50); /* 50 free: the 200-byte head does not fit and gates B (50) */
    EXPECT_EQ(g_notify_calls.load(), 0);
    EXPECT_TRUE(limiter.HasWaiters());

    limiter.ReleaseCredit(50); /* pool empty: the oversize head gets the whole window */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_TRUE(limiter.HasWaiters()); /* B keeps waiting behind the served head */

    /* Drain again: the oversize retry occupies the pool, then releases it, and B's turn comes. */
    EXPECT_EQ(limiter.AcquireCredit(200), 200U);
    limiter.ReleaseCredit(200);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* There is no fd-indexed table any more: a registration belongs to the socket that owns the node, so
 * two sockets that share an fd number (it was reused) are woken independently, each with its own
 * generation. A negative fd is rejected; fd 0 is legal. */
TEST_F(TestUrmaFcTxCreditLimiter, RegistrationIsPerSocketNotPerFdNumber)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    MockSocket reused{FD_A, GEN_A + 1}; /* a later socket on the same fd number */
    MockSocket zero{0, GEN_B};
    limiter.Init(true, 256 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(256 * 1024), 256 * 1024U);
    EXPECT_EQ(limiter.ParkSocket(sockA.waiter, -1, GEN_A, 1), 0U); /* negative fd: rejected */
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U);

    EXPECT_GT(Park(sockA, 64 * 1024), 0U);
    EXPECT_GT(Park(reused, 64 * 1024), 0U);
    EXPECT_EQ(limiter.WaitingCount(), 2U);

    limiter.ReleaseCredit(128 * 1024); /* both fit: two independent wake-ups, in arrival order */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_seq_fds[0], FD_A);
    EXPECT_EQ(g_notify_seq_fds[1], FD_A);
    EXPECT_EQ(g_notify_last_generation.load(), GEN_A + 1);
    EXPECT_FALSE(limiter.HasWaiters());

    /* A woken registration stays linked until its owner unregisters it, and this owner is a local. */
    limiter.UnparkSocket(reused.waiter);
    EXPECT_EQ(reused.waiter.parkEpoch, 0U);

    EXPECT_GT(Park(zero, 1), 0U);
    limiter.UnparkSocket(zero.waiter);
    EXPECT_FALSE(limiter.HasWaiters());
}

/* A writer that re-parks while its notify is in flight keeps the newer registration: the release path
 * does not touch the node after its unlock, so the stale 1MB demand is never restored over the 64KB one. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyKeepsAReparkMadeMeanwhile)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    Park(sockA, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);
    g_notify_repark_owner = &sockA;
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

/* The gate is closed while a notify is in flight and that notify fails: the failure is only counted,
 * nothing is put back into the closed gate. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyDoesNotRepopulateClosedGate)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1024 * 1024, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1024 * 1024), 1024 * 1024U);
    Park(sockA, 1024 * 1024);
    g_notify_fail_fd.store(FD_A);
    g_notify_mode.store(2);

    limiter.ReleaseCredit(1024 * 1024);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_FALSE(limiter.Active());
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U); /* handed back unregistered by Deactivate, and left so */
}

/* The woken head lost the bytes and parks again with its parkTime: back at its old position, not the tail. */
TEST_F(TestUrmaFcTxCreditLimiter, LostRaceParksBackAtTheSamePosition)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    uint64_t parkTimeA = 0;
    EXPECT_GT(Park(sockA, kUnit, 0, &parkTimeA), 0U);
    Park(sockB, kUnit);
    Park(sockC, kUnit);
    const uint64_t lostBefore = limiter.WakeLostRaceCount();

    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A);
    EXPECT_EQ(limiter.WaitingCount(), 2U); /* B and C; A is woken and pending */
    EXPECT_EQ(limiter.WakeLostRaceCount(), lostBefore);

    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit); /* the bytes go to a running writer */
    uint64_t parkTimeAgain = 0;
    EXPECT_GT(Park(sockA, kUnit, parkTimeA, &parkTimeAgain), 0U);
    EXPECT_EQ(parkTimeAgain, parkTimeA); /* the first-park age of the registration is kept */
    EXPECT_EQ(limiter.WaitingCount(), 3U);
    EXPECT_EQ(limiter.WakeLostRaceCount(), lostBefore + 1);

    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A); /* still ahead of B and C */
}

/* A woken registration does not hold the queue: the next release serves the next queued waiter. */
TEST_F(TestUrmaFcTxCreditLimiter, WokenWaiterDoesNotBlockThoseBehind)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    const uint64_t parkEpochA = Park(sockA, kUnit);
    Park(sockB, kUnit);

    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_last_fd.load(), FD_A); /* A is woken; its writer has not run yet */

    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit); /* A's writer takes the bytes */
    limiter.ReleaseCredit(kUnit);                   /* a second release: the turn of B */
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_EQ(limiter.WaitingCount(), 0U); /* both woken, none queued */

    limiter.UnparkSocketIfEpoch(sockA.waiter, parkEpochA); /* A's writer drops its registration */
    EXPECT_EQ(limiter.WakeLostRaceCount(), 0U);            /* nobody lost a race here */
}

/* The hook fails for a socket that is gone. Its registration is woken and then left alone: it does not
 * take a second turn in front of the waiters behind it, and it leaves with its socket. */
TEST_F(TestUrmaFcTxCreditLimiter, FailedNotifyLeavesTheNextWaiterNext)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    Park(sockA, kUnit); /* its socket closes while this is queued */
    Park(sockB, kUnit);
    g_notify_fail_fd.store(FD_A);
    const uint64_t droppedBefore = limiter.WakeDroppedCount();

    limiter.ReleaseCredit(kUnit); /* A is woken, the notify fails: A is not queued again */
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(limiter.WaitingCount(), 1U); /* B alone */
    EXPECT_EQ(limiter.WakeDroppedCount(), droppedBefore + 1);

    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B); /* no second attempt on A */
    EXPECT_FALSE(limiter.HasWaiters());

    /* A's node is still linked (woken) until its socket unregisters it. */
    EXPECT_NE(sockA.waiter.parkEpoch, 0U);
    limiter.UnparkSocket(sockA.waiter);
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U);
}

/* Only queued registrations are waiting: a woken one is not handed to the idle reclaim. */
TEST_F(TestUrmaFcTxCreditLimiter, CollectIdleWaitersSkipsWokenRegistrations)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2), 2U);
    Park(sockA, 1);
    Park(sockB, 1);
    limiter.ReleaseCredit(1); /* one unit free: A alone is woken; B stays queued */
    EXPECT_EQ(limiter.WaitingCount(), 1U);

    std::vector<std::tuple<int, uint64_t, uint64_t>> idle;
    limiter.CollectIdleWaiters(0, idle);
    ASSERT_EQ(idle.size(), 1U);
    EXPECT_EQ(std::get<0>(idle[0]), FD_B);
    limiter.UnparkSocket(sockA.waiter);
    limiter.UnparkSocket(sockB.waiter);
}

/* A young queue is not reported; a head past the threshold is reported once per second. */
TEST_F(TestUrmaFcTxCreditLimiter, StuckWaitIsReportedOncePerSecond)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 10, &NotifyHook);
    Park(sockA, 1);
    Park(sockB, 1);
    const uint64_t reports = limiter.StuckReportCount();
    const uint64_t now = SteadyNowNs();

    limiter.ReportStuckWaiters(now); /* young queue: quiet */
    EXPECT_EQ(limiter.StuckReportCount(), reports);
    const uint64_t later = now + 2ULL * 1000 * 1000 * 1000;
    limiter.ReportStuckWaiters(later); /* the head has waited 2s: reported */
    EXPECT_EQ(limiter.StuckReportCount(), reports + 1);
    limiter.ReportStuckWaiters(later + 100ULL * 1000 * 1000); /* inside the interval: quiet */
    EXPECT_EQ(limiter.StuckReportCount(), reports + 1);
    limiter.ReportStuckWaiters(later + 1100ULL * 1000 * 1000);
    EXPECT_EQ(limiter.StuckReportCount(), reports + 2);

    EXPECT_GT(limiter.OldestWaitNs(), 0U);
    limiter.UnparkSocket(sockA.waiter);
    limiter.UnparkSocket(sockB.waiter);
    EXPECT_EQ(limiter.OldestWaitNs(), 0U);
    limiter.ReportStuckWaiters(later + 3ULL * 1000 * 1000 * 1000); /* empty queue: quiet */
    EXPECT_EQ(limiter.StuckReportCount(), reports + 2);
}

/* Writers park, are woken, retry and give up on shared fds: afterwards no registration is left. */
TEST_F(TestUrmaFcTxCreditLimiter, ConcurrentParkWakeAndRetryLeaveNoRegistrationBehind)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024;
    constexpr int kFds = 24;
    constexpr int kThreads = 8;
    constexpr int kRounds = 4000;
    limiter.Init(true, 8 * kUnit, &NotifyHook);

    /* One mock socket per fd number, each owning its registration like a real UrmaSocket. */
    std::vector<std::unique_ptr<MockSocket>> sockets;
    for (int i = 0; i < kFds; ++i) {
        sockets.push_back(std::make_unique<MockSocket>(MockSocket{3000 + i, 5}));
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&sockets, t]() {
            auto &lim = UrmaFcTxCreditLimiter::Instance();
            uint64_t held = 0;
            for (int r = 0; r < kRounds; ++r) {
                MockSocket &sock = *sockets[static_cast<size_t>((t * 7 + r * 5) % kFds)];
                uint64_t parkTime = 0;
                if (lim.AcquireCredit(kUnit) != 0) {
                    held += kUnit;
                } else {
                    const uint64_t parkEpoch =
                        lim.ParkSocket(sock.waiter, sock.fd, sock.generation, kUnit, 0, &parkTime);
                    if (lim.AcquireCredit(kUnit) != 0) {
                        held += kUnit;
                        lim.UnparkSocketIfEpoch(sock.waiter, parkEpoch);
                    } else if ((r & 1) != 0) {
                        /* the woken writer loses the race and parks again with its parkTime */
                        lim.ParkSocket(sock.waiter, sock.fd, sock.generation, kUnit, parkTime);
                    }
                }
                if (held >= 4 * kUnit) {
                    const uint64_t released = lim.ReleaseCredit(held);
                    held -= released;
                }
            }
            lim.ReleaseCredit(held);
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    for (auto &socket : sockets) {
        limiter.UnparkSocket(socket->waiter); /* the close path of every socket */
    }
    EXPECT_EQ(limiter.WaitingCount(), 0U);
    EXPECT_EQ(limiter.OutstandingBytes(), 0U);
    EXPECT_EQ(limiter.AcquireCredit(8 * kUnit), 8 * kUnit); /* the whole window is available */
}

/* Sockets come and go on several threads while releases wake the queue: every node leaves with its
 * socket. Each socket gets a storage of its own, which stays poisoned until the case ends, so a
 * queue that still led to any of them would read 0xEE fields once the threads are done and a fresh
 * waiter is served. */
TEST_F(TestUrmaFcTxCreditLimiter, ConcurrentSocketsComeAndGoWhileReleasesWake)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 64 * 1024;
    limiter.Init(true, 4 * kUnit, &CountingNotifyHook);
    std::vector<std::thread> threads;
    for (int t = 0; t < kConcurrentThreads; ++t) {
        threads.emplace_back([&limiter, t]() {
            std::vector<std::unique_ptr<OwnerSlot>> graves;
            graves.reserve(kConcurrentPerThread);
            for (int i = 0; i < kConcurrentPerThread; ++i) {
                const int fd = kConcurrentFdBase + t * kConcurrentPerThread + i;
                graves.push_back(std::make_unique<OwnerSlot>());
                OwnerSlot &slot = *graves.back();
                UrmaSocket *owner = slot.Make(fd);
                const uint64_t parkEpoch =
                    limiter.ParkSocket(owner->TxCredit().waiter, fd, owner->SockGeneration(), kUnit);
                if ((i & 1) == 0 && limiter.AcquireCredit(kUnit) == kUnit) {
                    /* every other writer tries its luck at once; when it is served its registration
                     * ends here and the unit goes back */
                    limiter.UnparkSocketIfEpoch(owner->TxCredit().waiter, parkEpoch);
                    limiter.ReleaseCredit(kUnit);
                }
                /* the others, served or not, are still parked when the socket goes away below */
                slot.Destroy(); /* ~UrmaSocket(): UnInitialize() unregisters, then the storage is poisoned */
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    EXPECT_EQ(g_notify_foreign_fds.load(), 0); /* no wake-up reached a node that is gone */
    EXPECT_EQ(limiter.WaitingCount(), 0U);
    EXPECT_EQ(limiter.OutstandingBytes(), 0U);
    EXPECT_EQ(limiter.AcquireCredit(4 * kUnit), 4 * kUnit);

    /* A fresh waiter is served alone: no node of a socket that is gone is in the queue any more. */
    const int callsBefore = g_notify_calls.load();
    Park(sockB, kUnit);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load() - callsBefore, 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    limiter.UnparkSocket(sockB.waiter);
    limiter.ReleaseCredit(3 * kUnit);
    EXPECT_EQ(limiter.AcquireCredit(4 * kUnit), 4 * kUnit);
}

/* The node lives in its socket. A socket that is destroyed, queued or woken or inside its own notify,
 * takes its node out of the queue and the release path does not reach for it afterwards. */
TEST_F(TestUrmaFcTxCreditLimiter, DestroyedSocketLeavesNoNodeBehind)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kUnit = 1024 * 1024;
    limiter.Init(true, 2 * kUnit, &NotifyHook);
    OwnerSlot slot;
    UrmaSocket *owner = nullptr;

    /* destroyed while queued: the waiter behind it is the one the release wakes */
    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit);
    owner = slot.Make(FD_A);
    EXPECT_GT(limiter.ParkSocket(owner->TxCredit().waiter, FD_A, owner->SockGeneration(), kUnit), 0U);
    Park(sockB, kUnit);
    slot.Destroy();
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 1);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());

    /* destroyed while woken: its node is still linked, though not waiting */
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    owner = slot.Make(FD_A);
    EXPECT_GT(limiter.ParkSocket(owner->TxCredit().waiter, FD_A, owner->SockGeneration(), kUnit), 0U);
    Park(sockB, kUnit);
    g_notify_fail_fd.store(FD_A);
    limiter.ReleaseCredit(kUnit);
    g_notify_fail_fd.store(-1);
    EXPECT_EQ(g_notify_calls.load(), 2);
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    slot.Destroy();
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 3);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());

    /* destroyed inside its own notify: the release path is in flight and must not touch the node */
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    owner = slot.Make(FD_A);
    EXPECT_GT(limiter.ParkSocket(owner->TxCredit().waiter, FD_A, owner->SockGeneration(), kUnit), 0U);
    Park(sockB, kUnit);
    g_notify_destroy_slot = &slot;
    g_notify_mode.store(3);
    g_notify_fail_fd.store(FD_A);
    const uint64_t droppedBefore = limiter.WakeDroppedCount();
    limiter.ReleaseCredit(kUnit);
    g_notify_destroy_slot = nullptr;
    g_notify_fail_fd.store(-1);
    EXPECT_EQ(g_notify_calls.load(), 4);
    EXPECT_EQ(limiter.WaitingCount(), 1U);
    EXPECT_EQ(limiter.WakeDroppedCount(), droppedBefore + 1);
    EXPECT_EQ(limiter.AcquireCredit(kUnit), kUnit);
    limiter.ReleaseCredit(kUnit);
    EXPECT_EQ(g_notify_calls.load(), 5);
    EXPECT_EQ(g_notify_last_fd.load(), FD_B);
    EXPECT_FALSE(limiter.HasWaiters());
    limiter.ReleaseCredit(kUnit); /* the unit taken ahead of the last wake goes back */

    EXPECT_EQ(limiter.AcquireCredit(2 * kUnit), 2 * kUnit); /* nothing is held for a socket that is gone */
}

/* The nodes live in the sockets: teardown must hand every one of them back unregistered, queued or
 * woken, so that a later park on the same socket starts clean. */
TEST_F(TestUrmaFcTxCreditLimiter, DeactivateUnregistersEveryWaiterNode)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2), 2U);
    Park(sockA, 1);
    Park(sockB, 1);
    limiter.ReleaseCredit(1); /* A is woken, B stays queued */
    EXPECT_FALSE(sockA.waiter.queued);
    EXPECT_TRUE(sockB.waiter.queued);

    limiter.Deactivate();
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(sockA.waiter.parkEpoch, 0U);
    EXPECT_EQ(sockB.waiter.parkEpoch, 0U);
    EXPECT_EQ(sockA.waiter.prev, nullptr);
    EXPECT_EQ(sockA.waiter.next, nullptr);
    EXPECT_EQ(sockB.waiter.prev, nullptr);
    EXPECT_EQ(sockB.waiter.next, nullptr);

    limiter.Init(true, 2, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(2), 2U);
    Park(sockB, 1);
    limiter.ReleaseCredit(1);
    EXPECT_EQ(g_notify_calls.load(), 2);      /* the first one was A's */
    EXPECT_EQ(g_notify_last_fd.load(), FD_B); /* A's old node is no longer in the queue */
    EXPECT_FALSE(limiter.HasWaiters());
}

TEST_F(TestUrmaFcTxCreditLimiter, DeactivateGrantsEverythingAndClearsWaiters)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, &NotifyHook);
    EXPECT_EQ(limiter.AcquireCredit(1), 1U);
    Park(sockA, 1);

    limiter.Deactivate();
    EXPECT_FALSE(limiter.Active());
    EXPECT_FALSE(limiter.HasWaiters()); /* teardown drops the wait table */
    EXPECT_EQ(limiter.AcquireCredit(1000), 1000U);
    EXPECT_EQ(Park(sockA, 1), 0U);
    limiter.ReleaseCredit(1); /* closed gate: no accounting, no notify */
    EXPECT_EQ(g_notify_calls.load(), 0);
}

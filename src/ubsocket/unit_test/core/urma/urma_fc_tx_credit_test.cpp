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
#include "common/ubsocket_scope_exit.h"
#include "core/urma/fc/urma_fc_tx_credit_admission.h"
#include "core/urma/fc/urma_fc_tx_credit_limiter.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"

using namespace ock::ubs::urma;

namespace {
constexpr int TEST_FD = 9001;
constexpr int OTHER_FD = 9002;

int DummyNotify(int, uint64_t)
{
    return 0;
}

std::vector<int> g_wokenFds;

int RecordNotify(int fd, uint64_t)
{
    g_wokenFds.push_back(fd);
    return 0;
}
} // namespace

class UrmaFcTxCreditTest : public testing::Test {
protected:
    void SetUp() override
    {
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(true, 1024 * 1024, &DummyNotify);
        UrmaFcTxCreditLimiter::Instance().SetStatEnabled(true);
        UrmaFcTxCreditLimiter::Instance().SetAcquireShardChunkBytes(0);
        UrmaFcTxCreditLimiter::Instance().SetReleaseFoldThreshold(0);
    }
    void TearDown() override
    {
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
    }
};

TEST_F(UrmaFcTxCreditTest, ChargeAndAckCancelOut)
{
    UrmaSocket sock(TEST_FD);
    sock.FcTxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(1000, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    sock.FcTxCredit().DecreaseTxInflight(1000);
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
}

TEST_F(UrmaFcTxCreditTest, DecreaseTxInflightClampsToTracked)
{
    UrmaSocket sock(TEST_FD);
    sock.FcTxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(400U, sock.FcTxCredit().DecreaseTxInflight(400));
    EXPECT_EQ(600, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    /* Request more than tracked: claim everything that is left. */
    EXPECT_EQ(600U, sock.FcTxCredit().DecreaseTxInflight(10000));
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    /* Already drained: no negative balance, no claim. */
    EXPECT_EQ(0U, sock.FcTxCredit().DecreaseTxInflight(100));
}

TEST_F(UrmaFcTxCreditTest, DecreaseTxInflightZeroBytesIsNoop)
{
    UrmaSocket sock(TEST_FD);
    sock.FcTxCredit().IncreaseTxInflight(500);
    EXPECT_EQ(0U, sock.FcTxCredit().DecreaseTxInflight(0));
    EXPECT_EQ(500, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
}

/* Error path drains first; a late ACK for the same bytes must not return credit again. */
TEST_F(UrmaFcTxCreditTest, AckAfterErrorDrainDoesNotDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(1000U, limiter.OutstandingBytes());

    sock.FcTxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));

    /* Late ACK mirrors ReleaseHeadBlockRefs: claim returns 0, so nothing is released. */
    const uint64_t claimed = sock.FcTxCredit().DecreaseTxInflight(1000);
    EXPECT_EQ(0U, claimed);
    if (claimed != 0) {
        sock.FcTxCredit().ReleaseTxCredit(claimed, true);
    }
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* ACK first; the later error drain sees nothing and does not release again. */
TEST_F(UrmaFcTxCreditTest, ErrorDrainAfterAckDoesNotDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);

    const uint64_t claimed = sock.FcTxCredit().DecreaseTxInflight(1000);
    ASSERT_EQ(1000U, claimed);
    sock.FcTxCredit().ReleaseTxCredit(claimed, true);
    EXPECT_EQ(0U, limiter.OutstandingBytes());

    sock.FcTxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(UrmaFcTxCreditTest, PartialAckThenErrorDrainsResidual)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);

    const uint64_t acked = sock.FcTxCredit().DecreaseTxInflight(400);
    ASSERT_EQ(400U, acked);
    sock.FcTxCredit().ReleaseTxCredit(acked, true);
    EXPECT_EQ(600U, limiter.OutstandingBytes());

    sock.FcTxCredit().ReleaseInFlightTxCredit();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* Concurrent ACK claims racing the error drain: each charged byte is claimed by exactly one
 * side, so the pool still owes exactly the bytes the racers are holding (no double release). */
TEST_F(UrmaFcTxCreditTest, ConcurrentClaimsWithErrorDrainAccountEachByteOnce)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    constexpr uint64_t kTotal = 100000;
    constexpr int kThreads = 4;
    constexpr uint64_t kPer = kTotal / kThreads;

    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(kTotal, limiter.AcquireCredit(kTotal));
    sock.FcTxCredit().IncreaseTxInflight(kTotal);

    std::atomic<uint64_t> totalClaimed{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&sock, &totalClaimed]() {
            totalClaimed.fetch_add(sock.FcTxCredit().DecreaseTxInflight(kPer), std::memory_order_relaxed);
        });
    }
    sock.FcTxCredit().ReleaseInFlightTxCredit();
    for (auto &t : threads) {
        t.join();
    }

    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    EXPECT_LE(totalClaimed.load(std::memory_order_relaxed), kTotal);
    /* Drained bytes left the pool; the bytes claimed by the racers are still owed by it. */
    EXPECT_EQ(totalClaimed.load(std::memory_order_relaxed), limiter.OutstandingBytes());
}

TEST_F(UrmaFcTxCreditTest, ClosePathNoDoubleRelease)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    EXPECT_EQ(1000U, limiter.OutstandingBytes());
    sock.FcTxCredit().ReleaseTxCredit(1000, false);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* Regression: reclaim releases park demand (wantBytes) that was NEVER acquired from the pool.
 * ReleaseCredit must clamp to the actual used_ and return only the real freed amount.
 * The ledger must be credited with the actual freed amount, not wantBytes, otherwise future
 * ACKs are absorbed by an over-credited ledger and credit never returns to the pool. */
/* Regression: if reclaim credits ledger with wantBytes (bug), a later ACK is fully absorbed
 * and credit never returns to the pool — proving the underflow bug's cascading effect. */
/* ReleaseCredit returns the actual freed amount (clamped on underflow). */
TEST_F(UrmaFcTxCreditTest, ReleaseCreditReturnsActualFreed)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    EXPECT_EQ(600U, limiter.ReleaseCredit(600));
    EXPECT_EQ(400U, limiter.OutstandingBytes());
    EXPECT_EQ(400U, limiter.ReleaseCredit(600)); /* underflow: clamps, frees 400 */
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* Every released byte goes to the pool; nothing is held per socket. */
TEST_F(UrmaFcTxCreditTest, ReleaseTxCreditGoesToPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);
    EXPECT_EQ(400U, sock.FcTxCredit().DecreaseTxInflight(400));
    sock.FcTxCredit().ReleaseTxCredit(400, false);
    EXPECT_EQ(600U, limiter.OutstandingBytes());
    EXPECT_EQ(600U, sock.FcTxCredit().DecreaseTxInflight(600));
    sock.FcTxCredit().ReleaseTxCredit(600, true); /* the ACK path's release shard */
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

TEST_F(UrmaFcTxCreditTest, ReleaseTxCreditZeroBytesIsNoop)
{
    UrmaSocket sock(TEST_FD);
    sock.FcTxCredit().ReleaseTxCredit(0, false);
    sock.FcTxCredit().ReleaseTxCredit(0, true);
    EXPECT_EQ(0U, UrmaFcTxCreditLimiter::Instance().OutstandingBytes());
}

/* Per-connection share: the reservation counts against the socket's own allowance and the ACK claim
 * returns it, so the share bounds one connection without standing in for the pool. */
TEST_F(UrmaFcTxCreditTest, ReserveStopsAtThePerConnectionShare)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(3000, 4096));
    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(1096, 4096));
    EXPECT_EQ(4096U, sock.FcTxCredit().inflightCredit.load());
    EXPECT_FALSE(sock.FcTxCredit().TryReserveTxCredit(1, 4096)); /* the share is exactly full */
    EXPECT_EQ(4096U, sock.FcTxCredit().inflightCredit.load());   /* a refused reservation leaves nothing */

    EXPECT_EQ(4096U, sock.FcTxCredit().DecreaseTxInflight(4096)); /* the ACK claim frees the share */
    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(4096, 4096));
    EXPECT_EQ(4096U, sock.FcTxCredit().inflightCredit.load());
}

/* A batch larger than the share passes only while the connection has nothing in flight; a share of 0
 * turns the bound off and leaves the pool as the only limit. */
TEST_F(UrmaFcTxCreditTest, OversizeReservationPassesOnlyAloneAndShareZeroIsNoShare)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(2000, 4096));
    EXPECT_FALSE(sock.FcTxCredit().TryReserveTxCredit(8192, 4096)); /* not alone */
    EXPECT_EQ(2000U, sock.FcTxCredit().inflightCredit.load());
    sock.FcTxCredit().DecreaseTxInflight(2000);
    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(8192, 4096)); /* alone: the single oversize batch */
    EXPECT_EQ(8192U, sock.FcTxCredit().inflightCredit.load());
    EXPECT_FALSE(sock.FcTxCredit().TryReserveTxCredit(4096, 4096));
    sock.FcTxCredit().DecreaseTxInflight(8192);

    EXPECT_TRUE(sock.FcTxCredit().TryReserveTxCredit(1U << 20, 0));
    EXPECT_EQ(1U << 20, sock.FcTxCredit().inflightCredit.load());
}

/* Isolation drains the in-flight credit once and keeps the mark. It shares one word with the park
 * time, and a writer publishes and clears the park time by compare_exchange, so an isolation set
 * meanwhile is never overwritten. */
TEST_F(UrmaFcTxCreditTest, IsolateDrainsOnceAndKeepsTheMark)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    EXPECT_EQ(0U, sock.FcTxCredit().HeldParkTime());
    EXPECT_FALSE(sock.FcTxCredit().TxCreditIsolated());
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);

    sock.FcTxCredit().IsolateTxCredit();
    EXPECT_TRUE(sock.FcTxCredit().TxCreditIsolated());
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    EXPECT_EQ(0U, limiter.OutstandingBytes());

    sock.FcTxCredit().IsolateTxCredit(); /* idempotent: nothing left to drain */
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_TRUE(sock.FcTxCredit().TxCreditIsolated());

    /* A park time is not an isolation. */
    ASSERT_TRUE(sock.FcTxCredit().CompareExchangeHeldParkTime(UrmaFcTxCredit::kTxCreditIsolated, 0));
    EXPECT_TRUE(sock.FcTxCredit().CompareExchangeHeldParkTime(0U, 12345));
    EXPECT_FALSE(sock.FcTxCredit().TxCreditIsolated());
    EXPECT_EQ(12345U, sock.FcTxCredit().HeldParkTime());
    EXPECT_FALSE(sock.FcTxCredit().CompareExchangeHeldParkTime(0U, 777)); /* a stale "nothing pending" read */
    EXPECT_EQ(12345U, sock.FcTxCredit().HeldParkTime());
    EXPECT_TRUE(sock.FcTxCredit().CompareExchangeHeldParkTime(12345, 0U));
    EXPECT_EQ(0U, sock.FcTxCredit().HeldParkTime());

    /* Nothing in flight at the verdict: still marked, since a writer can pass the EPIPE check. */
    sock.FcTxCredit().IsolateTxCredit();
    EXPECT_TRUE(sock.FcTxCredit().TxCreditIsolated());

    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    sock.FcTxCredit().IncreaseTxInflight(1000);
    sock.FcTxCredit().IsolateTxCredit();
    EXPECT_FALSE(sock.FcTxCredit().CompareExchangeHeldParkTime(0U, 777)); /* isolated after the read */
    EXPECT_TRUE(sock.FcTxCredit().TxCreditIsolated());
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* Returning credit this call owns claims it first: a drain that already took the bytes (error path,
 * isolation) leaves nothing to return, so the pool never receives them twice. */
TEST_F(UrmaFcTxCreditTest, ReturnTxCreditReturnsOnlyWhatIsOwned)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    UrmaSocket other(OTHER_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    other.FcTxCredit().IncreaseTxInflight(1000);
    ASSERT_TRUE(sock.FcTxCredit().TryReserveTxCredit(2000, 0));
    ASSERT_EQ(2000, limiter.AcquireCredit(2000));
    EXPECT_EQ(3000U, limiter.OutstandingBytes());

    sock.FcTxCredit().ReturnTxCredit(2000, false);
    EXPECT_EQ(1000U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load());
}

/* The same call after a drain: the reservation is already gone, so a losing publish must not send
 * the pool a second copy of those bytes. */
TEST_F(UrmaFcTxCreditTest, ReturnTxCreditAfterDrainReturnsNothing)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    UrmaSocket other(OTHER_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    other.FcTxCredit().IncreaseTxInflight(1000);
    ASSERT_TRUE(sock.FcTxCredit().TryReserveTxCredit(2000, 0));
    ASSERT_EQ(2000, limiter.AcquireCredit(2000));

    sock.FcTxCredit().IsolateTxCredit();
    EXPECT_EQ(1000U, limiter.OutstandingBytes());

    sock.FcTxCredit().ReturnTxCredit(2000, false);
    EXPECT_EQ(1000U, limiter.OutstandingBytes());
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load());
}

/* A registration its own share blocks does not spend the wake-up: the release that fits the healthy
 * connection behind it goes there, and the blocked one keeps its place for its own ack. */
TEST_F(UrmaFcTxCreditTest, WakeSkipsARegistrationItsOwnShareBlocks)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    g_wokenFds.clear();
    limiter.Init(true, 8192, &RecordNotify);
    UrmaSocket blocked(9003);
    UrmaSocket behind(TEST_FD);
    ASSERT_EQ(4096, limiter.AcquireCredit(4096));
    blocked.FcTxCredit().IncreaseTxInflight(4096); /* its whole share */
    uint64_t parkTime = 0;
    ASSERT_GT(limiter.ParkSocket(blocked.FcTxCredit().waiter, 9003, blocked.SockGeneration(), 4096, 0, &parkTime,
                                 &blocked.FcTxCredit().inflightCredit, 4096),
              0U);
    uint64_t behindParkTime = 0;
    ASSERT_GT(limiter.ParkSocket(behind.FcTxCredit().waiter, TEST_FD, behind.SockGeneration(), 4096, 0, &behindParkTime,
                                 &behind.FcTxCredit().inflightCredit, 4096),
              0U);
    ASSERT_EQ(2U, limiter.WaitingCount());

    limiter.ReleaseCredit(4096); /* fits the head's demand; its own share does not */
    ASSERT_EQ(1U, g_wokenFds.size());
    EXPECT_EQ(TEST_FD, g_wokenFds[0]);
    EXPECT_EQ(1U, limiter.WaitingCount());

    blocked.FcTxCredit().DecreaseTxInflight(4096); /* its own ack frees the share */
    ASSERT_EQ(4096, limiter.AcquireCredit(4096));
    limiter.ReleaseCredit(4096);
    ASSERT_EQ(2U, g_wokenFds.size());
    EXPECT_EQ(9003, g_wokenFds[1]);
    EXPECT_EQ(0U, limiter.WaitingCount());
}

/* The dead connection's registration is dropped before its credit goes back, so the wake that
 * return triggers belongs to a live connection. */
TEST_F(UrmaFcTxCreditTest, IsolateLeavesTheWakeToLiveConnections)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    g_wokenFds.clear();
    limiter.Init(true, 8192, &RecordNotify);
    UrmaSocket dead(9003);
    UrmaSocket live(TEST_FD);
    ASSERT_EQ(4096, limiter.AcquireCredit(4096));
    dead.FcTxCredit().IncreaseTxInflight(4096);
    uint64_t parkTime = 0;
    ASSERT_GT(limiter.ParkSocket(dead.FcTxCredit().waiter, 9003, dead.SockGeneration(), 4096, 0, &parkTime,
                                 &dead.FcTxCredit().inflightCredit, 0),
              0U);
    uint64_t liveParkTime = 0;
    ASSERT_GT(limiter.ParkSocket(live.FcTxCredit().waiter, TEST_FD, live.SockGeneration(), 4096, 0, &liveParkTime,
                                 &live.FcTxCredit().inflightCredit, 0),
              0U);
    ASSERT_EQ(2U, limiter.WaitingCount());

    dead.FcTxCredit().IsolateTxCredit();
    ASSERT_EQ(1U, g_wokenFds.size());
    EXPECT_EQ(TEST_FD, g_wokenFds[0]);
    EXPECT_EQ(0U, limiter.WaitingCount());
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* The gate takes pool bytes first and reserves the share second; a connection judged dead in
 * between therefore cannot reserve, and the pool bytes go back with it. */
TEST_F(UrmaFcTxCreditTest, ReserveRefusesAnIsolatedSocket)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));

    sock.FcTxCredit().IsolateTxCredit();
    ASSERT_TRUE(sock.FcTxCredit().TxCreditIsolated());

    EXPECT_FALSE(sock.FcTxCredit().TryReserveTxCredit(1000, 0));    /* no share: still refused */
    EXPECT_FALSE(sock.FcTxCredit().TryReserveTxCredit(1000, 4096)); /* with a free share: refused */
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load());
    EXPECT_EQ(1000U, limiter.OutstandingBytes());
    limiter.ReleaseCredit(1000);
}

/* A grant whose publish loses returns exactly what it still owns: the share reservation comes back,
 * and nothing is returned for a reservation an isolation already took. */
TEST_F(UrmaFcTxCreditTest, LostPublishReturnsTheReservationExactlyOnce)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    UrmaSocket other(OTHER_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000)); /* another connection holds part of the pool */
    other.FcTxCredit().IncreaseTxInflight(1000);
    ASSERT_TRUE(sock.FcTxCredit().TryReserveTxCredit(2000, 0));
    ASSERT_EQ(2000, limiter.AcquireCredit(2000));

    /* the publish loses: the socket no longer holds the parkTime this call read */
    EXPECT_EQ(0U, FcAcquireTxCreditBytesSlow(sock, 12345U, 2000, 0, 2000));
    EXPECT_EQ(0, sock.FcTxCredit().inflightCredit.load()); /* its reservation came back ... */
    EXPECT_EQ(1000U, limiter.OutstandingBytes());        /* ... and so did its pool bytes, once */
}

TEST_F(UrmaFcTxCreditTest, LostPublishAfterIsolateReturnsNothing)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    UrmaSocket sock(TEST_FD);
    UrmaSocket other(OTHER_FD);
    ASSERT_EQ(1000, limiter.AcquireCredit(1000));
    other.FcTxCredit().IncreaseTxInflight(1000);
    ASSERT_TRUE(sock.FcTxCredit().TryReserveTxCredit(2000, 0));
    ASSERT_EQ(2000, limiter.AcquireCredit(2000));

    sock.FcTxCredit().IsolateTxCredit(); /* takes the whole 2000 and returns it */
    EXPECT_EQ(1000U, limiter.OutstandingBytes());

    EXPECT_EQ(0U, FcAcquireTxCreditBytesSlow(sock, 12345U, 2000, 0, 2000));
    EXPECT_EQ(1000U, limiter.OutstandingBytes()); /* no second copy went back */
}

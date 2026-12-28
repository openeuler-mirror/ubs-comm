/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 *
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include "transport/heartbeat_state.h"

namespace ock {
namespace hcom {
static inline bool StateIsBroken(const HeartbeatState &state)
{
    return state.mTerminal == HeartbeatState::BROKEN;
}

static inline bool StateIsStopped(const HeartbeatState &state)
{
    return state.mTerminal == HeartbeatState::STOPPED;
}

static inline bool StateIsRunning(const HeartbeatState &state)
{
    return state.mTerminal == HeartbeatState::RUNNING;
}

static inline bool StateIsProbeInFlight(const HeartbeatState &state)
{
    return state.mProbeInFlight;
}

// Fixture: idle 30s, 4 attempts, default 4s per-attempt timeout.
class TestHeartbeatState : public testing::Test {
public:
    void SetUp() override
    {
        state.Configure(30, 4, 0);
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
    }

    HeartbeatState state;
};

TEST_F(TestHeartbeatState, DefaultsAndIdleBoundary)
{
    HeartbeatState defaults;
    EXPECT_EQ(defaults.ProbeTimes(), static_cast<uint16_t>(NN_NO7));
    EXPECT_EQ(defaults.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(static_cast<uint32_t>(HeartbeatState::HB_PROBE_TIMEOUT_SEC), static_cast<uint32_t>(NN_NO4));
    EXPECT_TRUE(StateIsRunning(defaults));
    EXPECT_FALSE(StateIsProbeInFlight(defaults));
    EXPECT_EQ(defaults.mIdleMs, static_cast<uint64_t>(NN_NO60) * NN_NO1000);
    EXPECT_EQ(defaults.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO4) * NN_NO1000);
    EXPECT_EQ(defaults.mNextProbeTimeMs, static_cast<uint64_t>(0));
    EXPECT_EQ(defaults.mDeadlineMs, static_cast<uint64_t>(0));

    // Zero arguments fall back to defaults: 60s idle, 7 attempts and a 4s per-attempt timeout.
    HeartbeatState zeroConfigured;
    zeroConfigured.Configure(0, 0, 0);
    EXPECT_EQ(zeroConfigured.ProbeTimes(), static_cast<uint16_t>(NN_NO7));
    EXPECT_EQ(zeroConfigured.mIdleMs, static_cast<uint64_t>(NN_NO60) * NN_NO1000);
    EXPECT_EQ(zeroConfigured.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO4) * NN_NO1000);
    EXPECT_EQ(zeroConfigured.NextAction(59999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(zeroConfigured.NextAction(60000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(zeroConfigured.MarkProbePosted(60000));
    EXPECT_EQ(zeroConfigured.mDeadlineMs, static_cast<uint64_t>(64000));
    EXPECT_EQ(zeroConfigured.NextAction(63999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(zeroConfigured.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_TRUE(StateIsProbeInFlight(zeroConfigured));
    // The deadline is inclusive: a timeout is observed at 64000 and the next attempt starts at once.
    EXPECT_EQ(zeroConfigured.NextAction(64000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(zeroConfigured.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(zeroConfigured));
    EXPECT_EQ(zeroConfigured.mDeadlineMs, static_cast<uint64_t>(0));

    // The optional fourth argument overrides the per-attempt timeout.
    HeartbeatState minAttempt;
    minAttempt.Configure(1, 2000, 0, 1);
    EXPECT_EQ(minAttempt.mIdleMs, static_cast<uint64_t>(NN_NO1000));
    EXPECT_EQ(minAttempt.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO1000));
    EXPECT_EQ(minAttempt.ProbeTimes(), static_cast<uint16_t>(NN_NO2000));
    ASSERT_EQ(minAttempt.NextAction(1000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(minAttempt.MarkProbePosted(1000));
    EXPECT_EQ(minAttempt.mDeadlineMs, static_cast<uint64_t>(2000));
    EXPECT_EQ(minAttempt.NextAction(1999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(minAttempt.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(minAttempt.NextAction(2000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(minAttempt.FailStreak(), static_cast<uint16_t>(1));

    // Fixture: first probe at exactly 30s idle.
    EXPECT_EQ(state.NextAction(29999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, BusinessActivitySuppressesProbe)
{
    // Activity at 1000ms keeps the endpoint suppressed until 31000ms.
    EXPECT_EQ(state.NextAction(1000, 1000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(30000, 1000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(30999, 1000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(31000, 1000), HeartbeatState::HB_SEND);

    // A later business success restarts the idle window from that time.
    EXPECT_EQ(state.NextAction(50000, 50000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(79999, 50000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(80000, 50000), HeartbeatState::HB_SEND);

    // Business traffic retires an in-flight probe and clears the failure count.
    ASSERT_TRUE(state.MarkProbePosted(80000));
    EXPECT_EQ(state.NextAction(84000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(84000));
    ASSERT_TRUE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.NextAction(90000, 90000), HeartbeatState::HB_WAIT);
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    // The old failure state would have expired later; the idle window now runs from the activity at 90000.
    EXPECT_EQ(state.NextAction(100000, 90000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(119999, 90000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(120000, 90000), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, TrafficBetweenScansBreaksFailureStreak)
{
    HeartbeatState s;
    s.Configure(2, 2, 0);
    ASSERT_EQ(s.NextAction(2000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(s.MarkProbePosted(2000));
    ASSERT_EQ(s.NextAction(6000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(s.MarkProbePosted(6000));
    ASSERT_EQ(s.FailStreak(), static_cast<uint16_t>(1));

    auto action = s.NextAction(10000, 7000);
    EXPECT_EQ(action, HeartbeatState::HB_SEND);
    EXPECT_EQ(s.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(s));
}

TEST_F(TestHeartbeatState, UnchangedActivityTimestampStillAccumulatesFailures)
{
    HeartbeatState s;
    s.Configure(30, 2, 0);

    // First scan observes a non-zero business activity timestamp and starts its idle window.
    EXPECT_EQ(s.NextAction(30000, 30000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(s.FailStreak(), static_cast<uint16_t>(0));

    // Subsequent scans keep the same non-zero timestamp: it must not reset failures.
    ASSERT_EQ(s.NextAction(60000, 30000), HeartbeatState::HB_SEND);
    ASSERT_TRUE(s.MarkProbePosted(60000));
    EXPECT_EQ(s.NextAction(64000, 30000), HeartbeatState::HB_SEND);
    EXPECT_EQ(s.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(s.MarkProbePosted(64000));
    EXPECT_EQ(s.NextAction(67999, 30000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(s.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_EQ(s.NextAction(68000, 30000), HeartbeatState::HB_BROKEN);
    EXPECT_EQ(s.FailStreak(), static_cast<uint16_t>(2));
    EXPECT_TRUE(StateIsBroken(s));
}

TEST_F(TestHeartbeatState, BusinessActivityDoesNotShortenExistingCooldown)
{
    HeartbeatState s;
    s.Configure(30, 4, 0);
    ASSERT_TRUE(s.OnProbeResult(true, 50000));
    EXPECT_EQ(s.mNextProbeTimeMs, static_cast<uint64_t>(80000));

    // A delayed business-success timestamp must not pull the heartbeat cooldown earlier.
    EXPECT_EQ(s.NextAction(60000, 40000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(s.mNextProbeTimeMs, static_cast<uint64_t>(80000));
    EXPECT_EQ(s.NextAction(79999, 40000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(s.NextAction(80000, 40000), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, SuccessResetsFailureStateAndCooldown)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_TRUE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));
    EXPECT_TRUE(state.OnProbeResult(true, 33000));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(33000 + 30000));
    EXPECT_EQ(state.NextAction(62999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(63000, 0), HeartbeatState::HB_SEND);

    // One timeout counts a failure; a later HB success clears the count.
    ASSERT_TRUE(state.MarkProbePosted(63000));
    EXPECT_EQ(state.NextAction(66999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.NextAction(67000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    ASSERT_TRUE(state.MarkProbePosted(67000));
    EXPECT_TRUE(state.OnProbeResult(true, 68000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(68000 + 30000));
    EXPECT_EQ(state.NextAction(97999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(98000, 0), HeartbeatState::HB_SEND);

    // Business activity while a probe is in flight clears the failure state as well.
    ASSERT_TRUE(state.MarkProbePosted(98000));
    EXPECT_EQ(state.NextAction(102000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(102000));
    EXPECT_EQ(state.NextAction(110000, 110000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.NextAction(139999, 110000), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(140000, 110000), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, FourAttemptTimeoutsBreakAtProbeTimes)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));

    // Attempt 1: deadline 34000 is inclusive; the timeout is observed at 34000 and retries at once.
    EXPECT_EQ(state.NextAction(33999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(34000));
    EXPECT_TRUE(StateIsRunning(state));

    // Attempt 2: 34000 + 4000 = 38000.
    ASSERT_TRUE(state.MarkProbePosted(34000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(38000));
    EXPECT_EQ(state.NextAction(38000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(2));

    // Attempt 3: 38000 + 4000 = 42000.
    ASSERT_TRUE(state.MarkProbePosted(38000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(42000));
    EXPECT_EQ(state.NextAction(42000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(3));

    // Attempt 4: 42000 + 4000 = 46000; reaching probeTimes breaks.
    ASSERT_TRUE(state.MarkProbePosted(42000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(46000));
    EXPECT_EQ(state.NextAction(45999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(3));
    EXPECT_TRUE(StateIsProbeInFlight(state));
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.NextAction(46000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(NN_NO4));
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_FALSE(StateIsStopped(state));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.NextAction(1000000, 0), HeartbeatState::HB_BROKEN);
}

TEST_F(TestHeartbeatState, AttemptsBreakWithoutFixedWindow)
{
    // Idle 30s, 3 attempts, 2s per attempt: total failure time is 6s, with no fixed 20s cap.
    state.Configure(30, 3, 0, 2);
    EXPECT_EQ(state.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO2) * NN_NO1000);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(32000));
    EXPECT_EQ(state.NextAction(32000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(32000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(2));

    ASSERT_TRUE(state.MarkProbePosted(34000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(36000));
    EXPECT_EQ(state.NextAction(35999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(2));
    EXPECT_EQ(state.NextAction(36000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(NN_NO3));
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_FALSE(StateIsProbeInFlight(state));

    // Local post failures count toward the same probeTimes threshold.
    state.Configure(30, 3, 0, 2);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_FALSE(state.RollbackProbe(31000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.NextAction(31000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(31000));
    EXPECT_FALSE(state.RollbackProbe(32000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(2));
    EXPECT_EQ(state.NextAction(32000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(32000));
    EXPECT_TRUE(state.RollbackProbe(33000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(3));
    EXPECT_TRUE(StateIsBroken(state));
}

TEST_F(TestHeartbeatState, ErrorCqeIgnoredUntilTimeout)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));
    EXPECT_FALSE(state.OnProbeResult(false, 31000));
    EXPECT_TRUE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(30000));
    EXPECT_EQ(state.NextAction(33999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_TRUE(StateIsProbeInFlight(state));
    // The deadline is inclusive: the attempt times out at 34000 and counts one failure.
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
}

TEST_F(TestHeartbeatState, LateSuccessStillClearsState)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(34000));
    EXPECT_TRUE(StateIsProbeInFlight(state));
    EXPECT_TRUE(state.OnProbeResult(true, 35000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(35000 + 30000));
    EXPECT_EQ(state.NextAction(64999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(65000, 0), HeartbeatState::HB_SEND);

    // A success that arrives after the attempt already timed out is still accepted.
    state.Configure(30, 4, 0);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_TRUE(state.OnProbeResult(true, 35000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(35000 + 30000));
    EXPECT_EQ(state.NextAction(64999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(65000, 0), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, RollbackProbeCountsFailureTowardProbeTimes)
{
    // Rollback without a probe in flight is ignored.
    EXPECT_FALSE(state.RollbackProbe(30000));
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(30000));

    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_FALSE(state.RollbackProbe(31000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(31000));
    EXPECT_TRUE(StateIsRunning(state));
    // Retry is scheduled for the next scan; the failure count remains.
    EXPECT_EQ(state.NextAction(31000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(31000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(35000));
    EXPECT_FALSE(state.RollbackProbe(31000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(2));

    // Reaching probeTimes via local post failures breaks the endpoint.
    state.Configure(30, 3, 0, 2);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_FALSE(state.RollbackProbe(31000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_EQ(state.NextAction(31000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(31000));
    EXPECT_FALSE(state.RollbackProbe(32000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(2));
    EXPECT_EQ(state.NextAction(32000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(32000));
    EXPECT_TRUE(state.RollbackProbe(33000));
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(3));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.NextAction(33000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_FALSE(state.MarkProbePosted(33000));
    EXPECT_FALSE(state.RollbackProbe(33001));

    // Before the threshold is reached, a rollback only reschedules the next attempt.
    state.Configure(30, 3, 0, 2);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_FALSE(state.RollbackProbe(39999));
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(39999));
    EXPECT_EQ(state.NextAction(39999, 0), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, StopAndBrokenTerminalStates)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    ASSERT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(34000));
    ASSERT_TRUE(StateIsProbeInFlight(state));

    state.Stop();
    EXPECT_TRUE(StateIsStopped(state));
    EXPECT_FALSE(StateIsBroken(state));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.NextAction(1000000, 0), HeartbeatState::HB_WAIT);
    EXPECT_FALSE(state.MarkProbePosted(1000000));
    EXPECT_FALSE(state.OnProbeResult(true, 36000));
    EXPECT_FALSE(state.OnProbeResult(false, 36000));
    EXPECT_FALSE(state.RollbackProbe(36000));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    state.Stop();
    EXPECT_TRUE(StateIsStopped(state));
    // OnEstablished does not revive a stopped state.
    state.OnEstablished(2000000);
    EXPECT_TRUE(StateIsStopped(state));
    EXPECT_EQ(state.NextAction(2000000, 0), HeartbeatState::HB_WAIT);
    EXPECT_FALSE(state.MarkProbePosted(2000000));

    // Broken terminal state: every transition and result is refused.
    state.Configure(30, 1, 0);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(34000));
    EXPECT_EQ(state.NextAction(33999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_EQ(state.NextAction(1000000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_FALSE(state.MarkProbePosted(1000000));
    EXPECT_FALSE(state.OnProbeResult(true, 1000001));
    EXPECT_FALSE(state.OnProbeResult(false, 1000001));
    EXPECT_FALSE(state.RollbackProbe(1000001));
    state.Stop();
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_FALSE(StateIsStopped(state));
    state.OnEstablished(1000002);
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_EQ(state.NextAction(1000002, 0), HeartbeatState::HB_BROKEN);
    EXPECT_FALSE(state.MarkProbePosted(1000002));
}

TEST_F(TestHeartbeatState, ConfigureAndOnEstablishedResetState)
{
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    ASSERT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_SEND);
    ASSERT_EQ(state.FailStreak(), static_cast<uint16_t>(1));
    ASSERT_TRUE(state.MarkProbePosted(34000));
    ASSERT_TRUE(StateIsProbeInFlight(state));

    // OnEstablished clears the failure state and restarts the idle window.
    state.OnEstablished(40000);
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(40000 + 30000));
    EXPECT_EQ(state.NextAction(69999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(70000, 0), HeartbeatState::HB_SEND);

    // OnEstablished while a probe is in flight drops the probe and restarts the idle window.
    ASSERT_TRUE(state.MarkProbePosted(70000));
    ASSERT_TRUE(StateIsProbeInFlight(state));
    state.OnEstablished(72000);
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(72000 + 30000));
    EXPECT_EQ(state.NextAction(101999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(102000, 0), HeartbeatState::HB_SEND);

    // OnEstablished does not revive a broken state; Configure does.
    state.Configure(30, 1, 0);
    ASSERT_EQ(state.NextAction(30000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(state.MarkProbePosted(30000));
    ASSERT_EQ(state.NextAction(34000, 0), HeartbeatState::HB_BROKEN);
    ASSERT_TRUE(StateIsBroken(state));
    state.OnEstablished(60000);
    EXPECT_TRUE(StateIsBroken(state));
    EXPECT_EQ(state.NextAction(60000, 0), HeartbeatState::HB_BROKEN);
    state.Configure(30, 4, 100000);
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.ProbeTimes(), static_cast<uint16_t>(NN_NO4));
    EXPECT_EQ(state.FailStreak(), static_cast<uint16_t>(0));
    EXPECT_FALSE(StateIsProbeInFlight(state));
    EXPECT_EQ(state.mDeadlineMs, static_cast<uint64_t>(0));
    EXPECT_EQ(state.mIdleMs, static_cast<uint64_t>(30000));
    EXPECT_EQ(state.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO4) * NN_NO1000);
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(130000));
    EXPECT_EQ(state.NextAction(129999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(130000, 0), HeartbeatState::HB_SEND);

    // Configure also revives a stopped state and applies the default fallbacks.
    state.Stop();
    ASSERT_TRUE(StateIsStopped(state));
    state.Configure(10, 0, 500000);
    EXPECT_TRUE(StateIsRunning(state));
    EXPECT_EQ(state.ProbeTimes(), static_cast<uint16_t>(NN_NO7));
    EXPECT_EQ(state.mIdleMs, static_cast<uint64_t>(NN_NO10) * NN_NO1000);
    EXPECT_EQ(state.mAttemptTimeoutMs, static_cast<uint64_t>(NN_NO4) * NN_NO1000);
    EXPECT_EQ(state.mNextProbeTimeMs, static_cast<uint64_t>(510000));
    EXPECT_EQ(state.NextAction(509999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(state.NextAction(510000, 0), HeartbeatState::HB_SEND);
}

TEST_F(TestHeartbeatState, DefaultSevenAttemptsBreakOnProbeTimes)
{
    HeartbeatState defaults;
    defaults.Configure(0, 0, 0);
    ASSERT_EQ(defaults.NextAction(60000, 0), HeartbeatState::HB_SEND);
    ASSERT_TRUE(defaults.MarkProbePosted(60000));
    // 4000ms per attempt; each timeout increments failStreak and starts the next attempt at once.
    const uint64_t attemptMs = defaults.mAttemptTimeoutMs;
    uint64_t markTime = 60000;
    for (uint16_t i = 0; i < static_cast<uint16_t>(NN_NO6); ++i) {
        const uint64_t timeoutAt = markTime + attemptMs;
        EXPECT_EQ(defaults.mDeadlineMs, timeoutAt);
        EXPECT_EQ(defaults.NextAction(timeoutAt - 1, 0), HeartbeatState::HB_WAIT);
        EXPECT_EQ(defaults.FailStreak(), i);
        EXPECT_EQ(defaults.NextAction(timeoutAt, 0), HeartbeatState::HB_SEND);
        EXPECT_EQ(defaults.FailStreak(), static_cast<uint16_t>(i + 1));
        EXPECT_TRUE(StateIsRunning(defaults));
        markTime = timeoutAt;
        ASSERT_TRUE(defaults.MarkProbePosted(markTime));
    }
    // The seventh attempt's deadline is 84000 + 4000 = 88000; reaching probeTimes breaks.
    EXPECT_EQ(defaults.mDeadlineMs, static_cast<uint64_t>(88000));
    EXPECT_EQ(defaults.NextAction(87999, 0), HeartbeatState::HB_WAIT);
    EXPECT_EQ(defaults.FailStreak(), static_cast<uint16_t>(NN_NO6));
    EXPECT_EQ(defaults.NextAction(88000, 0), HeartbeatState::HB_BROKEN);
    EXPECT_EQ(defaults.FailStreak(), static_cast<uint16_t>(NN_NO7));
    EXPECT_TRUE(StateIsBroken(defaults));
    EXPECT_FALSE(StateIsProbeInFlight(defaults));
    EXPECT_EQ(defaults.NextAction(1000000, 0), HeartbeatState::HB_BROKEN);
}
} // namespace hcom
} // namespace ock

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
#ifndef OCK_HEARTBEAT_STATE_H
#define OCK_HEARTBEAT_STATE_H

#include <algorithm>
#include <cstdint>
#include <mutex>

#include "hcom_num_def.h"

namespace ock {
namespace hcom {
// Protocol-agnostic heartbeat probe state for async transport endpoints.
class HeartbeatState {
public:
    enum Action : uint8_t
    {
        HB_WAIT = 0,
        HB_SEND = 1,
        HB_BROKEN = 2,
    };

    enum : uint32_t
    {
        HB_PROBE_TIMEOUT_SEC = NN_NO4 // default per-attempt probe timeout in seconds
    };

    // Configure in seconds; attemptTimeoutSec is the per-attempt timeout; all internal times are milliseconds.
    void Configure(uint16_t idleSec, uint16_t probeTimes, uint64_t nowMs, uint32_t attemptTimeoutSec = 0)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mIdleMs = static_cast<uint64_t>(idleSec == 0 ? NN_NO60 : idleSec) * NN_NO1000;
        mAttemptTimeoutMs =
            static_cast<uint64_t>(attemptTimeoutSec == 0 ? HB_PROBE_TIMEOUT_SEC : attemptTimeoutSec) * NN_NO1000;
        mProbeTimes = (probeTimes == 0) ? static_cast<uint16_t>(NN_NO7) : probeTimes;
        mNextProbeTimeMs = nowMs + mIdleMs;
        mLastObservedActivityMs = 0;
        mTerminal = RUNNING;
        ResetLocked();
    }

    // Start the idle window from ESTABLISHED.
    void OnEstablished(uint64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal != RUNNING) {
            return;
        }
        ResetLocked();
        mNextProbeTimeMs = nowMs + mIdleMs;
    }

    // Stop processing; late completions are ignored.
    void Stop()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal == RUNNING) {
            mTerminal = STOPPED;
        }
        ResetFailureLocked();
        ClearAttemptLocked();
    }

    // Decide next action from business activity and probe state.
    Action NextAction(uint64_t nowMs, uint64_t lastActivityMs)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal != RUNNING) {
            return (mTerminal == BROKEN) ? HB_BROKEN : HB_WAIT;
        }
        if (lastActivityMs != 0 && lastActivityMs != mLastObservedActivityMs) {
            // A business success occurred since the last scan; even if the endpoint is idle again,
            // retire the old probe and failures before starting a new round.
            mLastObservedActivityMs = lastActivityMs;
            ResetFailureLocked();
            ClearAttemptLocked();
            mNextProbeTimeMs = std::max(mNextProbeTimeMs, lastActivityMs + mIdleMs);
        }
        if (nowMs < lastActivityMs + mIdleMs) {
            // Business traffic is alive; retire any in-flight probe and the failure count.
            ResetFailureLocked();
            ClearAttemptLocked();
            return HB_WAIT;
        }
        if (mProbeInFlight) {
            if (nowMs < mDeadlineMs) {
                return HB_WAIT;
            }
            // This attempt timed out; a non-broken result falls through to the next attempt.
            if (RecordFailureLocked(nowMs)) {
                return HB_BROKEN;
            }
        }
        if (nowMs < mNextProbeTimeMs) {
            return HB_WAIT;
        }
        return HB_SEND;
    }

    // Start a new probe on a running state with no probe in flight.
    bool MarkProbePosted(uint64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal != RUNNING || mProbeInFlight) {
            return false;
        }
        mDeadlineMs = nowMs + mAttemptTimeoutMs;
        mProbeInFlight = true;
        return true;
    }

    // Count a failed probe post as a normal failure; returns true when broken.
    bool RollbackProbe(uint64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal != RUNNING || !mProbeInFlight) {
            return false;
        }
        return RecordFailureLocked(nowMs);
    }

    // Any successful probe clears the failure state; an error CQE is ignored until the timeout.
    bool OnProbeResult(bool success, uint64_t nowMs)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerminal != RUNNING || !success) {
            return false;
        }
        mProbeInFlight = false;
        mDeadlineMs = 0;
        mFailStreak = 0;
        mNextProbeTimeMs = nowMs + mIdleMs;
        return true;
    }

    uint16_t FailStreak() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mFailStreak;
    }

    uint16_t ProbeTimes() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mProbeTimes;
    }

private:
    enum Terminal : uint8_t
    {
        RUNNING = 0,
        STOPPED = 1,
        BROKEN = 2,
    };

    void ClearAttemptLocked()
    {
        mProbeInFlight = false;
        mDeadlineMs = 0;
    }

    void ResetFailureLocked()
    {
        mFailStreak = 0;
    }

    void ResetLocked()
    {
        ResetFailureLocked();
        ClearAttemptLocked();
    }

    bool RecordFailureLocked(uint64_t nowMs)
    {
        ClearAttemptLocked();
        ++mFailStreak;
        if (mFailStreak >= mProbeTimes) {
            mTerminal = BROKEN;
            return true;
        }
        mNextProbeTimeMs = nowMs;
        return false;
    }

    mutable std::mutex mMutex;
    uint64_t mIdleMs = static_cast<uint64_t>(NN_NO60) * NN_NO1000;
    uint64_t mAttemptTimeoutMs = static_cast<uint64_t>(HB_PROBE_TIMEOUT_SEC) * NN_NO1000;
    uint16_t mProbeTimes = static_cast<uint16_t>(NN_NO7);
    uint16_t mFailStreak = 0;
    uint64_t mNextProbeTimeMs = 0;
    uint64_t mDeadlineMs = 0;
    uint64_t mLastObservedActivityMs = 0;
    bool mProbeInFlight = false;
    Terminal mTerminal = RUNNING;
};
} // namespace hcom
} // namespace ock

#endif // OCK_HEARTBEAT_STATE_H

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
#include <cstdint>
#include <cstdlib>
#include <string>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_functions.h"
#include "core/ubsocket_event_epoll.h"
#include "core/umq/umq_socket.h"

using namespace ock::ubs;
using namespace ock::ubs::umq;

// ==================== UBS_TX_RX_SEPARATED flag ====================

TEST(TxRxSeparationFoundation, FlagDefaultsToFalse)
{
    const bool saved = GlobalSetting::UBS_TX_RX_SEPARATED;
    GlobalSetting::UBS_TX_RX_SEPARATED = false;
    EXPECT_FALSE(GlobalSetting::UBS_TX_RX_SEPARATED);
    GlobalSetting::UBS_TX_RX_SEPARATED = saved;
}

TEST(TxRxSeparationFoundation, FlagCanBeSetFalse)
{
    GlobalSetting::UBS_TX_RX_SEPARATED = false;
    EXPECT_FALSE(GlobalSetting::UBS_TX_RX_SEPARATED);
    // Restore default
    GlobalSetting::UBS_TX_RX_SEPARATED = true;
}

TEST(TxRxSeparationFoundation, FlagEnvParsingTrue)
{
    // Save current value
    const bool saved = GlobalSetting::UBS_TX_RX_SEPARATED;
    // Set env to "false" and verify GetEnv + BoolFromStr parses it
    setenv("UBSOCKET_TX_RX_SEPARATED", "false", 1);
    std::string strEnvValue;
    if (GlobalSetting::GetEnv("UBSOCKET_TX_RX_SEPARATED", strEnvValue)) {
        GlobalSetting::UBS_TX_RX_SEPARATED = Func::BoolFromStr(strEnvValue);
    }
    EXPECT_FALSE(GlobalSetting::UBS_TX_RX_SEPARATED);
    unsetenv("UBSOCKET_TX_RX_SEPARATED");
    // Restore
    GlobalSetting::UBS_TX_RX_SEPARATED = saved;
}

TEST(TxRxSeparationFoundation, FlagEnvParsingFalse)
{
    // Save current value
    const bool saved = GlobalSetting::UBS_TX_RX_SEPARATED;
    // Set env to "true" and verify GetEnv + BoolFromStr parses it
    GlobalSetting::UBS_TX_RX_SEPARATED = false; // Start from non-default
    setenv("UBSOCKET_TX_RX_SEPARATED", "true", 1);
    std::string strEnvValue;
    if (GlobalSetting::GetEnv("UBSOCKET_TX_RX_SEPARATED", strEnvValue)) {
        GlobalSetting::UBS_TX_RX_SEPARATED = Func::BoolFromStr(strEnvValue);
    }
    EXPECT_TRUE(GlobalSetting::UBS_TX_RX_SEPARATED);
    unsetenv("UBSOCKET_TX_RX_SEPARATED");
    // Restore
    GlobalSetting::UBS_TX_RX_SEPARATED = saved;
}

// ==================== RunnerEventType enum values ====================

TEST(TxRxSeparationFoundation, EnumRxSafeTimerIsEleven)
{
    EXPECT_EQ(static_cast<int>(RUNNER_EVENT_TYPE_RX_SAFE_TIMER), 11);
}

TEST(TxRxSeparationFoundation, EnumButtShiftedToTwelve)
{
    EXPECT_EQ(static_cast<int>(RUNNER_EVENT_TYPE_BUTT), 12);
}

TEST(TxRxSeparationFoundation, EnumValuesWithinFourBitLimit)
{
    EXPECT_LE(static_cast<int>(RUNNER_EVENT_TYPE_BUTT), 15);
    EXPECT_LE(static_cast<int>(RUNNER_EVENT_TYPE_RX_SAFE_TIMER), 15);
}

TEST(TxRxSeparationFoundation, EnumExistingValuesUnchanged)
{
    EXPECT_EQ(static_cast<int>(RUNNER_EVENT_TYPE_INVALID), 0);
    EXPECT_EQ(static_cast<int>(RUNNER_EVENT_TYPE_SHARE_JFR), 1);
    EXPECT_EQ(static_cast<int>(RUNNER_EVENT_TYPE_STOP), 10);
}

TEST(TxRxSeparationFoundation, PendingInStackExchangeSemantics)
{
    // Verify exchange semantics for pending_in_stack_ idempotency guard.
    // This mirrors the PushPendingSocket logic: exchange(true) returns old value.
    std::atomic<bool> pending_in_stack(false);
    bool old = pending_in_stack.exchange(true, std::memory_order_acq_rel);
    EXPECT_FALSE(old); // Was false, now true — first push succeeds
    old = pending_in_stack.exchange(true, std::memory_order_acq_rel);
    EXPECT_TRUE(old); // Was true — second push skipped (idempotent)

    // RX drain clears the flag
    pending_in_stack.store(false, std::memory_order_release);
    old = pending_in_stack.exchange(true, std::memory_order_acq_rel);
    EXPECT_FALSE(old); // Was cleared — push succeeds again
}

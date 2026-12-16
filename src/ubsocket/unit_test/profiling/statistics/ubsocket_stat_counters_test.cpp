/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <cstdint>
#include <string>

#include "profiling/statistics/stat_counters.h"
#include "profiling/statistics/stat_data.h"
#include "under_api/urma/dl_urma_api.h"

#include <gtest/gtest.h>

namespace ock {
namespace ubs {
namespace {

constexpr uint64_t TEST_RETRY_COUNT = 42;
constexpr uint64_t SIGNED_PLUS_RETRY_COUNT = 5;
constexpr uint32_t PERF_BUF_MAX = 4096;
constexpr uint32_t PERF_LEN_TOO_BIG = PERF_BUF_MAX + 1;
constexpr uint32_t PERF_LEN_EMPTY = 0;
constexpr int PERF_RET_SUCCESS = 0;
constexpr int PERF_RET_FAILURE = -1;
constexpr int PERF_RET_BAD_LENGTH = -2;
constexpr int PERF_RET_MISSING_PREFIX = -3;
constexpr int PERF_RET_MISSING_NEWLINE = -4;
constexpr int PERF_RET_EMPTY_DIGITS = -5;
constexpr int PERF_RET_LONG_DIGITS = -6;
constexpr int PERF_RET_NON_NUMERIC = -7;
constexpr int PERF_RET_ZERO_LENGTH = -8;
constexpr int PERF_RET_SIGNED_DIGITS = -9;

/* Scripted urma_get_perf_info replacement: each scenario picks one well-formed or malformed
 * perf-info text so every TryGetRetryCount branch is driven through the real UpdateReTxCount. */
int g_perfRet = PERF_RET_SUCCESS;
std::string g_perfText;
bool g_perfLenZero = false;

urma_status_t FakeGetPerfInfo(char *perfBuf, uint32_t *length)
{
    switch (g_perfRet) {
        case PERF_RET_FAILURE:
            return static_cast<urma_status_t>(PERF_RET_FAILURE);
        case PERF_RET_BAD_LENGTH:
            *length = PERF_LEN_TOO_BIG;
            return URMA_SUCCESS;
        case PERF_RET_MISSING_PREFIX:
            g_perfText = "retry_limit: 7\n";
            break;
        case PERF_RET_MISSING_NEWLINE:
            g_perfText = "retry_count: 42";
            break;
        case PERF_RET_EMPTY_DIGITS:
            g_perfText = "retry_count: \n";
            break;
        case PERF_RET_LONG_DIGITS:
            g_perfText = "retry_count: 123456789012345678901\n";
            break;
        case PERF_RET_NON_NUMERIC:
            g_perfText = "retry_count: xyz\n";
            break;
        case PERF_RET_ZERO_LENGTH:
            g_perfText = "retry_count: 42\n";
            g_perfLenZero = true;
            break;
        case PERF_RET_SIGNED_DIGITS:
            g_perfText = "retry_count: +5\n";
            break;
        case PERF_RET_SUCCESS:
        default:
            g_perfText = "retry_count: 42\nother: 1\n";
            break;
    }
    const uint32_t textLen = static_cast<uint32_t>(g_perfText.size());
    const uint32_t copied = textLen < *length ? textLen : *length;
    for (uint32_t i = 0; i < copied; ++i) {
        perfBuf[i] = g_perfText[i];
    }
    *length = g_perfLenZero ? PERF_LEN_EMPTY : textLen;
    return URMA_SUCCESS;
}

urma_status_t FakeStartPerf()
{
    return URMA_SUCCESS;
}

class StatCountersTest : public testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_perfRet = PERF_RET_SUCCESS;
        g_perfText.clear();
        g_perfLenZero = false;
        UrmaApi::LOADED = true;
        UrmaApi::urma_get_perf_info_ptr = FakeGetPerfInfo;
        UrmaApi::urma_start_perf_ptr = FakeStartPerf;
        previousRetryCount_ = StatCounters::TX_RETRY_COUNT.load(std::memory_order_relaxed);
    }

    void TearDown() override
    {
        StatCounters::TX_RETRY_COUNT.store(previousRetryCount_, std::memory_order_relaxed);
        UrmaApi::urma_get_perf_info_ptr = nullptr;
        UrmaApi::urma_start_perf_ptr = nullptr;
        UrmaApi::LOADED = false;
        errno = 0;
    }

    uint64_t previousRetryCount_ = 0;
};

/*
 * Boundary-sensitive spot: TryGetRetryCount accepts 1..20 digits between the prefix and '\n'.
 * Each scenario below pins one boundary of that window (empty, 21 digits, non-numeric, no
 * prefix, no newline, zero-length buffer) plus the success neighbours (plain digits, "+5").
 */
TEST_F(StatCountersTest, UpdateReTxCount_UrmaNotLoaded_ReturnsWithoutPerfCall)
{
    UrmaApi::LOADED = false;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_PerfInfoSuccess_StoresParsedRetryCount)
{
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), TEST_RETRY_COUNT);
}

TEST_F(StatCountersTest, UpdateReTxCount_PerfInfoFailure_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_FAILURE;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_PerfLenExceedsBuffer_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_BAD_LENGTH;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_PerfLenZero_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_ZERO_LENGTH;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_MissingPrefix_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_MISSING_PREFIX;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_MissingNewline_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_MISSING_NEWLINE;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_EmptyDigits_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_EMPTY_DIGITS;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_DigitsExceedMaxLength_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_LONG_DIGITS;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_NonNumericDigits_KeepsPreviousCounter)
{
    g_perfRet = PERF_RET_NON_NUMERIC;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), previousRetryCount_);
}

TEST_F(StatCountersTest, UpdateReTxCount_SignedDigits_AcceptNeighbours)
{
    g_perfRet = PERF_RET_SIGNED_DIGITS;
    StatCounters::UpdateReTxCount();
    EXPECT_EQ(StatCounters::GetReTxCount(), SIGNED_PLUS_RETRY_COUNT);
}

TEST_F(StatCountersTest, GetGlobalStatCounters_MirrorsTrafficCountersIntoHeader)
{
    StatDataHeader header{};
    const uint64_t txPackets = StatCounters::TOTAL_TRAFFIC_COUNTERS[StatCounters::TX_PACKET_COUNT].load();
    StatCounters::GetGlobalStatCounters(&header);
    EXPECT_EQ(static_cast<uint64_t>(header.send_packets), txPackets);
    EXPECT_EQ(header.total_conn, StatCounters::GetConnCount());
    EXPECT_EQ(header.active_conn, StatCounters::GetActiveConnCount());
    EXPECT_EQ(header.re_tx_count, StatCounters::GetReTxCount());
}

} // namespace
} // namespace ubs
} // namespace ock

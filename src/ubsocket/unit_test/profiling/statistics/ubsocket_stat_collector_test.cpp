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

#include <cerrno>
#include <cstdint>
#include <string>
#include <vector>

#include "common/ubsocket_lock.h"
#include "common/ubsocket_scope_exit.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_socket.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "profiling/statistics/stat_collector.h"
#include "profiling/statistics/stat_counters.h"
#include "profiling/statistics/stat_data.h"
#include "profiling/statistics/stat_format.h"

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

namespace ock {
namespace ubs {
namespace {

constexpr int TEST_JETTY_FD = 60;
constexpr uint32_t TEST_CTX_COUNT = 2;
constexpr uint32_t TEST_CTX_ID = 3;
constexpr uint32_t TEST_DATA_JETTY_ID = 11;
constexpr uint32_t TEST_CTRL_JETTY_ID = 12;
constexpr uint32_t TEST_BUCKET_0 = 0;
constexpr uint32_t TEST_BUCKET_1 = 1;
constexpr uint32_t TEST_BUCKET_OUT_OF_RANGE = 9;
constexpr uint64_t TEST_WR_POSTS_LOW = 100;
constexpr uint64_t TEST_WR_POSTS_HIGH = 900;
constexpr uint32_t TEST_REMOTE_COUNT = 4;
constexpr uint8_t TEST_STATE_RECOVERING = 1;
constexpr uint8_t TEST_STATE_RETIRED = 2;
constexpr uint8_t TEST_STATE_UNKNOWN = 9;
constexpr uint64_t MINI_TOTAL_BLOCKS = 100;
constexpr uint64_t MINI_FREE_BLOCKS = 40;
constexpr uint64_t MINI_FREE_OVERFLOW = 200;
constexpr uint32_t MINI_BLOCK_BYTES = 8192;
constexpr uint64_t POOL_FAILURES = 7;
constexpr uint64_t ONE_GIB_TEST_BYTES = 1024ULL * 1024 * 1024;
constexpr uint64_t COLOR_FLAG_ONE = 1;

/* Fake UrmaBackend::GetJettyPoolStat: each scenario installs a canned snapshot. */
enum JettyScenario {
    JETTY_BUSY,
    JETTY_DEDICATED,
    JETTY_MIXED_STATES,
    JETTY_ALL_IDLE,
};

JettyScenario g_jettyScenario = JETTY_BUSY;

std::vector<urma::UrmaJettyPoolCtxInfo> MakeCtxs()
{
    std::vector<urma::UrmaJettyPoolCtxInfo> ctxs(TEST_CTX_COUNT);
    ctxs[TEST_BUCKET_0].bucket_index = TEST_BUCKET_0;
    ctxs[TEST_BUCKET_0].eid_index = TEST_BUCKET_0;
    ctxs[TEST_BUCKET_0].eid_text = "0000:0000:0000:0000";
    ctxs[TEST_BUCKET_0].dev_name = "mlx5_0";
    ctxs[TEST_BUCKET_0].recv_slots = 2;
    ctxs[TEST_BUCKET_0].ctrl_recv_slots = 1;
    ctxs[TEST_BUCKET_1].bucket_index = TEST_BUCKET_1;
    ctxs[TEST_BUCKET_1].eid_index = TEST_BUCKET_1;
    ctxs[TEST_BUCKET_1].eid_text = "0000:0000:0000:0001";
    ctxs[TEST_BUCKET_1].dev_name = "mlx5_1";
    ctxs[TEST_BUCKET_1].recv_slots = 3;
    ctxs[TEST_BUCKET_1].ctrl_recv_slots = 2;
    /* an out-of-range bucket exercises the aggregate skip path */
    urma::UrmaJettyPoolCtxInfo orphan{};
    orphan.bucket_index = TEST_BUCKET_OUT_OF_RANGE;
    orphan.eid_text = "ffff:ffff:ffff:ffff";
    orphan.dev_name = "mlx5_9";
    ctxs.push_back(orphan);
    return ctxs;
}

void FillMixedRows(std::vector<urma::UrmaJettyPoolStatRow> &rows)
{
    urma::UrmaJettyPoolStatRow healthyData{};
    healthyData.bucket_index = TEST_BUCKET_0;
    healthyData.role = urma::JettyStatRole::DATA;
    healthyData.jetty_id = TEST_DATA_JETTY_ID;
    healthyData.state = static_cast<uint8_t>(urma::JettyHealthState::HEALTHY);
    healthyData.wr_posts = TEST_WR_POSTS_LOW;
    healthyData.ctx_id = TEST_CTX_ID;
    healthyData.remote_count = TEST_REMOTE_COUNT;
    rows.push_back(healthyData);

    urma::UrmaJettyPoolStatRow recoveringData = healthyData;
    recoveringData.bucket_index = TEST_BUCKET_1;
    recoveringData.jetty_id = TEST_DATA_JETTY_ID + 1;
    recoveringData.state = TEST_STATE_RECOVERING;
    recoveringData.wr_posts = TEST_WR_POSTS_HIGH;
    recoveringData.remote_count = 0;
    rows.push_back(recoveringData);

    urma::UrmaJettyPoolStatRow retiredCtrl = healthyData;
    retiredCtrl.role = urma::JettyStatRole::CTRL;
    retiredCtrl.jetty_id = TEST_CTRL_JETTY_ID;
    retiredCtrl.state = TEST_STATE_RETIRED;
    retiredCtrl.remote_count = 0;
    rows.push_back(retiredCtrl);

    /* out-of-range bucket with an unknown state: rendered via the "unknown" fallbacks in
     * the detail table (StateName/ctx info) while being skipped by the ctx aggregates */
    urma::UrmaJettyPoolStatRow orphan = healthyData;
    orphan.bucket_index = TEST_BUCKET_OUT_OF_RANGE;
    orphan.jetty_id = TEST_DATA_JETTY_ID + 2;
    orphan.state = TEST_STATE_UNKNOWN;
    orphan.remote_count = 0;
    rows.push_back(orphan);
}

bool FakeGetJettyPoolStat(std::vector<urma::UrmaJettyPoolCtxInfo> &ctxs, std::vector<urma::UrmaJettyPoolStatRow> &rows)
{
    switch (g_jettyScenario) {
        case JETTY_BUSY:
            return false;
        case JETTY_DEDICATED:
            return true;
        case JETTY_ALL_IDLE:
            ctxs = MakeCtxs();
            FillMixedRows(rows);
            for (auto &row : rows) {
                row.state = static_cast<uint8_t>(urma::JettyHealthState::HEALTHY);
                row.remote_count = 0;
            }
            return true;
        case JETTY_MIXED_STATES:
        default:
            ctxs = MakeCtxs();
            FillMixedRows(rows);
            return true;
    }
}

/* Fake UrmaBackend::GetPoolStats: all validity flags on, one out-of-range free-block value. */
bool FakeGetPoolStatsFull(urma::UrmaPoolStats &stats)
{
    stats.memory.reserved_bytes = 4096;
    stats.memory.reserved_valid = true;
    stats.memory.mini_total_blocks = MINI_TOTAL_BLOCKS;
    stats.memory.mini_global_free_blocks = MINI_FREE_BLOCKS;
    stats.memory.mini_valid = true;
    stats.memory.direct_total_bytes = ONE_GIB_TEST_BYTES;
    stats.memory.direct_free_bytes = ONE_GIB_TEST_BYTES;
    stats.memory.direct_valid = true;
    stats.mini_block_size = MINI_BLOCK_BYTES;
    stats.mini_failures = POOL_FAILURES;
    stats.direct_failures = POOL_FAILURES;
    return true;
}

/* Partial snapshot: mini free overflows the total, direct section absent, block size zero. */
bool FakeGetPoolStatsPartial(urma::UrmaPoolStats &stats)
{
    stats.memory.mini_total_blocks = MINI_TOTAL_BLOCKS;
    stats.memory.mini_global_free_blocks = MINI_FREE_OVERFLOW;
    stats.memory.mini_valid = true;
    stats.mini_block_size = 0;
    stats.mini_failures = POOL_FAILURES;
    return true;
}

int g_collectIobufError = 0;
bool g_formatEmptyText = false;

int FakeCollectIobufDump(shrink_allocator::FixedPoolDumpData &dump)
{
    dump.inited = true;
    return g_collectIobufError;
}

void FakeFormatDumpData(const shrink_allocator::FixedPoolDumpData &, std::ostream &os)
{
    if (!g_formatEmptyText) {
        os << "iobuf-dump-text\n";
    }
}

class StatCollectorTest : public testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        g_jettyScenario = JETTY_BUSY;
        g_collectIobufError = 0;
        g_formatEmptyText = false;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        /* 注册的 socket 生命周期与用例等长, 在集合释放后再丢弃本侧引用 */
        registeredSock_ = nullptr;
        errno = 0;
    }

    /* ArraySet 只存裸指针, 本侧 Ref 必须活到用例结束(同 urma_socket_test 的约定) */
    SocketPtr registeredSock_{nullptr};

    void RegisterBareUrmaSocket()
    {
        auto urmaSock = MakeRef<urma::UrmaSocket>(TEST_JETTY_FD);
        registeredSock_ = RefConvert<urma::UrmaSocket, Socket>(urmaSock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_JETTY_FD, registeredSock_.Get());
    }

    /* a socket with an registered connection produces a real StatDataEntry row in CollectStat */
    void RegisterStatSocket()
    {
        auto urmaSock = MakeRef<urma::UrmaSocket>(TEST_JETTY_FD);
        urmaSock->GetStatistics().CountConnection(true);
        registeredSock_ = RefConvert<urma::UrmaSocket, Socket>(urmaSock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_JETTY_FD, registeredSock_.Get());
    }
};

TEST_F(StatCollectorTest, CollectJettyPoolStat_BackendBusy_ReturnsEbusy)
{
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    std::string text;
    g_jettyScenario = JETTY_BUSY;
    EXPECT_EQ(CollectJettyPoolStat(text), EBUSY);
    EXPECT_TRUE(text.empty());
}

TEST_F(StatCollectorTest, CollectJettyPoolStat_NoRows_DedicatedModeText)
{
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    std::string text;
    g_jettyScenario = JETTY_DEDICATED;
    EXPECT_EQ(CollectJettyPoolStat(text), 0);
    EXPECT_NE(text.find("Jetty Pool: dedicated mode, per-connection jetty"), std::string::npos);
}

TEST_F(StatCollectorTest, CollectJettyPoolStat_MixedStates_RendersSummaryAggregateAndDetails)
{
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    RegisterBareUrmaSocket();
    std::string text;
    g_jettyScenario = JETTY_MIXED_STATES;
    ASSERT_EQ(CollectJettyPoolStat(text), 0);

    EXPECT_NE(text.find("---- Jetty Pool (shared) ctx(3) data send(3) ctrl send(1)"), std::string::npos);
    EXPECT_NE(text.find("healthy(2) recovering(1) retired(1)"), std::string::npos);
    EXPECT_NE(text.find("data recv(5) ctrl recv(3)"), std::string::npos);
    EXPECT_NE(text.find("ctx(0) eid[0] 0000:0000:0000:0000 dev(mlx5_0)"), std::string::npos);
    EXPECT_NE(text.find("wr-posts total(900)"), std::string::npos);
    EXPECT_NE(text.find("Ctx"), std::string::npos);
    EXPECT_NE(text.find("RECOVERING"), std::string::npos);
    EXPECT_NE(text.find("RETIRED"), std::string::npos);
    /* the out-of-range row renders through both "unknown" fallbacks */
    EXPECT_NE(text.find("UNKNOWN"), std::string::npos);
    EXPECT_NE(text.find("unknown"), std::string::npos);
    EXPECT_EQ(text.find("(no slot carries connections, all idle)"), std::string::npos);
}

TEST_F(StatCollectorTest, CollectJettyPoolStat_AllIdle_ShowsNoSlotText)
{
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    std::string text;
    g_jettyScenario = JETTY_ALL_IDLE;
    ASSERT_EQ(CollectJettyPoolStat(text), 0);
    EXPECT_NE(text.find("(no slot carries connections, all idle)"), std::string::npos);
}

TEST_F(StatCollectorTest, CollectStat_PoolStatsAndJettyFooter_BuildFramedPayload)
{
    MOCKER_CPP(&urma::UrmaBackend::GetPoolStats).stubs().will(invoke(FakeGetPoolStatsFull));
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    RegisterStatSocket();
    std::string jettyText;
    g_jettyScenario = JETTY_MIXED_STATES;
    ASSERT_EQ(CollectJettyPoolStat(jettyText), 0);

    CLIMessageBuffer buffer;
    ASSERT_TRUE(CollectStat(buffer));
    ASSERT_GE(buffer.DataLen(), sizeof(StatDataHeader));
    const auto &header = *static_cast<const StatDataHeader *>(buffer.Data());
    EXPECT_EQ(header.socket_num, COLOR_FLAG_ONE); /* the registered URMA socket yields one row */
    EXPECT_EQ(header.mini_block_valid, COLOR_FLAG_ONE);
    EXPECT_EQ(header.mini_block_size, MINI_BLOCK_BYTES);
    EXPECT_NE(header.pool_valid & (1ULL << STAT_POOL_RESERVED_BYTES), 0U);
    EXPECT_NE(header.pool_valid & (1ULL << STAT_POOL_MINI_GLOBAL_FREE_BLOCKS), 0U);
    EXPECT_NE(header.pool_valid & (1ULL << STAT_POOL_DIRECT_TOTAL_BYTES), 0U);
    EXPECT_EQ(header.pool[STAT_POOL_MINI_FAILURES], POOL_FAILURES);

    uint32_t textOffset = 0;
    uint32_t textSize = 0;
    ASSERT_TRUE(StatPayloadValid(header, buffer.Data(), buffer.DataLen(), textOffset, textSize));
    EXPECT_NE(textSize, 0U);
    const std::string footer(static_cast<const char *>(buffer.Data()) + textOffset, textSize);
    EXPECT_NE(footer.find("---- Jetty Pool (shared)"), std::string::npos);
}

TEST_F(StatCollectorTest, CollectStat_PartialPoolStats_NoFooter_LegacyPayload)
{
    MOCKER_CPP(&urma::UrmaBackend::GetPoolStats).stubs().will(invoke(FakeGetPoolStatsPartial));
    MOCKER_CPP(&urma::UrmaBackend::GetJettyPoolStat).stubs().will(invoke(FakeGetJettyPoolStat));
    CLIMessageBuffer buffer;
    g_jettyScenario = JETTY_BUSY;
    ASSERT_TRUE(CollectStat(buffer));
    const auto &header = *static_cast<const StatDataHeader *>(buffer.Data());
    EXPECT_EQ(header.mini_block_valid, 0);
    EXPECT_EQ(header.pool_valid & (1ULL << STAT_POOL_MINI_GLOBAL_FREE_BLOCKS), 0U);
    EXPECT_EQ(header.pool_valid & (1ULL << STAT_POOL_DIRECT_TOTAL_BYTES), 0U);
    EXPECT_NE(header.pool_valid & (1ULL << STAT_POOL_MINI_FAILURES), 0U);

    uint32_t textOffset = 0;
    uint32_t textSize = 0;
    ASSERT_TRUE(StatPayloadValid(header, buffer.Data(), buffer.DataLen(), textOffset, textSize));
    EXPECT_EQ(textOffset, 0U);
    EXPECT_EQ(textSize, 0U);
}

TEST_F(StatCollectorTest, CollectIobuf_Success_ReturnsFormattedText)
{
    MOCKER_CPP(&urma::UrmaBackend::CollectIobufDump).stubs().will(invoke(FakeCollectIobufDump));
    std::string text;
    ASSERT_EQ(CollectIobuf(text), 0);
    /* the real renderer is exercised here; the mock above only feeds it a marked snapshot */
    EXPECT_NE(text.find("[dfx]"), std::string::npos);
}

TEST_F(StatCollectorTest, CollectIobuf_BackendError_PropagatesErrorCode)
{
    MOCKER_CPP(&urma::UrmaBackend::CollectIobufDump).stubs().will(invoke(FakeCollectIobufDump));
    std::string text;
    g_collectIobufError = EBUSY;
    EXPECT_EQ(CollectIobuf(text), EBUSY);
    EXPECT_TRUE(text.empty());
}

TEST_F(StatCollectorTest, CollectIobuf_EmptyFormattedText_ReturnsEio)
{
    MOCKER_CPP(&urma::UrmaBackend::CollectIobufDump).stubs().will(invoke(FakeCollectIobufDump));
    MOCKER_CPP(&shrink_allocator::DfxFormatDumpData).stubs().will(invoke(FakeFormatDumpData));
    std::string text;
    g_formatEmptyText = true;
    EXPECT_EQ(CollectIobuf(text), EIO);
    EXPECT_TRUE(text.empty());
}

} // namespace
} // namespace ubs
} // namespace ock

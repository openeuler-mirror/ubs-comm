/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "common/ubsocket_scope_exit.h"
#include "core/urma/fc/urma_fc_rx_credit_limiter.h"
#include "core/urma/fc/urma_fc_tx_credit_limiter.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "profiling/statistics/cli_message_header.h"
#include "profiling/statistics/stat_collector.h"
#include "profiling/statistics/stat_counters.h"
#include "profiling/statistics/stat_data.h"
#include "profiling/statistics/stat_format.h"

#include <gtest/gtest.h>

namespace ock {
namespace ubs {
namespace {

constexpr uint32_t CONTROL_TEST_DATA_SIZE = 0x01020304;
constexpr uint32_t INITIAL_CAPACITY = 16;
constexpr uint32_t INITIAL_DATA_SIZE = 8;
constexpr uint32_t GROWN_CAPACITY = 32;
constexpr uint32_t ONE_ENTRY_SIZE = sizeof(StatDataHeader) + sizeof(StatDataEntry);
constexpr uint64_t WIDE_RETRY_COUNT = 4294967301ULL;
constexpr uint64_t WIDE_TRAFFIC_COUNT = 4294967313ULL;
constexpr uint8_t ALL_METADATA_BITS = STAT_CONN | STAT_LOCAL_EID | STAT_REMOTE_EID | STAT_IP | STAT_RING;
constexpr uint8_t ALL_CLOSE_DIRECTIONS = STAT_RD | STAT_WR | STAT_PEER_WR | STAT_PEER_CLOSED | STAT_PEER_RESET;
constexpr uint8_t INVALID_SOCKET_STATE = 99;
constexpr uint64_t KIB_BOUNDARY_BYTES = 1024;
constexpr uint64_t KIB_FRACTIONAL_BYTES = 1536;
constexpr uint64_t TIB_BOUNDARY_BYTES = 5ULL * 1024 * 1024 * 1024 * 1024;
constexpr uint64_t ONE_GIB_BYTES = 1024ULL * 1024 * 1024;
constexpr uint32_t MINI_BLOCK_BYTES = 8192;
constexpr uint64_t COLOR_ENABLED_FLAG = 1;

/* Build a framed response buffer holding `header` followed by `entries` (no footer). */
bool MakeStatPayload(CLIMessageBuffer &buffer, const StatDataHeader &header,
                     const std::vector<StatDataEntry> &entries = {});

class UbstatStatTest : public testing::Test {};

bool MakeStatPayload(CLIMessageBuffer &buffer, const StatDataHeader &header, const std::vector<StatDataEntry> &entries)
{
    const uint32_t totalSize = static_cast<uint32_t>(sizeof(header) + entries.size() * sizeof(StatDataEntry));
    if (!buffer.AllocateIfNeed(totalSize)) {
        return false;
    }
    auto *data = static_cast<uint8_t *>(buffer.Data());
    std::memcpy(data, &header, sizeof(header));
    if (!entries.empty()) {
        std::memcpy(data + sizeof(header), entries.data(), entries.size() * sizeof(StatDataEntry));
    }
    return buffer.SetDataLen(totalSize);
}

TEST_F(UbstatStatTest, CLIControlHeader_StatResponse_MatchesSevenByteLayout)
{
    const CLIControlHeader header{CLICommand::STAT, CLIErrorCode::INTERNAL_ERROR, CONTROL_TEST_DATA_SIZE,
                                  CLITypeParam::INVALID};
    const std::array<uint8_t, 7> expected{2, 1, 4, 3, 2, 1, 0};
    ASSERT_EQ(sizeof(header), expected.size());
    EXPECT_EQ(std::memcmp(&header, expected.data(), expected.size()), 0);
}

TEST_F(UbstatStatTest, AllocateIfNeed_Reuse_KeepsAddressAndValidLength)
{
    CLIMessageBuffer buffer;
    ASSERT_TRUE(buffer.AllocateIfNeed(INITIAL_CAPACITY));
    ASSERT_TRUE(buffer.SetDataLen(INITIAL_DATA_SIZE));
    const auto *before = buffer.Data();

    EXPECT_TRUE(buffer.AllocateIfNeed(INITIAL_DATA_SIZE));
    EXPECT_EQ(buffer.Data(), before);
    EXPECT_FALSE(buffer.SetDataLen(INITIAL_CAPACITY + 1));
    EXPECT_EQ(buffer.DataLen(), INITIAL_DATA_SIZE);
}

TEST_F(UbstatStatTest, AllocateIfNeed_Grow_ResetsValidLength)
{
    CLIMessageBuffer buffer;
    ASSERT_TRUE(buffer.AllocateIfNeed(INITIAL_CAPACITY));
    ASSERT_TRUE(buffer.SetDataLen(INITIAL_DATA_SIZE));

    ASSERT_TRUE(buffer.AllocateIfNeed(GROWN_CAPACITY));
    EXPECT_EQ(buffer.DataLen(), 0U);
    EXPECT_TRUE(buffer.SetDataLen(GROWN_CAPACITY));
}

TEST_F(UbstatStatTest, ValidSize_EmptyOrOneEntry_AcceptsMatchingLengths)
{
    StatDataHeader header;
    EXPECT_EQ(std::memcmp(header.magic, "UST2", sizeof(header.magic)), 0);
    EXPECT_TRUE(header.ValidSize(sizeof(StatDataHeader)));
    header.socket_num = 1;

    EXPECT_TRUE(header.ValidSize(ONE_ENTRY_SIZE));
}

TEST_F(UbstatStatTest, ValidSize_TruncatedOrTrailingData_RejectsResponse)
{
    StatDataHeader header;
    header.socket_num = 1;
    EXPECT_FALSE(header.ValidSize(ONE_ENTRY_SIZE - 1));
    EXPECT_FALSE(header.ValidSize(ONE_ENTRY_SIZE + 1));

    header.magic[0] = 'X';
    EXPECT_FALSE(header.ValidSize(ONE_ENTRY_SIZE));
}

/* ValidSize keeps its strict binary-only semantics; framed footers are validated from the
 * payload bytes by StatPayloadValid(), which takes over when the binary section is not exact. */
TEST_F(UbstatStatTest, ValidSize_TrailingTextFooter_RejectsResponse)
{
    StatDataHeader header;
    header.socket_num = 1;
    EXPECT_FALSE(header.ValidSize(ONE_ENTRY_SIZE + STAT_FOOTER_HEADER_SIZE + 4));
    EXPECT_FALSE(header.ValidSize(ONE_ENTRY_SIZE + 1024));
}

TEST_F(UbstatStatTest, StatPayloadValid_BinaryOnly_ReportsNoFooter)
{
    std::array<uint8_t, ONE_ENTRY_SIZE> payload{};
    StatDataHeader header;
    header.socket_num = 1;
    std::memcpy(payload.data(), &header, sizeof(header));

    uint32_t offset = 99;
    uint32_t size = 99;
    ASSERT_TRUE(StatPayloadValid(header, payload.data(), static_cast<uint32_t>(payload.size()), offset, size));
    EXPECT_EQ(offset, 0U);
    EXPECT_EQ(size, 0U);
}

TEST_F(UbstatStatTest, StatPayloadValid_FramedFooter_AcceptsExactLength)
{
    constexpr char footerText[] = "Jetty Pool (shared) ctrl send-jetty(2)";
    std::array<uint8_t, ONE_ENTRY_SIZE + STAT_FOOTER_HEADER_SIZE + sizeof(footerText)> payload{};
    StatDataHeader header;
    header.socket_num = 1;
    std::memcpy(payload.data(), &header, sizeof(header));
    StatFooterHeader envelope;
    std::memcpy(envelope.magic, STAT_FOOTER_MAGIC, sizeof(envelope.magic));
    envelope.length = sizeof(footerText);
    std::memcpy(payload.data() + ONE_ENTRY_SIZE, &envelope, sizeof(envelope));
    std::memcpy(payload.data() + ONE_ENTRY_SIZE + STAT_FOOTER_HEADER_SIZE, footerText, sizeof(footerText));

    uint32_t offset = 0;
    uint32_t size = 0;
    ASSERT_TRUE(StatPayloadValid(header, payload.data(), static_cast<uint32_t>(payload.size()), offset, size));
    EXPECT_EQ(offset, ONE_ENTRY_SIZE + STAT_FOOTER_HEADER_SIZE);
    EXPECT_EQ(size, sizeof(footerText));

    /* the CLI formats from the validated span, never from the raw trailing bytes */
    CLIMessageBuffer buffer;
    ASSERT_TRUE(buffer.AllocateIfNeed(payload.size()));
    std::memcpy(buffer.Data(), payload.data(), payload.size());
    ASSERT_TRUE(buffer.SetDataLen(static_cast<uint32_t>(payload.size())));
    EXPECT_NE(FormatStat(buffer, false).find(footerText), std::string::npos);
}

TEST_F(UbstatStatTest, StatPayloadValid_BadEnvelopeOrLength_RejectsPayload)
{
    constexpr char footerText[] = "footer";
    std::array<uint8_t, ONE_ENTRY_SIZE + STAT_FOOTER_HEADER_SIZE + sizeof(footerText)> payload{};
    StatDataHeader header;
    header.socket_num = 1;
    std::memcpy(payload.data(), &header, sizeof(header));
    StatFooterHeader envelope;
    std::memcpy(envelope.magic, STAT_FOOTER_MAGIC, sizeof(envelope.magic));
    envelope.length = sizeof(footerText);
    std::memcpy(payload.data() + ONE_ENTRY_SIZE, &envelope, sizeof(envelope));

    uint32_t offset = 0;
    uint32_t size = 0;
    const auto dataLen = static_cast<uint32_t>(payload.size());

    payload[ONE_ENTRY_SIZE] = 'X';
    EXPECT_FALSE(StatPayloadValid(header, payload.data(), dataLen, offset, size));
    payload[ONE_ENTRY_SIZE] = STAT_FOOTER_MAGIC[0];

    envelope.length = static_cast<uint32_t>(sizeof(footerText) + 1);
    std::memcpy(payload.data() + ONE_ENTRY_SIZE, &envelope, sizeof(envelope));
    EXPECT_FALSE(StatPayloadValid(header, payload.data(), dataLen, offset, size));

    envelope.length = STAT_FOOTER_MAX_SIZE + 1;
    std::memcpy(payload.data() + ONE_ENTRY_SIZE, &envelope, sizeof(envelope));
    EXPECT_FALSE(StatPayloadValid(header, payload.data(), dataLen, offset, size));

    envelope.length = sizeof(footerText);
    std::memcpy(payload.data() + ONE_ENTRY_SIZE, &envelope, sizeof(envelope));
    EXPECT_FALSE(StatPayloadValid(header, payload.data(), ONE_ENTRY_SIZE + 1, offset, size));
    EXPECT_FALSE(StatPayloadValid(header, nullptr, dataLen, offset, size));
}

TEST_F(UbstatStatTest, FormatStat_UnframedTrailingBytes_AreIgnored)
{
    std::array<uint8_t, ONE_ENTRY_SIZE + 4> payload{};
    StatDataHeader header;
    header.socket_num = 1;
    std::memcpy(payload.data(), &header, sizeof(header));
    std::memset(payload.data() + ONE_ENTRY_SIZE, 'X', 4);

    CLIMessageBuffer buffer;
    ASSERT_TRUE(buffer.AllocateIfNeed(payload.size()));
    std::memcpy(buffer.Data(), payload.data(), payload.size());
    ASSERT_TRUE(buffer.SetDataLen(static_cast<uint32_t>(payload.size())));
    EXPECT_EQ(FormatStat(buffer, false).find("XXXX"), std::string::npos);
}

TEST_F(UbstatStatTest, CountConnection_RepeatedRegistration_UpdatesCountersOnce)
{
    const auto connections = StatCounters::GetConnCount();
    const auto clients = StatCounters::GetActiveConnCount();
    {
        StatCounters server;
        ASSERT_TRUE(server.CountConnection(false));
        EXPECT_FALSE(server.IsClient());
        EXPECT_EQ(StatCounters::GetConnCount(), connections + 1);
        EXPECT_EQ(StatCounters::GetActiveConnCount(), clients);

        StatCounters client;
        ASSERT_TRUE(client.CountConnection(true));
        EXPECT_FALSE(client.CountConnection(false));
        EXPECT_TRUE(client.IsClient());
        EXPECT_EQ(StatCounters::GetConnCount(), connections + 2);
        EXPECT_EQ(StatCounters::GetActiveConnCount(), clients + 1);
    }
    EXPECT_EQ(StatCounters::GetConnCount(), connections);
    EXPECT_EQ(StatCounters::GetActiveConnCount(), clients);
}

TEST_F(UbstatStatTest, DecreaseConnectionCount_UpdatesCountersOnceBeforeDestruction)
{
    const auto connections = StatCounters::GetConnCount();
    const auto clients = StatCounters::GetActiveConnCount();
    {
        StatCounters server;
        StatCounters client;
        ASSERT_TRUE(server.CountConnection(false));
        ASSERT_TRUE(client.CountConnection(true));

        server.DecreaseConnectionCount();
        EXPECT_FALSE(server.IsConnectionRegistered());
        EXPECT_EQ(StatCounters::GetConnCount(), connections + 1);
        EXPECT_EQ(StatCounters::GetActiveConnCount(), clients + 1);

        client.DecreaseConnectionCount();
        EXPECT_FALSE(client.IsConnectionRegistered());
        EXPECT_EQ(StatCounters::GetConnCount(), connections);
        EXPECT_EQ(StatCounters::GetActiveConnCount(), clients);
        client.DecreaseConnectionCount();
        EXPECT_FALSE(client.CountConnection(true));
    }
    EXPECT_EQ(StatCounters::GetConnCount(), connections);
    EXPECT_EQ(StatCounters::GetActiveConnCount(), clients);
}

TEST_F(UbstatStatTest, DecreaseConnectionCount_BeforeRegistration_RejectsLateRegistration)
{
    const auto connections = StatCounters::GetConnCount();
    const auto clients = StatCounters::GetActiveConnCount();
    StatCounters client;
    client.DecreaseConnectionCount();
    EXPECT_FALSE(client.CountConnection(true));
    EXPECT_EQ(StatCounters::GetConnCount(), connections);
    EXPECT_EQ(StatCounters::GetActiveConnCount(), clients);
}

TEST_F(UbstatStatTest, CollectStat_DestroyedCounters_PreservesGlobalTrafficTotals)
{
    CLIMessageBuffer buffer;
    ASSERT_TRUE(CollectStat(buffer));
    const auto before = *static_cast<const StatDataHeader *>(buffer.Data());
    constexpr uint64_t sentPackets = 9;
    constexpr uint64_t receivedPackets = 7;
    constexpr uint64_t receivedBytes = 2048;
    {
        StatCounters first;
        StatCounters second;
        first.UpdateStats(StatCounters::TX_PACKET_COUNT, sentPackets);
        first.UpdateStats(StatCounters::RX_PACKET_COUNT, receivedPackets);
        first.UpdateStats(StatCounters::TX_BYTE_COUNT, WIDE_TRAFFIC_COUNT);
        first.UpdateStats(StatCounters::RX_BYTE_COUNT, receivedBytes);
        first.UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
        first.UpdateStats(StatCounters::LARGE_RX_COUNT, 1);
        second.UpdateStats(StatCounters::TX_PACKET_COUNT, sentPackets);
        second.UpdateStats(StatCounters::RX_PACKET_COUNT, receivedPackets);
        second.UpdateStats(StatCounters::TX_BYTE_COUNT, WIDE_TRAFFIC_COUNT);
        second.UpdateStats(StatCounters::RX_BYTE_COUNT, receivedBytes);

        StatDataEntry row{};
        first.GetSocketStatCounters(&row);
        EXPECT_EQ(static_cast<uint64_t>(row.send_packets), sentPackets);
        EXPECT_EQ(static_cast<uint64_t>(row.recv_packets), receivedPackets);
        EXPECT_EQ(static_cast<uint64_t>(row.send_bytes), WIDE_TRAFFIC_COUNT);
        EXPECT_EQ(static_cast<uint64_t>(row.recv_bytes), receivedBytes);
        EXPECT_EQ(static_cast<uint64_t>(row.large_tx), 1U);
        EXPECT_EQ(static_cast<uint64_t>(row.large_rx), 1U);
    }
    ASSERT_TRUE(CollectStat(buffer));
    const auto &after = *static_cast<const StatDataHeader *>(buffer.Data());
    uint32_t textOffset = 0;
    uint32_t textSize = 0;
    ASSERT_TRUE(StatPayloadValid(after, buffer.Data(), buffer.DataLen(), textOffset, textSize));
    EXPECT_EQ(static_cast<uint64_t>(after.send_packets), before.send_packets + 2 * sentPackets);
    EXPECT_EQ(static_cast<uint64_t>(after.recv_packets), before.recv_packets + 2 * receivedPackets);
    EXPECT_EQ(static_cast<uint64_t>(after.send_bytes), before.send_bytes + 2 * WIDE_TRAFFIC_COUNT);
    EXPECT_EQ(static_cast<uint64_t>(after.recv_bytes), before.recv_bytes + 2 * receivedBytes);

    std::ostringstream json;
    OutputKpiJson(json, after);
    EXPECT_NE(json.str().find("\"sendBytes\":" + std::to_string(after.send_bytes) + ','), std::string::npos);
}

TEST_F(UbstatStatTest, CollectStat_RetryCountExceeds32Bits_PreservesValueInTextAndJson)
{
    const auto previousCount = StatCounters::TX_RETRY_COUNT.exchange(WIDE_RETRY_COUNT, std::memory_order_relaxed);
    auto restore = MakeScopeExit([&] { StatCounters::TX_RETRY_COUNT.store(previousCount, std::memory_order_relaxed); });
    CLIMessageBuffer buffer;
    ASSERT_TRUE(CollectStat(buffer));
    ASSERT_GE(buffer.DataLen(), sizeof(StatDataHeader));
    const auto &header = *static_cast<const StatDataHeader *>(buffer.Data());
    uint32_t textOffset = 0;
    uint32_t textSize = 0;
    ASSERT_TRUE(StatPayloadValid(header, buffer.Data(), buffer.DataLen(), textOffset, textSize));
    EXPECT_EQ(static_cast<uint64_t>(header.re_tx_count), WIDE_RETRY_COUNT);

    const auto retryText = std::to_string(WIDE_RETRY_COUNT);
    const auto text = FormatStat(buffer, false);
    const auto key = text.find("ReTx Count");
    ASSERT_NE(key, std::string::npos);
    const auto lineEnd = text.find('\n', key);
    EXPECT_NE(text.substr(key, lineEnd - key).find(retryText), std::string::npos);

    std::ostringstream json;
    OutputKpiJson(json, header);
    EXPECT_NE(json.str().find("\"reTxCount\":" + retryText + ','), std::string::npos);
}

TEST_F(UbstatStatTest, StatTime_InvalidTimestampOrEmptyFormat_ReturnsNA)
{
    /* timestamp wider than time_t becomes negative after the cast */
    EXPECT_EQ(StatTime(UINT64_MAX), "N/A");
    /* strftime writes nothing for an empty format spec */
    EXPECT_EQ(StatTime(0, ""), "N/A");
    EXPECT_NE(StatTime(0), "N/A");
}

TEST_F(UbstatStatTest, FormatStat_ColorAndFullMetadataEntry_RendersAllColumns)
{
    StatDataHeader header;
    header.socket_num = 2;
    header.sample_time = 0;
    StatDataEntry client{};
    client.socket_id = 7;
    client.conn_id = 99;
    client.is_client = true;
    client.state = STAT_ESTABLISHED;
    client.close_directions = ALL_CLOSE_DIRECTIONS;
    client.metadata = ALL_METADATA_BITS;
    const std::string peerIp = "10.0.0.1";
    std::memcpy(client.remote_ip, peerIp.c_str(), peerIp.size() + 1);
    client.send_packets = 5;
    client.recv_packets = 6;
    client.send_bytes = KIB_BOUNDARY_BYTES;
    client.recv_bytes = KIB_FRACTIONAL_BYTES;
    client.large_tx = 1;
    client.large_rx = 2;
    client.ring_capacity = 4096;
    client.ring_available = KIB_BOUNDARY_BYTES;

    /* invalid state and empty metadata take the N/A / NONE fallbacks */
    StatDataEntry server{};
    server.socket_id = 8;
    server.state = INVALID_SOCKET_STATE;
    server.metadata = 0;
    server.close_directions = 0;

    CLIMessageBuffer buffer;
    ASSERT_TRUE(MakeStatPayload(buffer, header, {client, server}));
    const auto plain = FormatStat(buffer, false);
    EXPECT_NE(plain.find("CLI URMA STATISTICS"), std::string::npos);
    EXPECT_NE(plain.find("LOCAL_RD,LOCAL_WR,PEER_WR,PEER_CLOSED,PEER_RESET"), std::string::npos);
    EXPECT_NE(plain.find("ESTABLISHED"), std::string::npos);
    EXPECT_NE(plain.find("10.0.0.1"), std::string::npos);
    EXPECT_NE(plain.find("0000:0000:0000:0000:0000:0000:0000:0000"), std::string::npos);
    EXPECT_NE(plain.find("1 KiB"), std::string::npos);
    EXPECT_NE(plain.find("1.5 KiB"), std::string::npos);
    EXPECT_NE(plain.find("4 KiB"), std::string::npos);
    EXPECT_NE(plain.find("NONE"), std::string::npos);

    const auto colored = FormatStat(buffer, true);
    EXPECT_NE(colored.find("\033[0m"), std::string::npos);
}

TEST_F(UbstatStatTest, FormatStat_PoolFieldsAndUnitBoundaries_AppendsPerBlockSuffix)
{
    StatDataHeader header;
    header.pool_valid = (1ULL << STAT_POOL_FIELD_COUNT) - 1;
    header.pool[STAT_POOL_RESERVED_BYTES] = 0;
    header.pool[STAT_POOL_MINI_TOTAL_BLOCKS] = 100;
    header.pool[STAT_POOL_MINI_GLOBAL_FREE_BLOCKS] = 40;
    header.pool[STAT_POOL_DIRECT_TOTAL_BYTES] = TIB_BOUNDARY_BYTES;
    header.pool[STAT_POOL_DIRECT_FREE_BYTES] = ONE_GIB_BYTES;
    header.pool[STAT_POOL_MINI_FAILURES] = 3;
    header.pool[STAT_POOL_DIRECT_FAILURES] = 4;
    header.mini_block_valid = COLOR_ENABLED_FLAG;
    header.mini_block_size = MINI_BLOCK_BYTES;

    CLIMessageBuffer buffer;
    ASSERT_TRUE(MakeStatPayload(buffer, header));
    const auto text = FormatStat(buffer, false);
    EXPECT_NE(text.find("5 TiB"), std::string::npos);
    EXPECT_NE(text.find("1 GiB"), std::string::npos);
    EXPECT_NE(text.find("(8 KiB/block)"), std::string::npos);

    /* the per-block suffix falls back to N/A when the block size is not exported */
    header.mini_block_valid = 0;
    CLIMessageBuffer invalidBlockBuffer;
    ASSERT_TRUE(MakeStatPayload(invalidBlockBuffer, header));
    EXPECT_NE(FormatStat(invalidBlockBuffer, false).find("(N/A/block)"), std::string::npos);
}

TEST_F(UbstatStatTest, OutputKpiJson_FcStatGating_MasksTxWhenDisabledAndExportsLiveValues)
{
    auto &rxLimiter = urma::UrmaFcRxCreditLimiter::Instance();
    auto &txLimiter = urma::UrmaFcTxCreditLimiter::Instance();
    StatDataHeader header{};

    /* 开关关闭: tx 计数器被 StatEnabled() 门控成 0, rx 的 parked-waiters 强制为 0;
     * 其余 rx 字段导出进程级累计值, 因此断言只覆盖确定性门控字段 */
    std::ostringstream jsonDisabled;
    OutputKpiJson(jsonDisabled, header);
    EXPECT_NE(jsonDisabled.str().find("\"ubsStatFcTxParkCount\":0,"), std::string::npos);
    EXPECT_NE(jsonDisabled.str().find("\"ubsStatFcRxParkedWaiters\":0,"), std::string::npos);

    /* 开关打开: 导出值镜像活单例计数器, 与 getter 比对而非字面 0,
     * 对本进程此前发生过的 park/wake 事件天然免疫(同 urma_fc_rx_credit_limiter_test
     * 的 baseline-delta 约定) */
    rxLimiter.SetStatEnabled(true);
    txLimiter.SetStatEnabled(true);
    auto restore = MakeScopeExit([&] {
        rxLimiter.SetStatEnabled(false);
        txLimiter.SetStatEnabled(false);
    });
    std::ostringstream jsonEnabled;
    OutputKpiJson(jsonEnabled, header);
    const std::string text = jsonEnabled.str();
    EXPECT_NE(text.find("\"flowControl\":{\"ubsStatFcRxParkCount\":" + std::to_string(rxLimiter.ParkCount())),
              std::string::npos);
    EXPECT_NE(text.find("\"ubsStatFcRxParkedWaiters\":" + std::to_string(rxLimiter.WaitingCount())), std::string::npos);
    EXPECT_NE(text.find("\"ubsStatFcTxParkCount\":" + std::to_string(txLimiter.ParkCount())), std::string::npos);
    EXPECT_NE(text.find("\"ubsStatFcTxDenyCount\":" + std::to_string(txLimiter.DenyCount())), std::string::npos);
    EXPECT_NE(text.find("\"ubsStatFcTxWakeDroppedCount\":" + std::to_string(txLimiter.WakeDroppedCount()) + "}}"),
              std::string::npos);
}

} // namespace
} // namespace ubs
} // namespace ock

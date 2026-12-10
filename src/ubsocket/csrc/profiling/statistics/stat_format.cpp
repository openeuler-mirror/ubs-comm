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

#include "stat_format.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <utility>

#include "cli_message_buffer.h"
#include "core/urma/fc/urma_fc_rx_credit_limiter.h"
#include "core/urma/fc/urma_fc_tx_credit_limiter.h"
#include "stat_data.h"

namespace ock {
namespace ubs {

std::string StatTime(uint64_t seconds, const char *format)
{
    const auto stamp = static_cast<time_t>(seconds);
    struct tm local {};
    char text[32] = {};
    if (stamp < 0 || !localtime_r(&stamp, &local) || !strftime(text, sizeof(text), format, &local)) {
        return "N/A";
    }
    return text;
}

namespace {
constexpr const char *GREY = "\033[90m", *GREEN = "\033[32m", *YELLOW = "\033[33m";
constexpr const char *CYAN = "\033[36m", *RED = "\033[31m", *BLUE = "\033[34m";
struct Cell {
    std::string text;
    const char *color = nullptr;

    Cell() = default;

    Cell(std::string value, const char *textColor = nullptr) : text(std::move(value)), color(textColor) {}
};

std::string Bytes(uint64_t bytes)
{
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    if (bytes < 1024) {
        return std::to_string(bytes) + " B";
    }
    long double value = bytes;
    size_t unit = 0;
    while (value >= 1024 && unit < 4) {
        value /= 1024;
        ++unit;
    }
    std::ostringstream text;
    text << std::fixed << std::setprecision(2) << value;
    auto number = text.str();
    number.erase(number.find_last_not_of('0') + 1);
    if (number.back() == '.') {
        number.pop_back();
    }
    return number + " " + units[unit];
}

Cell Value(uint64_t value, bool valid = true, const char *color = nullptr, bool bytes = false)
{
    return valid ? Cell{bytes ? Bytes(value) : std::to_string(value), value == 0 ? GREY : color} : Cell{"N/A", GREY};
}

std::string Eid(const uint8_t *eid)
{
    std::ostringstream text;
    text << std::hex << std::setfill('0');
    for (size_t i = 0; i < CLI_EID_SIZE; i += 2) {
        if (i != 0) {
            text << ':';
        }
        text << std::setw(4) << ((unsigned{eid[i]} << 8) | eid[i + 1]);
    }
    return text.str();
}

using Row = std::array<Cell, 18>;
Row StatRow(const StatDataEntry &r)
{
    const char *states[] = {"OTHER", "ESTABLISHED", "SHUTDOWN", "BROKEN", "CLOSED", "RESET"};
    const char *flags[] = {"LOCAL_RD", "LOCAL_WR", "PEER_WR", "PEER_CLOSED", "PEER_RESET"};
    std::string closed;
    for (size_t i = 0; i < 5; ++i) {
        if ((r.close_directions & (1U << i)) != 0) {
            closed += (closed.empty() ? "" : ",");
            closed += flags[i];
        }
    }
    const bool ring = (r.metadata & STAT_RING) != 0;
    return {{{std::to_string(r.socket_id)},
             Value(r.conn_id, r.metadata & STAT_CONN),
             {r.is_client ? "CLIENT" : "SERVER"},
             {r.state <= STAT_RESET ? states[r.state] : "N/A"},
             {closed.empty() ? "NONE" : closed},
             {r.metadata & STAT_IP ? std::string(r.remote_ip, strnlen(r.remote_ip, sizeof(r.remote_ip))) : "N/A"},
             {r.metadata & STAT_LOCAL_EID ? Eid(r.local_eid) : "N/A"},
             {r.metadata & STAT_REMOTE_EID ? Eid(r.remote_eid) : "N/A"},
             Value(r.recv_packets, true, GREEN),
             Value(r.send_packets, true, GREEN),
             Value(r.recv_bytes, true, YELLOW, true),
             Value(r.send_bytes, true, YELLOW, true),
             Value(r.large_tx, true, CYAN),
             Value(r.large_rx, true, CYAN),
             Value(0),
             Value(0),
             Value(r.ring_capacity, ring, YELLOW, true),
             Value(r.ring_available, ring, YELLOW, true)}};
}
} // namespace

std::string FormatStat(const CLIMessageBuffer &message, bool color)
{
    const auto *header = static_cast<const StatDataHeader *>(message.Data());
    const auto *records = static_cast<const StatDataEntry *>(static_cast<const void *>(header + 1));
    std::ostringstream out;
    const auto print = [&](const Cell &cell) {
        if (color && cell.color != nullptr) {
            out << cell.color << cell.text << "\033[0m";
        } else {
            out << cell.text;
        }
    };
    const auto item = [&](const char *name, const Cell &cell) {
        out << std::left << std::setw(24) << name << ": ";
        print(cell);
        out << '\n';
    };
    print({"CLI URMA STATISTICS", GREEN});
    out << "\n\n";
    item("Sample Time", {StatTime(header->sample_time)});
    item("PID", Value(header->pid));
    item("Process Start Ticks", Value(header->process_start_ticks));
    item("Total Connections", Value(header->total_conn));
    item("Active Connections", Value(header->active_conn));
    item("ReTx Count", Value(header->re_tx_count));
    const char *pool[] = {"Pool Reserved Bytes", "Mini Total Blocks",   "Mini Global Free Blocks", "Direct Total Bytes",
                          "Direct Free Bytes",   "Mini Alloc Failures", "Direct Alloc Failures"};
    static_assert(sizeof(pool) / sizeof(pool[0]) == STAT_POOL_FIELD_COUNT, "stat pool labels");
    for (size_t i = 0; i < STAT_POOL_FIELD_COUNT; ++i) {
        const bool bytes = i == STAT_POOL_RESERVED_BYTES || i == STAT_POOL_DIRECT_TOTAL_BYTES ||
                           i == STAT_POOL_DIRECT_FREE_BYTES;
        auto value = Value(header->pool[i], header->pool_valid & (1U << i),
                           bytes                        ? YELLOW :
                           i >= STAT_POOL_MINI_FAILURES ? RED :
                                                          nullptr,
                           bytes);
        if (i == STAT_POOL_MINI_TOTAL_BLOCKS || i == STAT_POOL_MINI_GLOBAL_FREE_BLOCKS) {
            value.text += " (" + (header->mini_block_valid ? Bytes(header->mini_block_size) : "N/A") + "/block)";
        }
        item(pool[i], value);
    }
    out << '\n';
    static constexpr const char *titles[] = {"SocketFd",
                                             "Conn Id",
                                             "Role",
                                             "State",
                                             "Close Directions",
                                             "Peer IP",
                                             "Local EID",
                                             "Remote EID",
                                             "Recv Packets",
                                             "Send Packets",
                                             "Recv Bytes",
                                             "Send Bytes",
                                             "Large Tx Packets",
                                             "Large Rx Packets",
                                             "Error Packets",
                                             "Lost Packets",
                                             "Send Ring Capacity",
                                             "Send Ring Available"};
    std::array<size_t, sizeof(titles) / sizeof(titles[0])> widths{};
    Row heading;
    for (size_t i = 0; i < widths.size(); ++i) {
        heading[i] = {titles[i], BLUE};
        widths[i] = heading[i].text.size();
    }
    for (uint32_t index = 0; index < header->socket_num; ++index) {
        const auto row = StatRow(records[index]);
        for (size_t i = 0; i < widths.size(); ++i) {
            widths[i] = std::max(widths[i], row[i].text.size());
        }
    }
    const auto printRow = [&](const Row &row) {
        for (size_t i = 0; i < widths.size(); ++i) {
            if (i != 0) {
                out << " | ";
            }
            print(row[i]);
            out << std::string(widths[i] - row[i].text.size(), ' ');
        }
        out << '\n';
    };
    printRow(heading);
    for (uint32_t index = 0; index < header->socket_num; ++index) {
        printRow(StatRow(records[index]));
    }
    /* framed text footer (the jetty pool snapshot); absent in older payloads, and malformed
     * trailing bytes are ignored rather than printed */
    uint32_t text_offset = 0;
    uint32_t text_size = 0;
    if (StatPayloadValid(*header, message.Data(), message.DataLen(), text_offset, text_size) && text_size != 0) {
        out << '\n' << std::string(static_cast<const char *>(message.Data()) + text_offset, text_size);
    }
    return out.str();
}

void OutputKpiJson(std::ostringstream &oss, const StatDataHeader &header)
{
    oss << "{\"timeStamp\":\"" << StatTime(header.sample_time) << "\",\"pid\":\"" << header.pid
        << "\",\"trafficRecords\":{\"totalConnections\":" << header.total_conn
        << ",\"activeConnections\":" << header.active_conn << ",\"reTxCount\":" << header.re_tx_count
        << ",\"sendPackets\":" << header.send_packets << ",\"receivePackets\":" << header.recv_packets
        << ",\"sendBytes\":" << header.send_bytes << ",\"receiveBytes\":" << header.recv_bytes
        << ",\"errorPackets\":0,\"lostPackets\":0}";
    /* Slot-park KPIs of the rx READ credit pool; all 0 until UBS_FC_STAT_ENABLE turns the
     * accounting on. Read once per export period, off the data plane. waiting_ is live FC
     * state rather than a gated counter, so force it to 0 while the switch is off to keep
     * the whole flowControl block all-zero, as documented in the user guide. */
    const auto &fcLimiter = ock::ubs::urma::UrmaFcRxCreditLimiter::Instance();
    oss << ",\"flowControl\":{\"ubsStatFcRxParkCount\":" << fcLimiter.ParkCount()
        << ",\"ubsStatFcRxRepeatParkCount\":" << fcLimiter.RepeatParkCount()
        << ",\"ubsStatFcRxMaxParkDurationNs\":" << fcLimiter.MaxParkDurationNs()
        << ",\"ubsStatFcRxTotalParkDurationNs\":" << fcLimiter.TotalParkDurationNs()
        << ",\"ubsStatFcRxParkedWaiters\":"
        << (fcLimiter.StatEnabled() ? fcLimiter.WaitingCount() : 0U)
        << ",\"ubsStatFcRxWakeCount\":" << fcLimiter.WakeCount()
        << ",\"ubsStatFcRxZeroGrantCount\":" << fcLimiter.ZeroGrantCount();
    /* Same contract for the TX byte gate: every counter stays zero unless
     * UBS_FC_STAT_ENABLE turned the export on, so a switched-off deployment keeps the
     * whole flowControl block all-zero as documented. The TX gate's own counters are
     * stat-gated at collection; the per-field StatEnabled() masking stays as the
     * explicit export contract. */
    const auto &fcTxLimiter = ock::ubs::urma::UrmaFcTxCreditLimiter::Instance();
    const bool txStat = fcTxLimiter.StatEnabled();
    oss << ",\"ubsStatFcTxParkCount\":" << (txStat ? fcTxLimiter.ParkCount() : 0U)
        << ",\"ubsStatFcTxRepeatParkCount\":" << (txStat ? fcTxLimiter.RepeatParkCount() : 0U)
        << ",\"ubsStatFcTxMaxParkDurationNs\":" << (txStat ? fcTxLimiter.MaxParkDurationNs() : 0U)
        << ",\"ubsStatFcTxTotalParkDurationNs\":" << (txStat ? fcTxLimiter.TotalParkDurationNs() : 0U)
        << ",\"ubsStatFcTxParkedWaiters\":" << (txStat ? fcTxLimiter.WaitingCount() : 0U)
        << ",\"ubsStatFcTxWakeCount\":" << (txStat ? fcTxLimiter.WakeCount() : 0U)
        << ",\"ubsStatFcTxDenyCount\":" << (txStat ? fcTxLimiter.DenyCount() : 0U)
        << ",\"ubsStatFcTxGateSkipCount\":" << (txStat ? fcTxLimiter.GateSkipCount() : 0U)
        << ",\"ubsStatFcTxMatchMissCount\":" << (txStat ? fcTxLimiter.MatchMissCount() : 0U)
        << ",\"ubsStatFcTxOversizeGrantCount\":" << (txStat ? fcTxLimiter.OversizeGrantCount() : 0U)
        << ",\"ubsStatFcTxBorrowCount\":" << (txStat ? fcTxLimiter.BorrowCount() : 0U)
        << ",\"ubsStatFcTxFoldBackCount\":" << (txStat ? fcTxLimiter.FoldBackCount() : 0U)
        << ",\"ubsStatFcTxReclaimCount\":" << (txStat ? fcTxLimiter.ReclaimCount() : 0U)
        << ",\"ubsStatFcTxReleaseFoldCount\":"
        << (txStat ? fcTxLimiter.ReleaseFoldCount() : 0U)
        /* Wait-queue liveness. */
        << ",\"ubsStatFcTxOldestWaitNs\":" << (txStat ? fcTxLimiter.OldestWaitNs() : 0U)
        << ",\"ubsStatFcTxWakeLostRaceCount\":" << (txStat ? fcTxLimiter.WakeLostRaceCount() : 0U)
        << ",\"ubsStatFcTxWakeDroppedCount\":" << (txStat ? fcTxLimiter.WakeDroppedCount() : 0U)
        << ",\"ubsStatFcTxStuckReportCount\":" << (txStat ? fcTxLimiter.StuckReportCount() : 0U) << "}}";
}

} // namespace ubs
} // namespace ock

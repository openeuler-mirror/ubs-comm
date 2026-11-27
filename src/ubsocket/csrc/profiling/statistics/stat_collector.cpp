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

#include "stat_collector.h"

#include <cerrno>

#ifdef URMA_BACKEND_ENABLED
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "core/urma/urma_backend.h"
#include "core/urma/urma_socket.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "stat_counters.h"
#include "stat_data.h"
#endif

namespace ock {
namespace ubs {

#ifdef URMA_BACKEND_ENABLED
namespace {

/* per-ctx aggregate of the send slots, printed above the detail table. */
struct JettyPoolCtxAggregate {
    size_t slot_count = 0;
    size_t active = 0;      /* healthy slots pinning at least one socket */
    size_t recovering = 0;
    size_t retired = 0;
    uint64_t remote_total = 0;
    uint32_t remote_max = 0;
    uint64_t wr_posts_total = 0;
    uint64_t wr_posts_max = 0;
};

/* Jetty ids are only unique inside one ctx (and can repeat across data/ctrl), so pin counts
 * are keyed by (role, ctx id, jetty id). */
using RemoteSlotCounts = std::unordered_map<uint64_t, uint32_t>;
using RemoteCountsByRole = std::array<RemoteSlotCounts, 2>;

uint64_t SlotKey(uint32_t ctx_id, uint32_t jetty_id)
{
    return (static_cast<uint64_t>(ctx_id) << 32) | jetty_id;
}

size_t RoleIndex(urma::JettyStatRole role)
{
    return role == urma::JettyStatRole::CTRL ? 1U : 0U;
}

RemoteCountsByRole CountPinnedSockets()
{
    using UrmaSocket = urma::UrmaSocket;
    RemoteCountsByRole counts;
    ArraySet<Socket>::GetInstance().ForEach([&](int, Socket *sock) {
        if (sock->Type() != SocketProtocol::URMA) {
            return;
        }
        auto *urma_socket = static_cast<UrmaSocket *>(sock);
        const auto shared_jetty = urma_socket->SharedJetty();
        if (shared_jetty == nullptr) {
            return;
        }
        const auto ctx = shared_jetty->Context();
        if (ctx == nullptr) {
            return;
        }
        const uint32_t data_id = shared_jetty->SendJettyId();
        if (data_id != 0) {
            ++counts[0][SlotKey(ctx->Id(), data_id)];
        }
        const uint32_t ctrl_id = shared_jetty->CtrlSendJettyId();
        if (ctrl_id != 0) {
            ++counts[1][SlotKey(ctx->Id(), ctrl_id)];
        }
    });
    return counts;
}

void FillRemoteCounts(std::vector<urma::UrmaJettyPoolStatRow> &rows)
{
    const auto counts = CountPinnedSockets();
    for (auto &row : rows) {
        const auto &by_jetty = counts[RoleIndex(row.role)];
        const auto it = by_jetty.find(SlotKey(row.ctx_id, row.jetty_id));
        row.remote_count = it != by_jetty.end() ? it->second : 0;
    }
}

const char *RoleName(urma::JettyStatRole role)
{
    return role == urma::JettyStatRole::CTRL ? "CTRL" : "DATA";
}

const char *StateName(uint8_t state)
{
    static const char *names[] = {"HEALTHY", "RECOVERING", "RETIRED"};
    return state < 3 ? names[state] : "UNKNOWN";
}

bool RowHasData(const urma::UrmaJettyPoolStatRow &row)
{
    return static_cast<urma::JettyHealthState>(row.state) != urma::JettyHealthState::HEALTHY || row.remote_count != 0;
}

struct JettyPoolSummary {
    size_t data_slots = 0;
    size_t ctrl_slots = 0;
    size_t healthy = 0;
    size_t recovering = 0;
    size_t retired = 0;
    std::vector<JettyPoolCtxAggregate> by_ctx;
    std::vector<JettyPoolCtxAggregate> ctrl_by_ctx;
};

/* One pass over rows fills the process-wide state counts and both per-role per-ctx aggregates. */
JettyPoolSummary SummarizeRows(size_t ctx_count, const std::vector<urma::UrmaJettyPoolStatRow> &rows)
{
    JettyPoolSummary summary;
    summary.by_ctx.resize(ctx_count);
    summary.ctrl_by_ctx.resize(ctx_count);
    for (const auto &row : rows) {
        const bool is_ctrl = row.role == urma::JettyStatRole::CTRL;
        if (is_ctrl) {
            ++summary.ctrl_slots;
        } else {
            ++summary.data_slots;
        }
        switch (static_cast<urma::JettyHealthState>(row.state)) {
            case urma::JettyHealthState::RECOVERING:
                ++summary.recovering;
                break;
            case urma::JettyHealthState::RETIRED:
                ++summary.retired;
                break;
            default:
                ++summary.healthy;
                break;
        }
        if (row.bucket_index >= summary.by_ctx.size()) {
            continue;
        }
        auto &agg = is_ctrl ? summary.ctrl_by_ctx[row.bucket_index] : summary.by_ctx[row.bucket_index];
        ++agg.slot_count;
        agg.wr_posts_total += row.wr_posts;
        agg.wr_posts_max = std::max(agg.wr_posts_max, row.wr_posts);
        switch (static_cast<urma::JettyHealthState>(row.state)) {
            case urma::JettyHealthState::RECOVERING:
                ++agg.recovering;
                break;
            case urma::JettyHealthState::RETIRED:
                ++agg.retired;
                break;
            default:
                if (row.remote_count != 0) {
                    ++agg.active;
                    agg.remote_total += row.remote_count;
                    agg.remote_max = std::max(agg.remote_max, row.remote_count);
                }
                break;
        }
    }
    return summary;
}

void WriteSummaryHeader(std::ostream &output, const std::vector<urma::UrmaJettyPoolCtxInfo> &ctxs,
                        const JettyPoolSummary &summary)
{
    /* recv jetties produce no stat rows, so their totals are summed from the per-ctx snapshot;
     * healthy/recovering/retired count send slots only */
    size_t data_recv = 0;
    size_t ctrl_recv = 0;
    for (const auto &info : ctxs) {
        data_recv += info.recv_slots;
        ctrl_recv += info.ctrl_recv_slots;
    }
    output << "---- Jetty Pool (shared) ctx(" << ctxs.size() << ") data send(" << summary.data_slots
           << ") ctrl send(" << summary.ctrl_slots << ") data recv(" << data_recv << ") ctrl recv(" << ctrl_recv
           << ") | healthy(" << summary.healthy << ") recovering(" << summary.recovering << ") retired("
           << summary.retired << ") ----\n\n"
           << std::left;
}

void WriteAggregate(std::ostream &output, const JettyPoolCtxAggregate &agg)
{
    output << "slots(" << agg.slot_count << ") active(" << agg.active << ") recovering(" << agg.recovering
           << ") retired(" << agg.retired << ")";
    if (agg.active != 0) {
        output << " remote avg(" << agg.remote_total / agg.active << ") max(" << agg.remote_max << ")";
    }
    output << " wr-posts total(" << agg.wr_posts_total << ") max(" << agg.wr_posts_max << ")";
}

void WriteCtxAggregates(std::ostream &output, const std::vector<urma::UrmaJettyPoolCtxInfo> &ctxs,
                        const JettyPoolSummary &summary)
{
    for (const auto &info : ctxs) {
        if (info.bucket_index >= summary.by_ctx.size()) {
            continue;
        }
        output << "ctx(" << info.bucket_index << ") eid[" << info.eid_index << "] " << info.eid_text << " dev("
               << info.dev_name << ")";
        output << '\n'
               << "  data: ";
        WriteAggregate(output, summary.by_ctx[info.bucket_index]);
        output << '\n'
               << "  ctrl: ";
        WriteAggregate(output, summary.ctrl_by_ctx[info.bucket_index]);
        output << '\n';
    }
}

void WriteDetailTable(std::ostream &output, const std::vector<urma::UrmaJettyPoolCtxInfo> &ctxs,
                      const std::vector<urma::UrmaJettyPoolStatRow> &rows)
{
    output << std::setw(8) << "Ctx" << std::setw(10) << "EID Idx" << std::setw(14) << "Dev" << std::setw(8) << "Role"
           << std::setw(12) << "Jetty Id" << std::setw(14) << "State" << std::setw(16) << "Remote Conns"
           << "WR Posts\n";
    size_t shown = 0;
    for (const auto &row : rows) {
        if (!RowHasData(row)) {
            continue;
        }
        ++shown;
        const urma::UrmaJettyPoolCtxInfo *info = row.bucket_index < ctxs.size() ? &ctxs[row.bucket_index] : nullptr;
        output << std::setw(8) << row.bucket_index << std::setw(10) << (info != nullptr ? info->eid_index : 0)
               << std::setw(14) << (info != nullptr ? info->dev_name : std::string("unknown")) << std::setw(8)
               << RoleName(row.role) << std::setw(12) << row.jetty_id << std::setw(14) << StateName(row.state)
               << std::setw(16) << row.remote_count << row.wr_posts << '\n';
    }
    if (shown == 0) {
        output << "(no slot carries connections, all idle)\n";
    }
}

void CollectPoolStats(StatDataHeader &header)
{
    urma::UrmaPoolStats stats;
    if (!urma::UrmaBackend::Instance().GetPoolStats(stats)) {
        return;
    }
    const auto setField = [&header](StatPoolField field, uint64_t value) {
        header.pool[field] = value;
        header.pool_valid |= uint64_t{1} << field;
    };
    const auto &memory = stats.memory;
    if (memory.reserved_valid) {
        setField(STAT_POOL_RESERVED_BYTES, memory.reserved_bytes);
    }
    if (memory.mini_valid) {
        setField(STAT_POOL_MINI_TOTAL_BLOCKS, memory.mini_total_blocks);
        if (memory.mini_global_free_blocks <= memory.mini_total_blocks) {
            setField(STAT_POOL_MINI_GLOBAL_FREE_BLOCKS, memory.mini_global_free_blocks);
        }
    }
    if (memory.direct_valid) {
        setField(STAT_POOL_DIRECT_TOTAL_BYTES, memory.direct_total_bytes);
        setField(STAT_POOL_DIRECT_FREE_BYTES, memory.direct_free_bytes);
    }
    setField(STAT_POOL_MINI_FAILURES, stats.mini_failures);
    setField(STAT_POOL_DIRECT_FAILURES, stats.direct_failures);
    header.mini_block_size = stats.mini_block_size;
    header.mini_block_valid = stats.mini_block_size != 0;
}
} // namespace
#endif

bool CollectStat(CLIMessageBuffer &message)
{
#ifndef URMA_BACKEND_ENABLED
    (void)message;
    return false;
#else
    using ock::ubs::urma::UrmaSocket;

    try {
        StatDataHeader header;
        header.pid = static_cast<uint32_t>(getpid());
        std::string line, field;
        std::ifstream proc("/proc/self/stat");
        if (!std::getline(proc, line) || line.rfind(')') == std::string::npos) {
            return false;
        }
        std::istringstream fields(line.substr(line.rfind(')') + 1));
        for (int index = 3; index <= 22; ++index) {
            if (!(fields >> field)) {
                return false;
            }
        }
        header.process_start_ticks = std::stoull(field);
        std::vector<StatDataEntry> rows;
        ArraySet<Socket>::GetInstance().ForEach([&](int, Socket *sock) {
            if (sock->Type() != SocketProtocol::URMA) {
                return;
            }
            auto *urmaSocket = static_cast<UrmaSocket *>(sock);
            StatDataEntry row{};
            if (!urmaSocket->GetSocketStatInfo(row)) {
                return;
            }
            urmaSocket->GetStatistics().GetSocketStatCounters(&row);
            rows.push_back(row);
        });
        StatCounters::GetGlobalStatCounters(&header);
        CollectPoolStats(header);
        header.sample_time = time(nullptr);
        header.socket_num = static_cast<uint32_t>(rows.size());
        const size_t rowsSize = rows.size() * sizeof(StatDataEntry);
        /* Framed jetty pool text footer after the binary section (see StatPayloadValid);
         * collection failures or an oversized footer degrade to the footer-less legacy payload. */
        std::string jettyText;
        std::string footer;
        if (CollectJettyPoolStat(jettyText) == 0 && !jettyText.empty() && jettyText.size() <= STAT_FOOTER_MAX_SIZE) {
            StatFooterHeader envelope;
            memcpy(envelope.magic, STAT_FOOTER_MAGIC, sizeof(envelope.magic));
            envelope.length = static_cast<uint32_t>(jettyText.size());
            footer.reserve(STAT_FOOTER_HEADER_SIZE + jettyText.size());
            footer.append(static_cast<const char *>(static_cast<const void *>(&envelope)), sizeof(envelope));
            footer.append(jettyText);
        }
        const size_t footerSize = footer.size();
        const auto totalSize = static_cast<uint32_t>(sizeof(header) + rowsSize + footerSize);
        if (!message.AllocateIfNeed(totalSize)) {
            return false;
        }
        auto *data = static_cast<uint8_t *>(message.Data());
        memcpy(data, &header, sizeof(header));
        if (!rows.empty()) {
            memcpy(data + sizeof(header), rows.data(), rowsSize);
        }
        if (footerSize != 0) {
            memcpy(data + sizeof(header) + rowsSize, footer.data(), footerSize);
        }
        return message.SetDataLen(totalSize);
    } catch (...) {
        return false;
    }
#endif
}

int CollectIobuf(std::string &text)
{
#ifndef URMA_BACKEND_ENABLED
    (void)text;
    return EOPNOTSUPP;
#else
    try {
        shrink_allocator::FixedPoolDumpData dump;
        const int error = urma::UrmaBackend::Instance().CollectIobufDump(dump);
        if (error != 0) {
            return error;
        }

        std::ostringstream output;
        shrink_allocator::DfxFormatDumpData(dump, output);
        if (!output) {
            return EIO;
        }
        text = output.str();
        return text.empty() ? EIO : 0;
    } catch (...) {
        return EIO;
    }
#endif
}

int CollectJettyPoolStat(std::string &text)
{
#ifndef URMA_BACKEND_ENABLED
    (void)text;
    return EOPNOTSUPP;
#else
    try {
        std::vector<urma::UrmaJettyPoolCtxInfo> ctxs;
        std::vector<urma::UrmaJettyPoolStatRow> rows;
        if (!urma::UrmaBackend::Instance().GetJettyPoolStat(ctxs, rows)) {
            return EBUSY; /* backend busy or not initialized, the caller omits the footer */
        }
        if (rows.empty()) {
            text = "Jetty Pool: dedicated mode, per-connection jetty\n";
            return 0;
        }

        FillRemoteCounts(rows);
        const auto summary = SummarizeRows(ctxs.size(), rows);

        std::ostringstream output;
        WriteSummaryHeader(output, ctxs, summary);
        WriteCtxAggregates(output, ctxs, summary);
        output << '\n';
        WriteDetailTable(output, ctxs, rows);

        text = output.str();
        return 0;
    } catch (...) {
        return EIO;
    }
#endif
}

} // namespace ubs
} // namespace ock

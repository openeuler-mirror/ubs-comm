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

#ifdef URMA_DLOPEN_BACKEND_ENABLED
#include <unistd.h>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#include "core/urma/urma_backend.h"
#include "core/urma/urma_socket.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "stat_counters.h"
#include "stat_data.h"
#endif

namespace ock {
namespace ubs {

#ifdef URMA_DLOPEN_BACKEND_ENABLED
namespace {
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
#ifndef URMA_DLOPEN_BACKEND_ENABLED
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
            if (sock->Type() != SocketType::SOCK_TYPE_URMA) {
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
        const auto totalSize = static_cast<uint32_t>(sizeof(header) + rowsSize);
        if (!message.AllocateIfNeed(totalSize)) {
            return false;
        }
        auto *data = static_cast<uint8_t *>(message.Data());
        memcpy(data, &header, sizeof(header));
        if (!rows.empty()) {
            memcpy(data + sizeof(header), rows.data(), rowsSize);
        }
        return message.SetDataLen(totalSize);
    } catch (...) {
        return false;
    }
#endif
}

int CollectIobuf(std::string &text)
{
#ifndef URMA_DLOPEN_BACKEND_ENABLED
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

} // namespace ubs
} // namespace ock

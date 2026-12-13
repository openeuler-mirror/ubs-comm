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

#ifndef UBS_COMM_STAT_COUNTERS_H
#define UBS_COMM_STAT_COUNTERS_H

#include <atomic>
#include <cstdint>
#include <mutex>

#include "common/ubsocket_defines.h"

namespace ock {
namespace ubs {

struct StatDataEntry;
struct StatDataHeader;

class StatCounters {
public:
    enum StatsType {
        RX_PACKET_COUNT,
        TX_PACKET_COUNT,
        RX_BYTE_COUNT,
        TX_BYTE_COUNT,

        LARGE_TX_COUNT,
        LARGE_RX_COUNT,
        STAT_TYPE_COUNT
    };

    ~StatCounters()
    {
        DecreaseConnectionCount();
    }

    void DecreaseConnectionCount() noexcept
    {
        connection_closed_ = true;
        if (!connection_registered_) {
            return;
        }
        connection_registered_ = false;
        TOTAL_CONNECTIONS_COUNT.fetch_sub(1, std::memory_order_relaxed);
        if (is_client_) {
            ACTIVE_CONNECTIONS_COUNT.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    // The socket serializes registration and reads of the connection state.
    bool CountConnection(bool isClient) noexcept
    {
        if (connection_registered_ || connection_closed_) {
            return false;
        }
        is_client_ = isClient;
        connection_registered_ = true;
        TOTAL_CONNECTIONS_COUNT.fetch_add(1, std::memory_order_relaxed);
        if (is_client_) {
            ACTIVE_CONNECTIONS_COUNT.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    bool IsConnectionRegistered() const noexcept
    {
        return connection_registered_;
    }

    bool IsClient() const noexcept
    {
        return is_client_;
    }

    static uint64_t GetConnCount()
    {
        return TOTAL_CONNECTIONS_COUNT.load(std::memory_order_relaxed);
    }

    static uint64_t GetActiveConnCount()
    {
        return ACTIVE_CONNECTIONS_COUNT.load(std::memory_order_relaxed);
    }

    static uint64_t GetReTxCount()
    {
        return TX_RETRY_COUNT.load(std::memory_order_relaxed);
    }

    static void UpdateReTxCount();

    // data plane interface, caller ensure input validation
    ALWAYS_INLINE void UpdateStats(StatsType type, uint64_t value)
    {
        if (LIKELY(type <= TX_BYTE_COUNT)) {
            TOTAL_TRAFFIC_COUNTERS[type].fetch_add(value, std::memory_order_relaxed);
        }
        counters_[type].fetch_add(value, std::memory_order_relaxed);
    }

    void GetSocketStatCounters(StatDataEntry *data);
    static void GetGlobalStatCounters(StatDataHeader *data);

    static std::atomic<uint64_t> TOTAL_CONNECTIONS_COUNT;
    static std::atomic<uint64_t> ACTIVE_CONNECTIONS_COUNT;
    static std::atomic<uint64_t> TX_RETRY_COUNT;
    static std::mutex URMA_PERF_MUTEX;

private:
    // Process-lifetime packet/byte totals include sockets that have already been removed.
    static std::atomic<uint64_t> TOTAL_TRAFFIC_COUNTERS[STAT_TYPE_COUNT];

    bool connection_registered_{false};
    bool connection_closed_{false}; // Prevent late registration after local close.
    bool is_client_{false};
    std::atomic<uint64_t> counters_[STAT_TYPE_COUNT]{};
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_STAT_COUNTERS_H

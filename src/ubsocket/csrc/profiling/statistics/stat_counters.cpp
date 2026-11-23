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

#include "stat_counters.h"

#include <cstring>
#include <exception>
#include <string>

#include "stat_data.h"

#ifdef URMA_DLOPEN_BACKEND_ENABLED
#include "common/ubsocket_logger.h"
#include "under_api/urma/dl_urma_api.h"
#endif

namespace ock {
namespace ubs {

#ifdef URMA_DLOPEN_BACKEND_ENABLED
/* TryGetRetryCount: pure text parsing, no backend dependency.
 * URMA (urma_get_perf_info) returns perf info text containing "retry_count: N",
 * this helper parses it. */
namespace {
constexpr const char *PREFIX = "retry_count: ";

constexpr int MAX_DIGIT_LENGTH = 20;

bool TryGetRetryCount(const char *perfBuf, size_t bufLen, uint64_t &retryCount)
{
    if (bufLen == 0) {
        return false;
    }
    const char *ptr = static_cast<const char *>(memmem(perfBuf, bufLen, PREFIX, strlen(PREFIX)));
    if (ptr == nullptr) {
        return false;
    }
    ptr += strlen(PREFIX);
    const size_t remaining = bufLen - (ptr - perfBuf);
    const void *found = memchr(ptr, '\n', remaining);
    if (found == nullptr) {
        UBS_VLOG_ERR("Failed to parse retry_count caused by no data to process\n");
        return false;
    }
    const char *newlinePtr = static_cast<const char *>(found);
    size_t digitLen = static_cast<size_t>(newlinePtr - ptr);
    if (digitLen == 0 || digitLen > MAX_DIGIT_LENGTH) {
        return false;
    }
    const std::string numStr(ptr, digitLen);
    try {
        size_t processedCharCount = 0;
        retryCount = std::stoull(numStr, &processedCharCount);

        return processedCharCount > 0;
    } catch (const std::exception &e) {
        UBS_VLOG_ERR("Failed to parse retry_count: %s\n", e.what());
        return false;
    }
}
} // namespace
#endif

std::atomic<uint64_t> StatCounters::TOTAL_CONNECTIONS_COUNT{0};
std::atomic<uint64_t> StatCounters::ACTIVE_CONNECTIONS_COUNT{0};
std::atomic<uint64_t> StatCounters::TX_RETRY_COUNT{0};
std::atomic<uint64_t> StatCounters::TOTAL_TRAFFIC_COUNTERS[STAT_TYPE_COUNT]{};
std::mutex StatCounters::URMA_PERF_MUTEX;

void StatCounters::UpdateReTxCount()
{
#ifdef URMA_DLOPEN_BACKEND_ENABLED
    if (!UrmaApi::IsLoaded()) {
        return;
    }

    std::lock_guard<std::mutex> lock(URMA_PERF_MUTEX);

    char perfBuf[4096] = {};
    uint32_t perfLen = sizeof(perfBuf);
    auto ret = UrmaApi::urma_get_perf_info(perfBuf, &perfLen);
    if (ret == URMA_SUCCESS && perfLen <= sizeof(perfBuf)) {
        uint64_t retryCount = 0;
        if (TryGetRetryCount(perfBuf, perfLen, retryCount)) {
            TX_RETRY_COUNT.store(retryCount);
        }
    }
#endif
}

void StatCounters::GetGlobalStatCounters(StatDataHeader *data)
{
    data->total_conn = GetConnCount();
    data->active_conn = GetActiveConnCount();
    data->re_tx_count = GetReTxCount();
    data->send_packets = TOTAL_TRAFFIC_COUNTERS[TX_PACKET_COUNT].load(std::memory_order_relaxed);
    data->recv_packets = TOTAL_TRAFFIC_COUNTERS[RX_PACKET_COUNT].load(std::memory_order_relaxed);
    data->send_bytes = TOTAL_TRAFFIC_COUNTERS[TX_BYTE_COUNT].load(std::memory_order_relaxed);
    data->recv_bytes = TOTAL_TRAFFIC_COUNTERS[RX_BYTE_COUNT].load(std::memory_order_relaxed);
}

void StatCounters::GetSocketStatCounters(StatDataEntry *data)
{
    data->send_packets = counters_[TX_PACKET_COUNT].load(std::memory_order_relaxed);
    data->recv_packets = counters_[RX_PACKET_COUNT].load(std::memory_order_relaxed);
    data->send_bytes = counters_[TX_BYTE_COUNT].load(std::memory_order_relaxed);
    data->recv_bytes = counters_[RX_BYTE_COUNT].load(std::memory_order_relaxed);
    data->large_tx = counters_[LARGE_TX_COUNT].load(std::memory_order_relaxed);
    data->large_rx = counters_[LARGE_RX_COUNT].load(std::memory_order_relaxed);
}

} // namespace ubs
} // namespace ock

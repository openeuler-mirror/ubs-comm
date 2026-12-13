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
#ifndef UBS_COMM_URMA_FC_TX_CREDIT_STATS_H
#define UBS_COMM_URMA_FC_TX_CREDIT_STATS_H

#include <atomic>
#include <cstdint>

namespace ock {
namespace ubs {
namespace urma {

/*
 * Event counters of the TX credit gate, one type for both its hot path and its KPI block.
 * Observation only: a lost sample under a benign race is acceptable and never gates behaviour.
 * The KPI block is maintained only while UBS_FC_STAT_ENABLE is on (the call sites gate it); the
 * event counters are always on.
 */
struct UrmaFcTxCreditStats {
    /* Event counters (always on). */
    std::atomic<uint64_t> denyCount{0};         /* batches denied by the pool */
    std::atomic<uint64_t> parkCount{0};         /* park attempts */
    std::atomic<uint64_t> wakeCount{0};         /* notifications delivered */
    std::atomic<uint64_t> wakeLostRaceCount{0}; /* woken, lost the freed bytes, parked again */
    std::atomic<uint64_t> wakeDroppedCount{0};  /* woken, notification failed (never retried) */

    /* Park KPIs (stat-gated). */
    std::atomic<uint64_t> repeatParkCount{0}; /* re-park without a usable wake in between */
    std::atomic<uint64_t> maxParkDurationNs{0};
    std::atomic<uint64_t> totalParkDurationNs{0};

    /* Admission KPIs (stat-gated). The last two sit on their own cache line: a saturated
     * deployment would otherwise ping-pong the counters line on every short release. */
    std::atomic<uint64_t> oversizeGrantCount{0};
    alignas(64) std::atomic<uint64_t> gateSkipCount{0}; /* releases skipped by the demand lower bound */
    std::atomic<uint64_t> matchMissCount{0};            /* releases that scanned the queue but woke nobody */

    /* Shard KPIs (stat-gated). */
    std::atomic<uint64_t> borrowCount{0};
    std::atomic<uint64_t> foldBackCount{0};
    std::atomic<uint64_t> reclaimCount{0};
    std::atomic<uint64_t> releaseFoldCount{0};

    void Reset() noexcept
    {
        denyCount.store(0, std::memory_order_relaxed);
        parkCount.store(0, std::memory_order_relaxed);
        wakeCount.store(0, std::memory_order_relaxed);
        wakeLostRaceCount.store(0, std::memory_order_relaxed);
        wakeDroppedCount.store(0, std::memory_order_relaxed);
        repeatParkCount.store(0, std::memory_order_relaxed);
        maxParkDurationNs.store(0, std::memory_order_relaxed);
        totalParkDurationNs.store(0, std::memory_order_relaxed);
        oversizeGrantCount.store(0, std::memory_order_relaxed);
        gateSkipCount.store(0, std::memory_order_relaxed);
        matchMissCount.store(0, std::memory_order_relaxed);
        borrowCount.store(0, std::memory_order_relaxed);
        foldBackCount.store(0, std::memory_order_relaxed);
        reclaimCount.store(0, std::memory_order_relaxed);
        releaseFoldCount.store(0, std::memory_order_relaxed);
    }
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_CREDIT_STATS_H

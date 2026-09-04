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

/* Per-packet RX delivery trace (four-point-trace byte-offset bridge).
 *
 * At ubs_poll delivery time each delivered segment is stamped with the
 * connection-level cumulative delivered-bytes cursor and flushed, keyed by
 * (fd, sn), to a per-process TSV log. The offline tool aligns these records
 * with brpc's rpc_trace log (which carries the same byte cursor per cid) so a
 * cid can be mapped onto the ubsocket SN(s) that carried it, enabling
 * per-packet latency attribution inside ubsocket.
 *
 * Record: fd | sn | byte_cursor | ts_ns  (delivery timestamp).
 *
 * Gated by env UBS_PKT_TRACE_ENABLE (default off); zero data-plane cost when
 * off. */

#ifndef UBS_COMM_UBS_PKT_TRACE_H
#define UBS_COMM_UBS_PKT_TRACE_H

#include <stdint.h>
#include <time.h>

namespace ock {
namespace ubs {

/* One flushed record: a single delivered segment's delivery stamp. */
struct UbsPktTraceRecord {
    int32_t fd;
    uint32_t sn;          /* connection-level SN (imm.user_data) */
    uint64_t byte_cursor; /* connection-level cumulative delivered bytes,
                             inclusive of this segment */
    uint64_t ts_ns;       /* delivery timestamp (CLOCK_MONOTONIC ns) */
};

/* Timestamp for trace records. Always CLOCK_MONOTONIC -- the same domain as
 * brpc's butil::cpuwide_time_ns() behind the four-point T2/T3 timestamps, so
 * cross-source deltas (T3 - seg.ts) in the offline join are valid. Do NOT
 * use ubsocket_get_timeNs_compile() here: under ENABLE_CPU_MONOTONIC on
 * aarch64 it reads raw cntvct_el0 whose zero point differs from
 * CLOCK_MONOTONIC, silently skewing those deltas. */
static inline uint64_t UbsPktTraceNowNs()
{
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return (uint64_t)tp.tv_sec * 1000000000ULL + (uint64_t)tp.tv_nsec;
}

/* Read the enable flag (cached at first call; env UBS_PKT_TRACE_ENABLE). */
bool UbsPktTraceEnabled();

/* Record one delivered segment. Lock-free (per-thread ring); no-op when off. */
void UbsPktTrace(int32_t fd, uint32_t sn, uint64_t byte_cursor, uint64_t ts_ns);

/* Lifecycle, wired into ubsocket_init/ubsocket_uninit. */
void UbsPktTraceStart();
void UbsPktTraceStop();

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBS_PKT_TRACE_H

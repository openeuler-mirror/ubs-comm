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
#ifndef UBS_COMM_UBSOCKET_TRACE_H
#define UBS_COMM_UBSOCKET_TRACE_H

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <thread>
#include <chrono>
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_global_setting.h"
#include "include/ubsocket_def.h"
#include "profiling/ubsocket_prof.h"

namespace ock {
namespace ubs {

class Socket;

enum TracePath : uint8_t {
    PATH_UB_TX_ASYNC = 0,
    PATH_UB_TX       = 1,
    PATH_UB_RX       = 2,
    PATH_BRPC_PROC   = 3,
    PATH_COUNT,
};

enum PathUBTxAsyncPoint : uint16_t {
    TX_ASYNC_UMQ_POLL_BEGIN = 0,
    TX_ASYNC_UMQ_POLL,
    TX_ASYNC_PROCESS_CQE,
    TX_ASYNC_BUF_FREE,
    TX_ASYNC_POINT_COUNT,
};

enum PathUBTxPoint : uint16_t {
    BRPC_TX_SERIALIZE = 0,
    BRPC_TX_SOCKET_WRITE,
    TX_POST_ENTRY,
    TX_POST_ROUTE,
    TX_POST_UMQ_POST,
    TX_POST_EXIT,
    BRPC_TX_POINT_COUNT,
};

enum PathUBRxPoint : uint16_t {
    RX_EPOLL_RUN_PROCESS_EVENT = 0,
    RX_EPOLL_RUN_QUANTUM,
    BRPC_RX_EPOLL,
    BRPC_RX_MSG_ENTRY,
    RX_POLL_ENTRY,
    RX_POLL_GET_AND_POP,
    RX_POLL_DELIVER_SEG,
    BRPC_RX_ADOPT,
    BRPC_RX_DISPATCH,
    BRPC_RX_POINT_COUNT,
};

enum PathBrpcProcPoint : uint16_t {
    BRPC_PROC_SND_REQ = 0,
    BRPC_PROC_RCV_REQ,
    BRPC_PROC_SND_RESP,
    BRPC_PROC_RCV_RESP,
    BRPC_PROC_POINT_COUNT,
};

constexpr uint16_t MAX_POINT_COUNT = 9;  // BRPC_RX and BRPC_TX have 9, BRPC_PROC has 4
template <uint16_t N>
struct PointData {
    uint64_t ts[N];
    uint32_t count[N];
    std::atomic<uint64_t> point_bitmap[(N + 63) / 64];

    void ResetBitmap() noexcept
    {
        for (uint16_t i = 0; i < (N + 63) / 64; i++) {
            point_bitmap[i].store(0, std::memory_order_relaxed);
        }
        for (uint16_t i = 0; i < N; i++) {
            ts[i] = 0;
            count[i] = 0;
        }
    }

    void RecordPoint(uint16_t idx, uint64_t t, uint32_t cnt) noexcept
    {
        if (idx >= N) {
            return;
        }
        ts[idx] = t;
        count[idx] = cnt;
        point_bitmap[idx / 64].fetch_or(1ULL << (idx % 64), std::memory_order_relaxed);
    }

    bool HasPoint(uint16_t idx) const noexcept
    {
        if (idx >= N) {
            return false;
        }
        return (point_bitmap[idx / 64].load(std::memory_order_acquire) & (1ULL << (idx % 64))) != 0;
    }
};

struct TraceSlot {
    static constexpr uint8_t STATE_IDLE = 0;
    static constexpr uint8_t STATE_DONE = 1;

    std::atomic<uint8_t> state{0};
    uint8_t path{0};
    int32_t fd{-1};
    uint64_t trace_id{0};

    union {
        PointData<TX_ASYNC_POINT_COUNT>      tx_post_async;
        PointData<BRPC_TX_POINT_COUNT>         brpc_tx;
        PointData<BRPC_RX_POINT_COUNT>         brpc_rx;
        PointData<BRPC_PROC_POINT_COUNT>    brpc_proc;
    } points;

    void Reset() noexcept;
    void FillPoint(uint8_t p, uint16_t idx, uint64_t t, uint32_t cnt) noexcept;
};

class GlobalTracePool {
public:
    static GlobalTracePool &Instance();

    // Allocate slot, fill from thread_local points, mark DONE — all in one call.
    int16_t AllocAndFillSlot(uint64_t traceId, int fd, uint8_t path) noexcept;

    // Sequential drain: walk [drain_index, write_index), output DONE slots.
    void DrainAll(uint64_t now) noexcept;

    bool LazyInit() noexcept;
    void DestroyPool() noexcept;
    bool IsReady() const noexcept { return slots_ != nullptr; }

private:
    GlobalTracePool() = default;
    ~GlobalTracePool() { DestroyPool(); }

    TraceSlot *slots_{nullptr};
    uint32_t num_slots_{0};
    std::atomic<uint32_t> write_index_{0};
    std::atomic<uint32_t> drain_index_{0};
};

class SplitTraceDrainThread {
public:
    static SplitTraceDrainThread &Instance();
    ~SplitTraceDrainThread();
    void Start();
    void Stop();
    static void EnsureSplitTraceDir() noexcept;
    static const char *PointName(uint8_t path, uint16_t idx) noexcept;
    static int FormatSlot(char *buf, int bufsize, const TraceSlot &slot) noexcept;

private:
    void Run();
    void DrainAll();

    std::thread thread_;
    std::atomic<bool> running_{false};
    uint64_t drain_count_{0};
};

// ===== Thread-local trace points =====
// Pattern: STRACE_POINT × N → STRACE_END
// STRACE_POINT:      record current timestamp internally (most call sites)
// STRACE_POINT_TIMER: record a pre-captured timestamp (e.g. epoll_ts)
// STRACE_END:    sample decision, allocate slot, fill all points, mark DONE

// API
void SplitTraceRecordPoint(uint8_t path, uint16_t pointIdx, uint64_t ts);
void SplitTraceEnd(int fd, uint64_t trace_id, uint8_t path);
void SplitTraceReset(uint8_t path);

// Always CLOCK_MONOTONIC — same domain as brpc's butil::cpuwide_time_ns(),
// so cross-source deltas in the offline visualizer are valid. Do NOT use
// ubsocket_get_timeNs(): under ENABLE_CPU_MONOTONIC on aarch64 it reads
// raw cntvct_el0 whose zero point differs from CLOCK_MONOTONIC.
static inline uint64_t SplitTraceNowNs()
{
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return (uint64_t)tp.tv_sec * 1000000000ULL + (uint64_t)tp.tv_nsec;
}

#define STRACE_POINT(path, idx) \
    do { if (::ock::ubs::GlobalSetting::UBS_SPLIT_TRACE_ENABLED) { \
        ::ock::ubs::SplitTraceRecordPoint(path, idx, ::ock::ubs::SplitTraceNowNs()); \
    } } while (0)

#define STRACE_POINT_TIMER(path, idx, ts) \
    do { if (::ock::ubs::GlobalSetting::UBS_SPLIT_TRACE_ENABLED) { \
        ::ock::ubs::SplitTraceRecordPoint(path, idx, ts); \
    } } while (0)

#define STRACE_END(fd, trace_id, path) \
    do { if (::ock::ubs::GlobalSetting::UBS_SPLIT_TRACE_ENABLED) { \
        ::ock::ubs::SplitTraceEnd(fd, trace_id, path); \
    } } while (0)

#define STRACE_RESET(path) \
    do { if (::ock::ubs::GlobalSetting::UBS_SPLIT_TRACE_ENABLED) { \
        ::ock::ubs::SplitTraceReset(path); \
    } } while (0)

struct SplitTraceInfo;
class TraceRegistry {
public:
    static Result RegisterTlsOps(u_external_tls_ops_t *ops);

public:
    static u_external_tls_ops_t   TLS_OPS;
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_TRACE_H

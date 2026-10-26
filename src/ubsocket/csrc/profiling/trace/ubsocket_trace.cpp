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
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <ctime>
#include <cstdio>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "common/ubsocket_global_setting.h"
#include "core/ubsocket_core_types.h"
#include "core/umq/umq_data_plane.h"
#include "core/umq/umq_socket.h"
#include "profiling/ubsocket_prof.h"
#include "ubsocket_trace.h"

namespace ock {
namespace ubs {

u_external_tls_ops_t TraceRegistry::TLS_OPS;

Result TraceRegistry::RegisterTlsOps(u_external_tls_ops_t *ops)
{
    if (!ops) {
        return UBS_INVALID_PARAM;
    }
    TLS_OPS = *ops;
    return 0;
}

static thread_local uint64_t t_pts[PATH_COUNT][MAX_POINT_COUNT] = {{0}};
static thread_local uint32_t t_count[PATH_COUNT][MAX_POINT_COUNT] = {{0}};

/* Indirect accessors: use external (bthread-local) ops when registered,
 * otherwise fall back to thread_local. This survives bthread M:N migration
 * across pthreads when brpc registers bthread-aware TLS ops. */
static inline uint64_t* get_trace_pts()
{
    if (TraceRegistry::TLS_OPS.get_trace_pts != nullptr) {
        return TraceRegistry::TLS_OPS.get_trace_pts();
    }
    return &t_pts[0][0];
}

static inline uint32_t* get_trace_count()
{
    if (TraceRegistry::TLS_OPS.get_trace_count != nullptr) {
        return TraceRegistry::TLS_OPS.get_trace_count();
    }
    return &t_count[0][0];
}

} // namespace ubs
} // namespace ock

extern "C" {

int ubs_pop_rx_timestamps(int fd, uint64_t *process_ts, uint64_t *notify_ts)
{
    if (!ock::ubs::GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        return -1;
    }

    /* 先按 fd 取 ArraySet 的 Ref，保证 UmqSocket 在快照期间不被析构；再用持锁
     * 快照替代裸 Live()->owner 解引用。原实现既没有 socket 生命周期保护，也与
     * ReleaseDataPlane/ReinitTxOps 的条目析构无同步（与 statistics.cpp 同族 UAF）。 */
    auto sock = ock::ubs::ArraySet<ock::ubs::Socket>::GetInstance().GetItem(fd);
    auto *umqSock = dynamic_cast<ock::ubs::umq::UmqSocket *>(sock.Get());
    if (umqSock == nullptr) {
        return -1;
    }

    uint64_t processTs = 0;
    uint64_t notifyTs = 0;
    if (!umqSock->SnapshotRxTimestamps(processTs, notifyTs)) {
        return -1;
    }

    if (process_ts != nullptr) {
        *process_ts = processTs;
    }
    if (notify_ts != nullptr) {
        *notify_ts = notifyTs;
    }
    return 0;
}

} // extern "C"

namespace ock {
namespace ubs {

void TraceSlot::Reset() noexcept
{
    state.store(0, std::memory_order_relaxed);
    path = 0;
    fd = -1;
    trace_id = 0;
    points.brpc_tx.ResetBitmap();
}

void TraceSlot::FillPoint(uint8_t p, uint16_t idx, uint64_t t, uint32_t cnt) noexcept
{
    switch (p) {
        case PATH_UB_TX_ASYNC: points.tx_post_async.RecordPoint(idx, t, cnt); break;
        case PATH_UB_TX:       points.brpc_tx.RecordPoint(idx, t, cnt);       break;
        case PATH_UB_RX:       points.brpc_rx.RecordPoint(idx, t, cnt);       break;
        case PATH_BRPC_PROC:  points.brpc_proc.RecordPoint(idx, t, cnt);  break;
        default: break;
    }
}

// ===== GlobalTracePool =====
GlobalTracePool &GlobalTracePool::Instance()
{
    static GlobalTracePool instance;
    return instance;
}

bool GlobalTracePool::LazyInit() noexcept
{
    if (slots_ != nullptr) {
        return true;
    }
    /* Dynamic slot count: 1024*1000 / sample_rate.
     * sample_rate=1 → 1024000 slots (~140MB)
     * sample_rate=100 → 10240 slots (~1.4MB)
     * sample_rate=1000 → 1024 slots (~140KB) */
    uint32_t rate = GlobalSetting::UBS_SPLIT_TRACE_SAMPLE_RATE;
    if (rate == 0) {
        rate = 1;
    }
    num_slots_ = 1024 * 1000 / rate;
    if (num_slots_ < 1024) {
        num_slots_ = 1024;  /* minimum */
    }
    slots_ = new (std::nothrow) TraceSlot[num_slots_];
    if (slots_ == nullptr) {
        num_slots_ = 0;
        return false;
    }
    for (uint32_t i = 0; i < num_slots_; i++) {
        slots_[i].Reset();
    }
    write_index_.store(0, std::memory_order_relaxed);
    drain_index_.store(0, std::memory_order_relaxed);
    return true;
}

void GlobalTracePool::DestroyPool() noexcept
{
    delete[] slots_;
    slots_ = nullptr;
    num_slots_ = 0;
}

int16_t GlobalTracePool::AllocAndFillSlot(uint64_t traceId, int fd, uint8_t path) noexcept
{
    if (slots_ == nullptr) {
        return -1;
    }
    uint32_t wi = write_index_.load(std::memory_order_relaxed);
    uint32_t idx;
    while (true) {
        idx = wi % num_slots_;
        if (write_index_.compare_exchange_weak(wi, wi + 1, std::memory_order_acq_rel)) {
            break;
        }
    }
    auto &slot = slots_[idx];
    uint8_t expected = TraceSlot::STATE_IDLE;
    if (!slot.state.compare_exchange_strong(expected, TraceSlot::STATE_DONE,
                                             std::memory_order_acq_rel)) {
        static std::atomic<uint64_t> drop_count{0};
        uint64_t dc = drop_count.fetch_add(1, std::memory_order_relaxed);
        if (dc < 10) {
            UBS_VLOG_WARN("SplitTrace: ring full, dropping trace_id=0x%lx path=%u fd=%d (drop_count=%lu)",
                          traceId, path, fd, dc + 1);
        }
        return -1;  // ring full
    }
    slot.path = path;
    slot.fd = fd;
    slot.trace_id = traceId;

    // Fill all points from thread_local in one batch.
    if (path >= PATH_COUNT) {
        return static_cast<int16_t>(idx);
    }

    switch (path) {
        case PATH_UB_TX_ASYNC: slot.points.tx_post_async.ResetBitmap(); break;
        case PATH_UB_TX:       slot.points.brpc_tx.ResetBitmap();       break;
        case PATH_UB_RX:       slot.points.brpc_rx.ResetBitmap();       break;
        case PATH_BRPC_PROC:  slot.points.brpc_proc.ResetBitmap();  break;
        default: break;
    }

    uint64_t *pts = get_trace_pts() + path * MAX_POINT_COUNT;
    uint32_t *cnt = get_trace_count() + path * MAX_POINT_COUNT;
    for (uint16_t i = 0; i < MAX_POINT_COUNT; i++) {
        if (pts[i] != 0) {
            slot.FillPoint(path, i, pts[i], cnt[i]);
        }
    }
    return static_cast<int16_t>(idx);
}

void GlobalTracePool::DrainAll(uint64_t now) noexcept
{
    if (slots_ == nullptr) {
        return;
    }
    static thread_local char batch_buf[256 * 1024];
    int batch_pos = 0;
    int batch_count = 0;

    uint32_t drain = drain_index_.load(std::memory_order_relaxed);
    uint32_t write = write_index_.load(std::memory_order_acquire);

    while (drain != write) {
        uint32_t idx = drain % num_slots_;
        uint8_t s = slots_[idx].state.load(std::memory_order_acquire);

        if (s == TraceSlot::STATE_IDLE) {
            drain++;
            continue;
        }

        // STATE_DONE: output and reset.
        if (batch_pos < static_cast<int>(sizeof(batch_buf)) - 2048) {
            int n = SplitTraceDrainThread::FormatSlot(batch_buf + batch_pos,
                                                       sizeof(batch_buf) - batch_pos,
                                                       slots_[idx]);
            batch_pos += n;
            batch_count++;
        }
        slots_[idx].Reset();
        drain++;
    }

    drain_index_.store(drain, std::memory_order_release);

    if (batch_count > 0) {
        UBS_SLOG_INFO(std::string(batch_buf, static_cast<size_t>(batch_pos)));
    }
}

// ===== Trace API: POINT × N → END =====

static inline bool should_sample(uint64_t trace_id)
{
    if (!GlobalSetting::UBS_SPLIT_TRACE_ENABLED || trace_id == 0) {
        return false;
    }
    uint32_t rate = GlobalSetting::UBS_SPLIT_TRACE_SAMPLE_RATE;
    if (rate == 0) {
        rate = 100;
    }
    return (trace_id % rate == 0);
}

void SplitTraceRecordPoint(uint8_t path, uint16_t pointIdx, uint64_t ts)
{
    if (path < PATH_COUNT && pointIdx < MAX_POINT_COUNT) {
        get_trace_pts()[path * MAX_POINT_COUNT + pointIdx] = ts;
        get_trace_count()[path * MAX_POINT_COUNT + pointIdx]++;
    }
}

void SplitTraceEnd(int fd, uint64_t trace_id, uint8_t path)
{
    if (!should_sample(trace_id)) {
        return;
    }
    GlobalTracePool::Instance().AllocAndFillSlot(trace_id, fd, path);
}

void SplitTraceReset(uint8_t path)
{
    if (path < PATH_COUNT) {
        uint64_t *pts = get_trace_pts() + path * MAX_POINT_COUNT;
        uint32_t *cnt = get_trace_count() + path * MAX_POINT_COUNT;
        for (uint16_t i = 0; i < MAX_POINT_COUNT; i++) {
            pts[i] = 0;
            cnt[i] = 0;
        }
    }
}

// ===== Point names =====

static const char *TX_ASYNC_POINT_NAMES[TX_ASYNC_POINT_COUNT] = {
    "TX_ASYNC_UMQ_POLL_BEGIN", "TX_ASYNC_UMQ_POLL",
    "TX_ASYNC_PROCESS_CQE", "TX_ASYNC_BUF_FREE"
};

static const char *BRPC_TX_POINT_NAMES[BRPC_TX_POINT_COUNT] = {
    "BRPC_TX_SERIALIZE", "BRPC_TX_SOCKET_WRITE",
    "TX_POST_ENTRY", "TX_POST_ROUTE", "TX_POST_UMQ_POST", "TX_POST_EXIT",
};

static const char *BRPC_RX_POINT_NAMES[BRPC_RX_POINT_COUNT] = {
    "RX_EPOLL_RUN_PROCESS_EVENT", "RX_EPOLL_RUN_QUANTUM", "BRPC_RX_EPOLL", "BRPC_RX_MSG_ENTRY",
    "RX_POLL_ENTRY", "RX_POLL_GET_AND_POP", "RX_POLL_DELIVER_SEG",
    "BRPC_RX_ADOPT", "BRPC_RX_DISPATCH",
};

static const char *BRPC_PROC_POINT_NAMES[BRPC_PROC_POINT_COUNT] = {
    "BRPC_PROC_SND_REQ", "BRPC_PROC_RCV_REQ", "BRPC_PROC_SND_RESP", "BRPC_PROC_RCV_RESP"
};

static const char *PATH_NAMES[PATH_COUNT] = {
    "PATH_UB_TX_ASYNC", "PATH_UB_TX", "PATH_UB_RX", "PATH_BRPC_PROC"
};

const char *SplitTraceDrainThread::PointName(uint8_t path, uint16_t idx) noexcept
{
    switch (path) {
        case PATH_UB_TX_ASYNC: return (idx < TX_ASYNC_POINT_COUNT) ? TX_ASYNC_POINT_NAMES[idx] : "UNKNOWN";
        case PATH_UB_TX:       return (idx < BRPC_TX_POINT_COUNT) ? BRPC_TX_POINT_NAMES[idx] : "UNKNOWN";
        case PATH_UB_RX:       return (idx < BRPC_RX_POINT_COUNT) ? BRPC_RX_POINT_NAMES[idx] : "UNKNOWN";
        case PATH_BRPC_PROC:  return (idx < BRPC_PROC_POINT_COUNT) ? BRPC_PROC_POINT_NAMES[idx] : "UNKNOWN";
        default: return "UNKNOWN";
    }
}

// ===== Drain thread =====

SplitTraceDrainThread &SplitTraceDrainThread::Instance()
{
    static SplitTraceDrainThread instance;
    return instance;
}

SplitTraceDrainThread::~SplitTraceDrainThread()
{
    Stop();
}

void SplitTraceDrainThread::Start()
{
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    drain_count_ = 0;
    thread_ = std::thread(&SplitTraceDrainThread::Run, this);
}

void SplitTraceDrainThread::Stop()
{
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SplitTraceDrainThread::Run()
{
    pthread_setname_np(pthread_self(), "ubs_strace");
    /* drain 周期固定 10ms：trace 可见延迟上限，ring 容量契约由此钉死
     *（槽位 1024000/rate，10ms 内采样量恒远小于容量，无溢出风险） */
    constexpr auto DRAIN_INTERVAL = std::chrono::milliseconds(10);
    while (running_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(DRAIN_INTERVAL);
        DrainAll();
    }
    DrainAll();
}

void SplitTraceDrainThread::EnsureSplitTraceDir() noexcept
{
    mkdir("/tmp/ubsocket", 0755);
    mkdir("/tmp/ubsocket/split_trace", 0755);
}

/* Convert CLOCK_MONOTONIC nanosecond timestamp to "HH:MM:SS.uuuuuu" string.
 * Computes the offset between CLOCK_REALTIME and CLOCK_MONOTONIC once
 * and caches it, since the offset is constant for the lifetime of the process. */
static void monotonic_ns_to_timestr(uint64_t ns, char *out, size_t outlen)
{
    static std::atomic<uint64_t> s_offset_ns{0};
    static std::atomic<bool> s_offset_ready{false};

    if (!s_offset_ready.load(std::memory_order_acquire)) {
        struct timespec mono, real;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        clock_gettime(CLOCK_REALTIME, &real);
        uint64_t mono_ns = (uint64_t)mono.tv_sec * 1000000000ULL + mono.tv_nsec;
        uint64_t real_ns = (uint64_t)real.tv_sec * 1000000000ULL + real.tv_nsec;
        s_offset_ns.store(real_ns - mono_ns, std::memory_order_relaxed);
        s_offset_ready.store(true, std::memory_order_release);
    }

    uint64_t real_ns = ns + s_offset_ns.load(std::memory_order_acquire);
    time_t sec = real_ns / 1000000000ULL;
    uint32_t us = (real_ns % 1000000000ULL) / 1000;

    struct tm tm_val;
    localtime_r(&sec, &tm_val);
    snprintf(out, outlen, "%02d:%02d:%02d.%06u",
             tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, us);
}

int SplitTraceDrainThread::FormatSlot(char *buf, int bufsize, const TraceSlot &slot) noexcept
{
    const char *path_name = (slot.path < PATH_COUNT) ? PATH_NAMES[slot.path] : "UNKNOWN";

    // Get local and remote addresses from Socket
    char local_ip[INET6_ADDRSTRLEN] = {};
    char remote_ip[INET6_ADDRSTRLEN] = {};
    int local_port = 0;
    int remote_port = 0;

    if (slot.fd >= 0) {
        // Local address via getsockname
        struct sockaddr_storage local_addr;
        socklen_t local_len = sizeof(local_addr);
        if (getsockname(slot.fd, (struct sockaddr *)&local_addr, &local_len) == 0) {
            if (local_addr.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&local_addr)->sin_addr, local_ip, sizeof(local_ip));
                local_port = ntohs(((struct sockaddr_in *)&local_addr)->sin_port);
            } else if (local_addr.ss_family == AF_INET6) {
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&local_addr)->sin6_addr, local_ip, sizeof(local_ip));
                local_port = ntohs(((struct sockaddr_in6 *)&local_addr)->sin6_port);
            }
        }
        // Remote address via getpeername
        struct sockaddr_storage remote_addr;
        socklen_t remote_len = sizeof(remote_addr);
        if (getpeername(slot.fd, (struct sockaddr *)&remote_addr, &remote_len) == 0) {
            if (remote_addr.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&remote_addr)->sin_addr, remote_ip, sizeof(remote_ip));
                remote_port = ntohs(((struct sockaddr_in *)&remote_addr)->sin_port);
            } else if (remote_addr.ss_family == AF_INET6) {
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&remote_addr)->sin6_addr, remote_ip, sizeof(remote_ip));
                remote_port = ntohs(((struct sockaddr_in6 *)&remote_addr)->sin6_port);
            }
        }
    }

    int pos = snprintf(buf, bufsize, "===%s fd=%d trace_id=0x%lx local=%s:%d remote=%s:%d\n",
                       path_name, slot.fd,
                       static_cast<unsigned long>(slot.trace_id),
                       local_ip, local_port,
                       remote_ip, remote_port);
    uint16_t max_points = 0;
    switch (slot.path) {
        case PATH_UB_TX_ASYNC: max_points = TX_ASYNC_POINT_COUNT; break;
        case PATH_UB_TX:       max_points = BRPC_TX_POINT_COUNT;       break;
        case PATH_UB_RX:       max_points = BRPC_RX_POINT_COUNT;       break;
        case PATH_BRPC_PROC:  max_points = BRPC_PROC_POINT_COUNT;  break;
        default: break;
    }
    for (uint16_t i = 0; i < max_points && pos < bufsize - 128; i++) {
        bool has = false;
        switch (slot.path) {
            case PATH_UB_TX_ASYNC: has = slot.points.tx_post_async.HasPoint(i); break;
            case PATH_UB_TX:       has = slot.points.brpc_tx.HasPoint(i);       break;
            case PATH_UB_RX:       has = slot.points.brpc_rx.HasPoint(i);       break;
            case PATH_BRPC_PROC:  has = slot.points.brpc_proc.HasPoint(i);  break;
            default: break;
        }
        if (!has) {
            continue;
        }
        uint64_t t = 0;
        uint32_t cnt = 0;
        switch (slot.path) {
            case PATH_UB_TX_ASYNC: t = slot.points.tx_post_async.ts[i]; cnt = slot.points.tx_post_async.count[i]; break;
            case PATH_UB_TX:       t = slot.points.brpc_tx.ts[i];       cnt = slot.points.brpc_tx.count[i];       break;
            case PATH_UB_RX:       t = slot.points.brpc_rx.ts[i];       cnt = slot.points.brpc_rx.count[i];       break;
            case PATH_BRPC_PROC:  t = slot.points.brpc_proc.ts[i];  cnt = slot.points.brpc_proc.count[i];  break;
            default: break;
        }
        char timestr[24];
        monotonic_ns_to_timestr(t, timestr, sizeof(timestr));
        pos += snprintf(buf + pos, bufsize - pos, "%s,ts=%lu,count=%u,time=%s\n",
                        PointName(slot.path, i),
                        static_cast<unsigned long>(t),
                        cnt,
                        timestr);
    }
    return pos;
}

void SplitTraceDrainThread::DrainAll()
{
    uint64_t now = 0;
    drain_count_++;
    GlobalTracePool::Instance().DrainAll(now);
}

} // namespace ubs
} // namespace ock

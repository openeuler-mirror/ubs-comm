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

#include "profiling/statistics/tx_stat_reporter.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_logger.h"
#include "profiling/statistics/ubsocket_print_stats_mgr.h"  // TX-STAT: 复用 PrintStatsMgr 后台线程异步落盘

namespace ock {
namespace ubs {
namespace txstat {

namespace {

uint64_t NowNs() noexcept
{
    return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}

std::string ExpandPid(const std::string &path) noexcept
{
    static const std::string token = "<pid>";
    std::string pid = std::to_string(static_cast<long long>(::getpid()));
    std::string out = path;
    size_t pos = out.find(token);
    while (pos != std::string::npos) {
        out.replace(pos, token.size(), pid);
        pos = out.find(token, pos + pid.size());
    }
    return out;
}

}  // namespace

/* ---------------- TxStatSnapshot ---------------- */

TxStatSnapshot TxStatSnapshot::Delta(const TxStatSnapshot &prev) const noexcept
{
    TxStatSnapshot d;
    d.post_ok = post_ok - prev.post_ok;
    for (int i = 0; i < POST_ERR_MAX; ++i) {
        d.post_err[i] = post_err[i] - prev.post_err[i];
    }
    for (int i = 0; i < CQE_ERR_MAX; ++i) {
        d.cqe_err[i] = cqe_err[i] - prev.cqe_err[i];
    }
    return d;
}

/* ---------------- TxStatReporter ---------------- */

void TxStatReporter::Init() noexcept
{
    // 单线程调用（ubsocket_init 持 GlobalSetting::MUTEX），运行期这些成员只读。
    if (!GlobalSetting::UBS_TX_STAT_ENABLE) {
        g_tx_stat_on = false;
        return;
    }

    interval_ms_ = GlobalSetting::UBS_TX_STAT_INTERVAL_MS;
    interval_ns_ = interval_ms_ * 1000000ULL;
    max_bytes_ = static_cast<uint64_t>(GlobalSetting::UBS_TX_STAT_MAX_MB) * 1024ULL * 1024ULL;
    heartbeat_ns_ = static_cast<uint64_t>(GlobalSetting::UBS_TX_STAT_HEARTBEAT_SEC) * 1000000000ULL;

    // tick_gate：不依赖 TP 类型，按最坏 100ms 周期估算，保证 POOL/SINGLE 任何模式下都能触达时钟门槛。
    // 代价：POOL(1ms) 下每 ~tick_gate 个 tick 才读一次时钟（默认 10ms 一次），开销 ~µs/s，可忽略。
    tick_gate_ = interval_ms_ / 100ULL;
    if (tick_gate_ == 0) {
        tick_gate_ = 1;
    }

    std::string path = ExpandPid(GlobalSetting::UBS_TX_STAT_FILE);
    // 落盘交给 PrintStatsMgr 后台线程（复用其 event loop，不新增线程），定时线程不再做任何阻塞 IO。
    auto *psm = Statistics::PrintStatsMgr::GetPrintStatsMgr();
    if (!psm->SetExternalSink(path, GlobalSetting::UBS_TX_STAT_MAX_MB)) {
        UBS_VLOG_WARN("TX-STAT: open stat file failed: %s, errno=%d, stat disabled.\n", path.c_str(), errno);
        g_tx_stat_on = false;
        return;
    }
    psm->EnsureExternalDrain();

    start_ns_ = NowNs();
    g_tx_stat_on = true;
}

void TxStatReporter::Finalize() noexcept
{
    g_tx_stat_on = false;  // 停止新的埋点写入（新 OnTick 在 L0 即返回）

    // 等待可能仍在执行的最后一个 OnTick 退出（线程已 Stop，正常无竞争；自旋至多一次 SlowPathReport）。
    // 防止 Finalize 与 OnTick 并发提交同一行。
    while (report_lock_.test_and_set(std::memory_order_acquire)) {
    }

    uint64_t now = NowNs();
    TxStatSnapshot cur;
    Aggregate(cur);
    // 最后一个窗口（增量）
    int n = FormatLine(cur.Delta(prev_), now, "[TX-STAT]");
    if (n > 0) {
        Statistics::PrintStatsMgr::GetPrintStatsMgr()->SubmitExternalLine(line_, n);
    }
    // 进程累计总量
    n = FormatLine(cur, now, "[TX-STAT-TOTAL]");
    if (n > 0) {
        Statistics::PrintStatsMgr::GetPrintStatsMgr()->SubmitExternalLine(line_, n);
    }

    // 同步刷盘并停外部落盘（若 trace 未激活则后台线程退出；否则继续为 trace 服务）。
    auto *psm = Statistics::PrintStatsMgr::GetPrintStatsMgr();
    psm->FlushExternal();
    psm->StopExternalDrain();
    report_lock_.clear(std::memory_order_release);
}

void TxStatReporter::OnTick(uint64_t expirations) noexcept
{
    if (!g_tx_stat_on) {
        return;  // L0: 关闭时 1 次 bool 读
    }
    tick_.fetch_add(expirations, std::memory_order_relaxed);
    if (tick_.load(std::memory_order_relaxed) < tick_gate_) {
        return;  // L1: 绝大多数 tick 在此返回（约 1ns）
    }
    uint64_t now = NowNs();
    if (now - last_ns_.load(std::memory_order_relaxed) < interval_ns_) {
        tick_.store(0, std::memory_order_relaxed);
        return;  // L2: 时钟门槛（防多 timer / 丢 tick 误触发）
    }
    // 争抢本次落盘权，避免多 timer 线程重复上报 / 并发写。
    if (report_lock_.test_and_set(std::memory_order_acquire)) {
        tick_.store(0, std::memory_order_relaxed);
        return;
    }
    last_ns_.store(now, std::memory_order_relaxed);
    tick_.store(0, std::memory_order_relaxed);
    SlowPathReport(now);
    report_lock_.clear(std::memory_order_release);
}

void TxStatReporter::SlowPathReport(uint64_t now_ns) noexcept
{
    // 无异常时直接返回（零 IO）：仅一次 O(1) 读脏标记 g_err_total 判断是否出现任何异常。
    uint64_t seq = TotalErrSeq();
    if (seq == prev_err_seq_ && !heartbeat_due(now_ns)) {
        return;  // 稳态零 IO
    }
    prev_err_seq_ = seq;

    // 聚合本窗口增量（cur - prev_）。
    TxStatSnapshot cur;
    Aggregate(cur);
    TxStatSnapshot d = cur.Delta(prev_);
    prev_ = cur;

    // 拼行：仅输出非 0 桶。
    int n = FormatLine(d, now_ns, "[TX-STAT]");
    if (n <= 0) {
        return;
    }

    // 异步落盘：交由 PrintStatsMgr 后台线程写出，定时线程不阻塞 IO。
    Statistics::PrintStatsMgr::GetPrintStatsMgr()->SubmitExternalLine(line_, n);
}

int TxStatReporter::FormatLine(const TxStatSnapshot &d, uint64_t now_ns, const char *tag) noexcept
{
    char *p = line_;
    const char *end = line_ + sizeof(line_);

    time_t sec = static_cast<time_t>(now_ns / 1000000000ULL);
    uint32_t msec = static_cast<uint32_t>((now_ns / 1000000ULL) % 1000ULL);
    struct tm tm_buf;
    ::localtime_r(&sec, &tm_buf);
    char ts[32];
    ::snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d.%03u", tm_buf.tm_year + 1900, tm_buf.tm_mon + 1,
               tm_buf.tm_mday, tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, msec);

    // post_total 为冗余字段（= post_ok + Σpost_err），运行期不计数，仅落盘时推导一次。
    uint64_t post_total_local = d.post_ok;
    for (int i = 0; i < POST_ERR_MAX; ++i) {
        post_total_local += d.post_err[i];
    }
    uint64_t ppm = 0;
    if (post_total_local > 0) {
        const uint64_t fail = post_total_local - d.post_ok;
        // 防御性：fail * 1000000ULL 在 uint64 下可能回绕（fail >= ~1.84e13 时）。
        // 用 128 位中间量做精确无溢出除法；无 __int128 平台用 long double 兜底（仅极大 fail 时有精度损失，无 UB）。
#if defined(__SIZEOF_INT128__)
        ppm = static_cast<uint64_t>(
            (static_cast<unsigned __int128>(fail) * 1000000ULL) / post_total_local);
#else
        if (fail > (UINT64_MAX / 1000000ULL)) {
            ppm = static_cast<uint64_t>(static_cast<long double>(fail) * 1000000.0L /
                                        static_cast<long double>(post_total_local));
        } else {
            ppm = (fail / post_total_local) * 1000000ULL +
                  (fail % post_total_local) * 1000000ULL / post_total_local;
        }
#endif
    }
    uint64_t uptime_s = (start_ns_ != 0) ? ((now_ns - start_ns_) / 1000000000ULL) : 0;

    int n = ::snprintf(p, static_cast<size_t>(end - p),
                       "%s t=%s uptime=%llus win=%llums post=%llu/%llu fail_ppm=%llu", tag, ts,
                       static_cast<unsigned long long>(uptime_s),
                       static_cast<unsigned long long>(interval_ms_),
                       static_cast<unsigned long long>(post_total_local),
                       static_cast<unsigned long long>(d.post_ok),
                       static_cast<unsigned long long>(ppm));
    if (n < 0) {
        return 0;
    }
    p += n;

    for (int i = 0; i < POST_ERR_MAX; ++i) {
        if (d.post_err[i] == 0) {
            continue;
        }
        n = ::snprintf(p, static_cast<size_t>(end - p), " post.%s=%llu", TX_STAT_POST_NAME[i],
                       static_cast<unsigned long long>(d.post_err[i]));
        if (n < 0) {
            return 0;
        }
        p += n;
    }

    for (int i = 0; i < CQE_ERR_MAX; ++i) {
        if (d.cqe_err[i] == 0) {
            continue;
        }
        n = ::snprintf(p, static_cast<size_t>(end - p), " cqe.%s=%llu", TX_STAT_CQE_NAME[i],
                       static_cast<unsigned long long>(d.cqe_err[i]));
        if (n < 0) {
            return 0;
        }
        p += n;
    }
    n = ::snprintf(p, static_cast<size_t>(end - p), "\n");
    if (n < 0) {
        return 0;
    }
    p += n;
    return static_cast<int>(p - line_);
}

bool TxStatReporter::heartbeat_due(uint64_t now_ns) noexcept
{
    if (heartbeat_ns_ == 0) {
        return false;
    }
    static std::atomic<uint64_t> last_hb{0};
    if (now_ns - last_hb.load(std::memory_order_relaxed) >= heartbeat_ns_) {
        last_hb.store(now_ns, std::memory_order_relaxed);
        return true;
    }
    return false;
}

}  // namespace txstat
}  // namespace ubs
}  // namespace ock

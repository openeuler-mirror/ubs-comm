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
#include "golden_cmd_connecting.h"

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace golden {
namespace {
constexpr int64_t MIN_PORT = 10000L;
constexpr int64_t MAX_PORT = 65535L;
constexpr int64_t DEFAULT_PORT = 10001L;
constexpr int64_t MAX_EID_INDEX = 256L;
constexpr int64_t MAX_THREAD_COUNT = 1024L;
constexpr int LISTEN_BACKLOG = 4096;
constexpr int CLIENT_EPOLL_MAX_EVENTS = 8;
constexpr int SERVER_EPOLL_MAX_EVENTS = 256;
constexpr int CLIENT_EPOLL_WAIT_MS = 200;
constexpr int SERVER_EPOLL_WAIT_MS = 500;
constexpr int64_t CLIENT_CONNECT_TIMEOUT_MS = 60LL * 1000LL;
constexpr size_t SERVER_DISCARD_BUF_SIZE = 4096;
constexpr const char *ENV_UBS_CONNECTS_MODE = "UBS_CONNECTS_MODE";
constexpr const char *REQUIRED_CONN_MODE = "full_async";
constexpr const char *ENV_UBS_DEV_NAME = "UBS_DEV_NAME";
constexpr const char *ENV_UBS_DEV_EID_INDEX = "UBS_DEV_EID_INDEX";

volatile sig_atomic_t g_quitFlag = 0;

void PrintDeviceSourceNotice(bool has_cli_eid) noexcept
{
    const char *env_dev = std::getenv(ENV_UBS_DEV_NAME);
    const bool has_env_dev = (env_dev != nullptr && env_dev[0] != '\0');
    if (!has_env_dev && !has_cli_eid) {
        return;
    }

    const char *env_eid = std::getenv(ENV_UBS_DEV_EID_INDEX);
    std::cout << "Notice: ";
    if (!has_env_dev && has_cli_eid) {
        std::cout << "--" << PARAM_CONN_DEV_EID << " requires --" << PARAM_CONN_DEV_NAME << " or " << ENV_UBS_DEV_NAME
                  << "; ";
    }
    std::cout << "effective device source: ";
    if (has_env_dev) {
        std::cout << ENV_UBS_DEV_NAME << "=" << env_dev;
        if (env_eid != nullptr && env_eid[0] != '\0') {
            std::cout << ", " << ENV_UBS_DEV_EID_INDEX << "=" << env_eid;
        }
    } else {
        std::cout << "automatic device discovery";
    }
    std::cout << "." << std::endl;
}

void HandleSignal(int sig)
{
    if (sig == SIGINT || sig == SIGTERM) {
        g_quitFlag = 1;
    }
}

void InstallSignalHandlers() noexcept
{
    g_quitFlag = 0;
    struct sigaction sa{};
    sa.sa_handler = HandleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do not set SA_RESTART so epoll_wait wakes promptly on SIGINT/SIGTERM. */
    (void)sigaction(SIGINT, &sa, nullptr);
    (void)sigaction(SIGTERM, &sa, nullptr);
    (void)std::signal(SIGPIPE, SIG_IGN);
}

bool MakeSockaddrIn(const std::string &ip, int32_t port, struct sockaddr_in &addr) noexcept
{
    addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    return inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) == 1;
}

bool IsRetryableAcceptError(int error) noexcept
{
    // Linux accept() transient per-connection network errors plus UBSocket's ECONNRESET
    // when a single sync/fallback-to-sync UB handshake fails while listen_fd stays healthy.
    static constexpr int errors[] = {EINTR,        EAGAIN,     EWOULDBLOCK, ECONNABORTED, ECONNRESET,
                                     EPROTO,       ENETDOWN,   ENOPROTOOPT, EHOSTDOWN,    ENONET,
                                     EHOSTUNREACH, EOPNOTSUPP, ENETUNREACH};
    return std::find(std::begin(errors), std::end(errors), error) != std::end(errors);
}

uint64_t ElapsedUs(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) noexcept
{
    if (end <= start) {
        return 0;
    }
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

uint64_t PercentileUs(const std::vector<uint64_t> &sorted, uint64_t pct) noexcept
{
    if (sorted.empty()) {
        return 0;
    }
    const size_t n = sorted.size();
    const size_t rank = (n * static_cast<size_t>(pct) + 99U) / 100U;
    const size_t idx = rank > 0 ? std::min(rank - 1, n - 1) : 0;
    return sorted[idx];
}

void RecordFirstError(std::atomic<int> &first_error, int error) noexcept
{
    if (error == 0) {
        return;
    }
    int expected = 0;
    (void)first_error.compare_exchange_strong(expected, error, std::memory_order_relaxed);
}

enum class ConnStatus : uint8_t {
    PENDING = 0,
    ESTABLISHED,
    FALLBACK_TCP,
    FAILED,
    TIMEOUT,
};

struct ClientConn {
    int fd = -1;
    std::chrono::steady_clock::time_point start_time{};
    uint64_t latency_us = 0;
    ConnStatus status = ConnStatus::PENDING;
    bool via_epoll = false;
    int error = 0;
};

bool QuerySocketProtocol(int fd, UbsocketProtocol &protocol, int *out_error = nullptr) noexcept
{
    auto setError = [out_error](int err) noexcept {
        if (out_error != nullptr) {
            *out_error = err;
        }
    };

    int proto = -1;
    socklen_t proto_len = sizeof(proto);
    if (ubsocket_getsockopt(fd, static_cast<int>(UbsocketLevel::SOL_UB),
                            static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &proto, &proto_len) != 0) {
        const int err = errno;
        setError(err);
        LOG_ERROR("ubsocket_getsockopt(UBS_OPT_PROTOCOL) failed, fd " << fd << ", errno " << err);
        return false;
    }
    if (proto == static_cast<int>(UbsocketProtocol::URMA)) {
        protocol = UbsocketProtocol::URMA;
        setError(0);
        return true;
    }
    if (proto == static_cast<int>(UbsocketProtocol::TCP)) {
        protocol = UbsocketProtocol::TCP;
        setError(0);
        return true;
    }
    setError(EPROTONOSUPPORT);
    LOG_ERROR("Unexpected protocol value " << proto << " for fd " << fd);
    return false;
}

ConnStatus ResolveClientConnStatus(int fd, bool expect_urma, int &out_error) noexcept
{
    if (!expect_urma) {
        out_error = 0;
        return ConnStatus::ESTABLISHED;
    }

    UbsocketProtocol protocol = UbsocketProtocol::COUNT;
    if (!QuerySocketProtocol(fd, protocol, &out_error)) {
        return ConnStatus::FAILED;
    }
    if (protocol == UbsocketProtocol::URMA) {
        return ConnStatus::ESTABLISHED;
    }
    LOG_ERROR("UB connection fell back to TCP unexpectedly, fd " << fd);
    return ConnStatus::FALLBACK_TCP;
}

enum class StartAbortCause : uint8_t {
    NONE = 0,
    EPOLL_CREATE,
    THREAD_SPAWN,
};

struct ClientSharedState {
    std::mutex mutex;
    std::condition_variable cv;
    int32_t ready_threads = 0;
    int32_t finished_threads = 0;
    bool start_go = false;
    bool abort_start = false;
    StartAbortCause abort_cause = StartAbortCause::NONE;
    int abort_errno = 0;
    bool release_close = false;
    std::chrono::steady_clock::time_point wall_start{};
    std::chrono::steady_clock::time_point wall_end{};

    void RecordAbortLocked(StartAbortCause cause, int err) noexcept
    {
        if (!abort_start) {
            abort_start = true;
            abort_cause = cause;
            abort_errno = err;
        }
        start_go = true;
    }

    void AbortAndNotify(StartAbortCause cause, int err) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            RecordAbortLocked(cause, err);
        }
        cv.notify_all();
    }
};

struct ClientRunConfig {
    struct sockaddr_in serv_addr{};
    int domain = AF_SMC;
    bool expect_urma = true;
    int32_t thread_count = 1;
};

struct ClientProgress {
    std::atomic<int32_t> established_conns{0};
    std::atomic<int32_t> failed_conns{0};
    std::atomic<int> first_error{0};
};

void RecordConnResult(ClientConn &conn, bool expect_urma, ClientProgress &progress) noexcept
{
    switch (conn.status) {
        case ConnStatus::ESTABLISHED:
            if (conn.via_epoll || !expect_urma) {
                progress.established_conns.fetch_add(1, std::memory_order_relaxed);
            } else {
                progress.failed_conns.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        case ConnStatus::FALLBACK_TCP:
            progress.failed_conns.fetch_add(1, std::memory_order_relaxed);
            break;
        case ConnStatus::TIMEOUT:
        case ConnStatus::FAILED:
        case ConnStatus::PENDING:
        default:
            RecordFirstError(progress.first_error, conn.error);
            progress.failed_conns.fetch_add(1, std::memory_order_relaxed);
            if (conn.fd >= 0) {
                (void)ubsocket_close(conn.fd);
                conn.fd = -1;
            }
            break;
    }
}

void FailPendingConn(ConnStatus status, int error, int epoll_fd, ClientConn &conn, bool expect_urma,
                     ClientProgress &progress) noexcept
{
    if (conn.status != ConnStatus::PENDING) {
        return;
    }
    if (conn.fd >= 0) {
        (void)ubsocket_epoll_ctl(epoll_fd, EPOLL_CTL_DEL, conn.fd, nullptr);
    }
    conn.status = status;
    conn.error = error;
    RecordConnResult(conn, expect_urma, progress);
}

bool StartConnect(int epoll_fd, const ClientRunConfig &cfg, ClientConn &conn, ClientProgress &progress) noexcept
{
    if (g_quitFlag != 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = EINTR;
        RecordConnResult(conn, cfg.expect_urma, progress);
        return false;
    }

    conn.start_time = std::chrono::steady_clock::now();
    const int fd = ubsocket_socket(cfg.domain, SOCK_STREAM, 0);
    if (fd < 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = errno;
        LOG_ERROR("ubsocket_socket failed, errno " << conn.error);
        RecordConnResult(conn, cfg.expect_urma, progress);
        return false;
    }
    conn.fd = fd;

    if (SetNonBlocking(fd) < 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = errno;
        LOG_ERROR("SetNonBlocking failed, fd " << fd << ", errno " << conn.error);
        RecordConnResult(conn, cfg.expect_urma, progress);
        return false;
    }

    const int rc = ubsocket_connect(fd, Func::AsSockaddr(&cfg.serv_addr), sizeof(cfg.serv_addr));
    if (rc == 0) {
        /* Completed immediately (TCP fast loopback, or unexpected UB sync fallback). */
        conn.via_epoll = false;
        conn.latency_us = ElapsedUs(conn.start_time, std::chrono::steady_clock::now());
        conn.status = ResolveClientConnStatus(fd, cfg.expect_urma, conn.error);
        if (cfg.expect_urma && conn.status == ConnStatus::ESTABLISHED) {
            LOG_ERROR("UB full_async connect completed synchronously (sync fallback), fd " << fd);
        }
        RecordConnResult(conn, cfg.expect_urma, progress);
        return false;
    }

    if (errno == EINPROGRESS) {
        struct epoll_event ev{};
        ev.events = EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET;
        ev.data.fd = fd;
        if (ubsocket_epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
            conn.status = ConnStatus::FAILED;
            conn.error = errno;
            LOG_ERROR("ubsocket_epoll_ctl(ADD) failed, fd " << fd << ", errno " << conn.error);
            RecordConnResult(conn, cfg.expect_urma, progress);
            return false;
        }
        return true;
    }

    conn.status = ConnStatus::FAILED;
    conn.error = errno;
    LOG_ERROR("ubsocket_connect failed, fd " << fd << ", errno " << conn.error);
    RecordConnResult(conn, cfg.expect_urma, progress);
    return false;
}

bool HandleAsyncConnectEvent(const struct epoll_event &ev, int epoll_fd, const ClientRunConfig &cfg,
                             std::chrono::steady_clock::time_point now, ClientConn &conn,
                             ClientProgress &progress) noexcept
{
    if (ev.data.fd != conn.fd || conn.status != ConnStatus::PENDING) {
        return false;
    }
    const uint32_t ev_mask = ev.events;
    if ((ev_mask & (EPOLLOUT | EPOLLERR | EPOLLHUP)) == 0) {
        return false;
    }

    int so_err = 0;
    socklen_t so_err_len = sizeof(so_err);
    if (ubsocket_getsockopt(conn.fd, SOL_SOCKET, SO_ERROR, &so_err, &so_err_len) != 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = errno;
        LOG_ERROR("ubsocket_getsockopt(SO_ERROR) failed, fd " << conn.fd << ", errno " << conn.error);
    } else if (so_err != 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = so_err;
        LOG_ERROR("Async connect failed, fd " << conn.fd << ", SO_ERROR " << so_err);
    } else if ((ev_mask & (EPOLLERR | EPOLLHUP)) != 0) {
        conn.status = ConnStatus::FAILED;
        conn.error = ECONNRESET;
        LOG_ERROR("Async connect received error/hangup event 0x" << std::hex << ev_mask << std::dec << ", fd "
                                                                 << conn.fd);
    } else {
        conn.via_epoll = true;
        conn.latency_us = ElapsedUs(conn.start_time, now);
        conn.status = ResolveClientConnStatus(conn.fd, cfg.expect_urma, conn.error);
    }

    (void)ubsocket_epoll_ctl(epoll_fd, EPOLL_CTL_DEL, conn.fd, nullptr);
    RecordConnResult(conn, cfg.expect_urma, progress);
    return true;
}

void WaitAsyncConnect(int32_t thread_id, int epoll_fd, const ClientRunConfig &cfg, ClientConn &conn,
                      ClientProgress &progress) noexcept
{
    const auto wait_begin = std::chrono::steady_clock::now();
    std::array<struct epoll_event, CLIENT_EPOLL_MAX_EVENTS> events{};

    while (conn.status == ConnStatus::PENDING && g_quitFlag == 0) {
        const int nfds =
            ubsocket_epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), CLIENT_EPOLL_WAIT_MS);
        const auto now = std::chrono::steady_clock::now();
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            LOG_ERROR("Client thread " << thread_id << " ubsocket_epoll_wait failed, errno " << err);
            FailPendingConn(ConnStatus::FAILED, err, epoll_fd, conn, cfg.expect_urma, progress);
            return;
        }

        for (int e = 0; e < nfds; ++e) {
            if (HandleAsyncConnectEvent(events[static_cast<size_t>(e)], epoll_fd, cfg, now, conn, progress)) {
                return;
            }
        }

        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - wait_begin).count();
        if (waited_ms >= CLIENT_CONNECT_TIMEOUT_MS) {
            LOG_ERROR("Client thread " << thread_id << " timed out waiting for connection fd " << conn.fd
                                       << " (waited_ms=" << waited_ms << ")");
            FailPendingConn(ConnStatus::TIMEOUT, ETIMEDOUT, epoll_fd, conn, cfg.expect_urma, progress);
            return;
        }
    }

    if (conn.status == ConnStatus::PENDING) {
        FailPendingConn(ConnStatus::FAILED, EINTR, epoll_fd, conn, cfg.expect_urma, progress);
    }
}

void RunClientThread(int32_t thread_id, const ClientRunConfig &cfg, ClientSharedState &shared, ClientConn &out_conn,
                     ClientProgress &progress) noexcept
{
    const int epoll_fd = ubsocket_epoll_create1(0);
    int epoll_err = 0;
    if (epoll_fd < 0) {
        epoll_err = errno;
        LOG_ERROR("Client thread " << thread_id << " ubsocket_epoll_create1 failed, errno " << epoll_err);
    }

    {
        std::unique_lock<std::mutex> lock(shared.mutex);
        if (epoll_fd < 0) {
            shared.RecordAbortLocked(StartAbortCause::EPOLL_CREATE, epoll_err);
            shared.cv.notify_all();
        }
        ++shared.ready_threads;
        if (!shared.abort_start && shared.ready_threads == cfg.thread_count) {
            shared.wall_start = std::chrono::steady_clock::now();
            shared.start_go = true;
            shared.cv.notify_all();
        } else {
            shared.cv.wait(lock, [&shared]() { return shared.start_go || shared.abort_start; });
        }
        if (shared.abort_start) {
            lock.unlock();
            if (epoll_fd >= 0) {
                (void)close(epoll_fd);
            }
            return;
        }
    }

    ClientConn conn{};
    if (StartConnect(epoll_fd, cfg, conn, progress)) {
        WaitAsyncConnect(thread_id, epoll_fd, cfg, conn, progress);
    }

    /* Phase 3: hold established connection until every client thread has finished. */
    {
        std::unique_lock<std::mutex> lock(shared.mutex);
        ++shared.finished_threads;
        if (shared.finished_threads == cfg.thread_count) {
            shared.wall_end = std::chrono::steady_clock::now();
            shared.release_close = true;
            shared.cv.notify_all();
        } else {
            shared.cv.wait(lock, [&shared]() { return shared.release_close; });
        }
    }

    /* Phase 4: close the connection before closing epoll_fd. */
    if (conn.fd >= 0) {
        (void)ubsocket_close(conn.fd);
        conn.fd = -1;
    }
    (void)close(epoll_fd);
    out_conn = conn;
}

void WaitForClientThreads(ClientSharedState &shared, const ClientProgress &progress, int32_t total_conns) noexcept
{
    std::unique_lock<std::mutex> lock(shared.mutex);
    while (!shared.release_close && !shared.abort_start) {
        if (shared.cv.wait_for(lock, std::chrono::seconds(1),
                               [&shared]() { return shared.release_close || shared.abort_start; })) {
            break;
        }
        if (shared.start_go) {
            const int32_t established = progress.established_conns.load(std::memory_order_relaxed);
            const int32_t failed = progress.failed_conns.load(std::memory_order_relaxed);
            std::cout << "Progress: " << (established + failed) << "/" << total_conns
                      << " connections settled (established=" << established << ", failed=" << failed << ")"
                      << std::endl;
        }
    }
}

bool PrintClientSummary(const std::string &effective_protocol, const ClientRunConfig &cfg, int32_t total_conns,
                        const std::vector<ClientConn> &results, const ClientSharedState &shared, int first_err) noexcept
{
    std::vector<uint64_t> all_latencies;
    all_latencies.reserve(static_cast<size_t>(total_conns));
    uint64_t total_established_async = 0;
    uint64_t total_established_immediate = 0;
    uint64_t total_fallback = 0;
    uint64_t total_failed = 0;
    uint64_t total_timed_out = 0;
    uint64_t total_latency_us = 0;

    for (const auto &conn : results) {
        switch (conn.status) {
            case ConnStatus::ESTABLISHED:
                if (conn.via_epoll) {
                    ++total_established_async;
                    total_latency_us += conn.latency_us;
                    all_latencies.push_back(conn.latency_us);
                } else {
                    ++total_established_immediate;
                    if (!cfg.expect_urma) {
                        total_latency_us += conn.latency_us;
                        all_latencies.push_back(conn.latency_us);
                    }
                }
                break;
            case ConnStatus::FALLBACK_TCP:
                ++total_fallback;
                break;
            case ConnStatus::TIMEOUT:
                ++total_timed_out;
                break;
            case ConnStatus::FAILED:
            case ConnStatus::PENDING:
            default:
                ++total_failed;
                break;
        }
    }
    std::sort(all_latencies.begin(), all_latencies.end());

    const uint64_t total_established = total_established_async + total_established_immediate;
    const uint64_t qualifying_established = cfg.expect_urma ? total_established_async : total_established;
    const uint64_t wall_us = ElapsedUs(shared.wall_start, shared.wall_end);
    const uint64_t avg_us = all_latencies.empty() ? 0 : (total_latency_us / all_latencies.size());
    const uint64_t min_us = all_latencies.empty() ? 0 : all_latencies.front();
    const uint64_t p50_us = PercentileUs(all_latencies, 50);
    const uint64_t p99_us = PercentileUs(all_latencies, 99);
    const uint64_t max_us = all_latencies.empty() ? 0 : all_latencies.back();
    const double conn_rate =
        wall_us > 0 ? (static_cast<double>(qualifying_established) * 1e6 / static_cast<double>(wall_us)) : 0.0;
    const uint64_t total_settled = total_established + total_fallback + total_failed + total_timed_out;

    auto row = [](const char *label) -> std::ostream & {
        return std::cout << "  " << std::left << std::setw(30) << label;
    };
    std::cout << "\nConnect performance summary:" << std::endl;
    row("Protocol: ") << effective_protocol << (cfg.expect_urma ? " (expect URMA)" : "") << "\n";
    row("Client threads: ") << cfg.thread_count << "\n";
    row("Target connections: ") << total_conns << "\n";
    row("Settled connections: ") << total_settled << "\n";
    row(cfg.expect_urma ? "Established (URMA): " : "Established (TCP): ") << total_established << "\n";
    row("  - via epoll (async): ") << total_established_async << "\n";
    row("  - immediate (sync): ") << total_established_immediate << "\n";
    if (cfg.expect_urma) {
        row("TCP fallback: ") << total_fallback << "\n";
    }
    row("Failed: ") << total_failed << "\n";
    row("Timed out: ") << total_timed_out << "\n";
    if (cfg.expect_urma && total_established_immediate > 0) {
        row("Async check: ") << "FAILED (" << total_established_immediate
                             << " connections fell back to sync connect)\n";
    }
    if (first_err != 0) {
        row("First error: ") << first_err << " (" << std::strerror(first_err) << ")\n";
    }
    row("Wall time: ") << wall_us << " us\n";
    row("Connect rate: ") << std::fixed << std::setprecision(2) << conn_rate << " conn/s\n";
    row("Total latency: ") << total_latency_us << " us\n";
    row("Avg latency: ") << avg_us << " us\n";
    row("Min latency: ") << min_us << " us\n";
    row("P50 latency: ") << p50_us << " us\n";
    row("P99 latency: ") << p99_us << " us\n";
    row("Max latency: ") << max_us << " us\n";

    return (qualifying_established == static_cast<uint64_t>(total_conns)) && (total_fallback == 0) &&
           (total_failed == 0) && (total_timed_out == 0) && (!cfg.expect_urma || total_established_immediate == 0);
}
} // namespace

void SubCommandConnecting::SetRules() noexcept
{
    param_rules_[PARAM_ROLE] = {PARAM_ROLE, PDT_STR_ENUM, true, "", "client|server", ""};
    param_rules_[PARAM_PROTOCOL] = {
        PARAM_PROTOCOL, PDT_STR_ENUM,      false,
        "ub",           "ub|tcp|urma_rtp", "transport protocol (urma_rtp is an alias for ub)"};
    param_rules_[PARAM_IP] = {PARAM_IP, PDT_STR, true, "", "", ""};
    param_rules_[PARAM_PORT] = {PARAM_PORT, PDT_INT64, true, DEFAULT_PORT, MIN_PORT, MAX_PORT, ""};
    param_rules_[PARAM_CONN_DEV_NAME] = {PARAM_CONN_DEV_NAME,
                                         PDT_STR,
                                         false,
                                         "",
                                         "",
                                         "optional URMA device name (overrides UBS_DEV_NAME; omit for auto discovery)"};
    param_rules_[PARAM_CONN_DEV_EID] = {
        PARAM_CONN_DEV_EID,
        PDT_INT64,
        false,
        0L,
        0L,
        MAX_EID_INDEX,
        "optional URMA EID index (overrides UBS_DEV_EID_INDEX; takes effect with device name)"};
    param_rules_[PARAM_CONN_THREAD] = {
        PARAM_CONN_THREAD,
        PDT_INT64,
        false,
        1L,
        1L,
        MAX_THREAD_COUNT,
        "number of concurrent threads (1 epoll + 1 connection per thread, client only, default 1)"};

    example_.push_back("server: " + program + " " + name_ + " --" + PARAM_ROLE + "=server --" + PARAM_PROTOCOL +
                       "=ub --" + PARAM_IP + "=127.0.0.1 --" + PARAM_PORT + "=10001");
    example_.push_back("client: " + program + " " + name_ + " --" + PARAM_ROLE + "=client --" + PARAM_PROTOCOL +
                       "=ub --" + PARAM_IP + "=127.0.0.1 --" + PARAM_PORT + "=10001 --" + PARAM_CONN_THREAD + "=64");
}

int SubCommandConnecting::DoParamByRule() noexcept
{
    /* Record presence before SubCommand::DoParamByRule() erases matched entries from params_. */
    has_device_name_ = params_.find(PARAM_CONN_DEV_NAME) != params_.end();
    has_device_eid_index_ = params_.find(PARAM_CONN_DEV_EID) != params_.end();

    auto verified = SubCommand::DoParamByRule();
    if (verified != 0) {
        return verified;
    }

    const std::string &ip = param_rules_[PARAM_IP].strRule.value;
    if (!Func::IsValidIpv4(ip)) {
        std::cout << "Invalid param '--" << PARAM_IP << "=" << ip << "', which should be a valid IPv4 address"
                  << std::endl;
        return -1;
    }

    return 0;
}

int SubCommandConnecting::DoInitialize() noexcept
{
    thread_count_ = static_cast<int32_t>(param_rules_[PARAM_CONN_THREAD].int64Rule.value);

    device_name_ = has_device_name_ ? param_rules_[PARAM_CONN_DEV_NAME].strRule.value : "";
    device_eid_index_ = has_device_eid_index_ ? static_cast<int32_t>(param_rules_[PARAM_CONN_DEV_EID].int64Rule.value) :
                                                0;
    role_ = param_rules_[PARAM_ROLE].strRule.value;
    protocol_ = param_rules_[PARAM_PROTOCOL].strRule.value;
    effective_protocol_ = (protocol_ == "urma_rtp") ? "ub" : protocol_;
    ip_ = param_rules_[PARAM_IP].strRule.value;
    port_ = static_cast<int32_t>(param_rules_[PARAM_PORT].int64Rule.value);

    LOG_DEBUG(*this);

    if (effective_protocol_ != "tcp" && setenv(ENV_UBS_CONNECTS_MODE, REQUIRED_CONN_MODE, 1) != 0) {
        std::cout << "Set " << ENV_UBS_CONNECTS_MODE << " failed, errno " << errno << std::endl;
        return -1;
    }

    if (has_device_name_ && setenv(ENV_UBS_DEV_NAME, device_name_.c_str(), 1) != 0) {
        std::cout << "Set " << ENV_UBS_DEV_NAME << " failed, errno " << errno << std::endl;
        return -1;
    }
    if (has_device_eid_index_ && setenv(ENV_UBS_DEV_EID_INDEX, std::to_string(device_eid_index_).c_str(), 1) != 0) {
        std::cout << "Set " << ENV_UBS_DEV_EID_INDEX << " failed, errno " << errno << std::endl;
        return -1;
    }

    PrintDeviceSourceNotice(has_device_eid_index_);

    return InitUbsocket(effective_protocol_);
}

int SubCommandConnecting::DoExecute() noexcept
{
    LOG_DEBUG("enter");

    if (role_ == "client") {
        UbsocketConnClient client(*this);
        return client.Run();
    }
    if (role_ == "server") {
        UbsocketConnServer server(*this);
        return server.Run();
    }

    std::cout << "Invalid role" << std::endl;
    return -1;
}

int UbsocketConnClient::Run() noexcept
{
    LOG_DEBUG("start ubsocket async connecting client");
    InstallSignalHandlers();

    const int32_t thread_count = cmd_.thread_count_;
    ClientRunConfig cfg{};
    cfg.domain = Func::SocketDomain(cmd_.effective_protocol_);
    cfg.expect_urma = (cmd_.effective_protocol_ != "tcp");
    cfg.thread_count = thread_count;
    if (!MakeSockaddrIn(cmd_.ip_, cmd_.port_, cfg.serv_addr)) {
        std::cout << "Invalid server IP address: " << cmd_.ip_ << std::endl;
        return -1;
    }

    ClientSharedState shared;
    ClientProgress progress;
    std::vector<ClientConn> results(static_cast<size_t>(thread_count));
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(thread_count));

    auto abortThreadSpawn = [&](int32_t t, int err, const char *what) {
        LOG_ERROR("Failed to create client thread " << t << "/" << thread_count << ": " << what);
        shared.AbortAndNotify(StartAbortCause::THREAD_SPAWN, err);
    };

    for (int32_t t = 0; t < thread_count; ++t) {
        try {
            threads.emplace_back(RunClientThread, t, std::cref(cfg), std::ref(shared),
                                 std::ref(results[static_cast<size_t>(t)]), std::ref(progress));
        } catch (const std::system_error &e) {
            abortThreadSpawn(t, e.code().value() != 0 ? e.code().value() : EAGAIN, e.what());
            break;
        } catch (const std::exception &e) {
            abortThreadSpawn(t, ENOMEM, e.what());
            break;
        }
    }

    WaitForClientThreads(shared, progress, thread_count);
    for (auto &thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }

    if (shared.abort_start) {
        const int err = shared.abort_errno;
        if (shared.abort_cause == StartAbortCause::THREAD_SPAWN) {
            std::cout << "Failed to create client threads (created " << threads.size() << "/" << thread_count
                      << "), errno " << err << " (" << std::strerror(err) << ")" << std::endl;
        } else {
            std::cout << "Failed to create client ubsocket_epoll instance, errno " << err << " (" << std::strerror(err)
                      << ")";
            if (err == EMFILE) {
                std::cout << " (check 'ulimit -n' and sysctl fs.epoll.max_user_instances)";
            }
            std::cout << std::endl;
        }
        return -1;
    }

    const int first_err = progress.first_error.load(std::memory_order_relaxed);
    return PrintClientSummary(cmd_.effective_protocol_, cfg, thread_count, results, shared, first_err) ? 0 : -1;
}

UbsocketConnServer::~UbsocketConnServer()
{
    CloseAll();
}

void UbsocketConnServer::DetachAndCloseFd(int fd) noexcept
{
    if (epoll_fd_ >= 0) {
        (void)ubsocket_epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    }
    (void)ubsocket_close(fd);
}

void UbsocketConnServer::CloseClientFd(int fd) noexcept
{
    DetachAndCloseFd(fd);
    active_fds_.erase(fd);
}

void UbsocketConnServer::CloseAll() noexcept
{
    for (int fd : active_fds_) {
        DetachAndCloseFd(fd);
    }
    active_fds_.clear();

    if (listen_fd_ >= 0) {
        DetachAndCloseFd(listen_fd_);
        listen_fd_ = -1;
    }

    if (epoll_fd_ >= 0) {
        (void)close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

int UbsocketConnServer::SetupListenSocket() noexcept
{
    const int domain = Func::SocketDomain(cmd_.effective_protocol_);
    listen_fd_ = ubsocket_socket(domain, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        const int err = errno;
        std::cout << "Create listen socket failed, errno " << err << std::endl;
        return -err;
    }
    if (SetNonBlocking(listen_fd_) < 0) {
        const int err = errno;
        std::cout << "Set listen socket non-blocking failed, errno " << err << std::endl;
        return -err;
    }

    int opt = 1;
    (void)ubsocket_setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in address{};
    if (!MakeSockaddrIn(cmd_.ip_, cmd_.port_, address)) {
        std::cout << "Invalid bind IP address: " << cmd_.ip_ << std::endl;
        return -1;
    }

    if (ubsocket_bind(listen_fd_, Func::AsSockaddr(&address), sizeof(address)) < 0) {
        const int err = errno;
        std::cout << "Bind at '" << cmd_.ip_ << ":" << cmd_.port_ << "' failed, errno " << err << std::endl;
        return -err;
    }

    const int backlog = std::max<int>(SOMAXCONN, LISTEN_BACKLOG);
    if (ubsocket_listen(listen_fd_, backlog) < 0) {
        const int err = errno;
        std::cout << "Listen at '" << cmd_.ip_ << ":" << cmd_.port_ << "' failed, errno " << err << std::endl;
        return -err;
    }

    epoll_fd_ = ubsocket_epoll_create1(0);
    if (epoll_fd_ < 0) {
        const int err = errno;
        std::cout << "Create server ubsocket_epoll failed, errno " << err << std::endl;
        return -err;
    }

    /* Register listen_fd_ before any ubsocket_accept() call so async accept can locate its wakeup epoll. */
    struct epoll_event listen_ev{};
    listen_ev.events = EPOLLIN;
    listen_ev.data.fd = listen_fd_;
    if (ubsocket_epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &listen_ev) < 0) {
        const int err = errno;
        std::cout << "Register listen socket into epoll failed, errno " << err << std::endl;
        return -err;
    }
    return 0;
}

void UbsocketConnServer::PrintBanner() const noexcept
{
    std::cout << "Waiting for client to connect, please run following cmd for client:" << std::endl;
    const std::string client_ip_hint = (cmd_.ip_ == "0.0.0.0") ? "<SERVER_IP>" : cmd_.ip_;
    std::cout << "  golden conn --role=client --protocol=" << cmd_.protocol_ << " --ip=" << client_ip_hint
              << " --port=" << cmd_.port_ << " --thread-count=" << cmd_.thread_count_ << std::endl;
    std::cout << "\n  Press Ctrl+C (SIGINT/SIGTERM) to stop server.\n"
              << "  Make sure open files is big enough, use 'ulimit -n' to check.\n"
              << std::endl;
}

int UbsocketConnServer::DrainAcceptQueue(bool expect_urma, ServerStats &stats) noexcept
{
    while (g_quitFlag == 0) {
        const int client_fd = ubsocket_accept(listen_fd_, nullptr, nullptr);
        if (client_fd < 0) {
            const int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                return 0;
            }
            if (IsRetryableAcceptError(err)) {
                LOG_DEBUG("ubsocket_accept transient error, retrying, errno " << err);
                continue;
            }
            std::cout << "Server accept failed permanently, errno " << err << " (" << std::strerror(err) << "), exiting"
                      << std::endl;
            LOG_ERROR("ubsocket_accept permanent failure, errno " << err);
            return -err;
        }

        if (SetNonBlocking(client_fd) < 0) {
            ++stats.register_failed;
            LOG_ERROR("SetNonBlocking failed for accepted fd " << client_fd << ", errno " << errno);
            (void)ubsocket_close(client_fd);
            continue;
        }

        struct epoll_event client_ev{};
        client_ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        client_ev.data.fd = client_fd;
        if (ubsocket_epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, client_fd, &client_ev) < 0) {
            ++stats.register_failed;
            LOG_ERROR("ubsocket_epoll_ctl(ADD) failed for accepted fd " << client_fd << ", errno " << errno);
            (void)ubsocket_close(client_fd);
            continue;
        }

        /* Count accepted connection and protocol only after epoll registration succeeds. */
        if (!expect_urma) {
            ++stats.total_tcp;
        } else {
            UbsocketProtocol protocol = UbsocketProtocol::COUNT;
            if (!QuerySocketProtocol(client_fd, protocol)) {
                ++stats.proto_unknown;
            } else if (protocol == UbsocketProtocol::URMA) {
                ++stats.total_urma;
            } else {
                LOG_ERROR("UB connection fell back to TCP unexpectedly, fd " << client_fd);
                ++stats.total_tcp;
            }
        }

        active_fds_.insert(client_fd);
        ++stats.total_accepted;
        if (active_fds_.size() > stats.peak_active) {
            stats.peak_active = active_fds_.size();
        }
        LOG_DEBUG("Accepted fd " << client_fd << ", total=" << stats.total_accepted
                                 << ", active=" << active_fds_.size());
    }
    return 0;
}

void UbsocketConnServer::DrainClientRead(int fd, bool expect_urma, uint8_t *buf, size_t buf_size) noexcept
{
    while (g_quitFlag == 0) {
        const ssize_t n = ReadvToContiguous(fd, buf, buf_size, expect_urma);
        if (n > 0) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        LOG_DEBUG("Client fd " << fd << " closed on readv (n=" << n << ", errno=" << errno << ")");
        CloseClientFd(fd);
        return;
    }
}

int UbsocketConnServer::Run() noexcept
{
    LOG_DEBUG("start ubsocket async connecting server");
    InstallSignalHandlers();

    const int setup_rc = SetupListenSocket();
    if (setup_rc != 0) {
        return setup_rc;
    }
    PrintBanner();

    const bool expect_urma = (cmd_.effective_protocol_ != "tcp");
    ServerStats stats;
    std::array<struct epoll_event, SERVER_EPOLL_MAX_EVENTS> events{};
    std::array<uint8_t, SERVER_DISCARD_BUF_SIZE> discard_buf{};

    int exit_code = 0;
    while (g_quitFlag == 0 && exit_code == 0) {
        const int nfds =
            ubsocket_epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), SERVER_EPOLL_WAIT_MS);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            LOG_ERROR("Server ubsocket_epoll_wait failed, errno " << err);
            exit_code = -err;
            break;
        }

        for (int i = 0; i < nfds && exit_code == 0; ++i) {
            const int ev_fd = events[static_cast<size_t>(i)].data.fd;
            const uint32_t ev_mask = events[static_cast<size_t>(i)].events;

            if (ev_fd == listen_fd_) {
                exit_code = DrainAcceptQueue(expect_urma, stats);
                continue;
            }
            if (active_fds_.find(ev_fd) == active_fds_.end()) {
                continue;
            }
            if ((ev_mask & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0) {
                LOG_DEBUG("Client fd " << ev_fd << " closed (event=0x" << std::hex << ev_mask << std::dec << ")");
                CloseClientFd(ev_fd);
                continue;
            }
            if ((ev_mask & EPOLLIN) != 0) {
                DrainClientRead(ev_fd, expect_urma, discard_buf.data(), discard_buf.size());
            }
        }
    }

    const size_t active_at_exit = active_fds_.size();
    CloseAll();
    std::cout << "\nServer summary:"
              << " total_accepted=" << stats.total_accepted << ", urma=" << stats.total_urma
              << ", tcp=" << stats.total_tcp << ", register_failed=" << stats.register_failed;
    if (stats.proto_unknown > 0) {
        std::cout << ", proto_unknown=" << stats.proto_unknown;
    }
    std::cout << ", peak_active=" << stats.peak_active << ", active_at_exit=" << active_at_exit << std::endl;
    return exit_code;
}
} // namespace golden

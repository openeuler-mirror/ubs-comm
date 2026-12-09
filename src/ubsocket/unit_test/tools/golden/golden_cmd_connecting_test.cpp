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
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_logger.h"
#include "under_api/dl_libc_api.h"

#include <gtest/gtest.h>

namespace {
constexpr std::chrono::milliseconds kDefaultServerTimeout{5000};
constexpr std::chrono::milliseconds kDefaultDrainTimeout{2000};
constexpr const char *kConnEnvNames[] = {"UBS_CONNECTS_MODE", "UBS_DEV_NAME", "UBS_DEV_EID_INDEX"};

struct SavedEnv {
    bool present = false;
    std::string value;
};

void ReadEnv(const char *name, bool &present, std::string &value)
{
    const char *env = std::getenv(name);
    present = env != nullptr;
    value = present ? env : "";
}

void ClearConnEnv()
{
    for (const char *name : kConnEnvNames) {
        unsetenv(name);
    }
}

class InitOnlyConnecting : public golden::SubCommandConnecting {
public:
    using SubCommandConnecting::SubCommandConnecting;

private:
    int DoExecute() noexcept override
    {
        return 0;
    }
};

class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
    ~ScopedFd()
    {
        Reset();
    }

    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;

    int Get() const noexcept
    {
        return fd_;
    }

    void Reset(int fd = -1) noexcept
    {
        if (fd_ >= 0) {
            (void)::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

/*
 * Thread-safe fd-level stdout capture backed by an anonymous temp file (never deadlocks on pipe capacity).
 * Always call ReadAndRestore() after all worker and server threads have exited.
 */
class FdStdoutCapture {
public:
    FdStdoutCapture()
    {
        std::cout.flush();
        std::fflush(stdout);
        tmp_file_ = std::tmpfile();
        if (tmp_file_ == nullptr) {
            return;
        }
        saved_fd_ = ::dup(STDOUT_FILENO);
        if (saved_fd_ < 0) {
            std::fclose(tmp_file_);
            tmp_file_ = nullptr;
            return;
        }
        if (::dup2(::fileno(tmp_file_), STDOUT_FILENO) < 0) {
            (void)::close(saved_fd_);
            saved_fd_ = -1;
            std::fclose(tmp_file_);
            tmp_file_ = nullptr;
        }
    }

    ~FdStdoutCapture()
    {
        if (saved_fd_ >= 0) {
            const std::string leftover = ReadAndRestore();
            if (!leftover.empty() && ::testing::Test::HasFailure()) {
                (void)std::fwrite(leftover.data(), 1, leftover.size(), stdout);
                std::fflush(stdout);
            }
        }
        if (tmp_file_ != nullptr) {
            std::fclose(tmp_file_);
            tmp_file_ = nullptr;
        }
    }

    FdStdoutCapture(const FdStdoutCapture &) = delete;
    FdStdoutCapture &operator=(const FdStdoutCapture &) = delete;

    std::string ReadAndRestore()
    {
        Restore();
        if (tmp_file_ == nullptr) {
            return {};
        }
        const int fd = ::fileno(tmp_file_);
        if (::lseek(fd, 0, SEEK_SET) < 0) {
            return {};
        }
        std::string result;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n > 0) {
                result.append(buf, static_cast<size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        return result;
    }

private:
    void Restore()
    {
        if (saved_fd_ >= 0) {
            std::cout.flush();
            std::fflush(stdout);
            (void)::dup2(saved_fd_, STDOUT_FILENO);
            (void)::close(saved_fd_);
            saved_fd_ = -1;
        }
    }

    std::FILE *tmp_file_ = nullptr;
    int saved_fd_ = -1;
};

struct ConnTestState {
    std::mutex mu;
    std::condition_variable ready_cv;

    bool seen_conn_mode = false;
    std::string seen_conn_mode_val;
    bool seen_dev_name = false;
    std::string seen_dev_name_val;
    bool seen_dev_eid = false;
    std::string seen_dev_eid_val;
    int listen_fd = -1;
    bool native_tcp_requested = false;
    bool sync_connect = false;
    int sync_on_n = -1;               /* 1-based connect index forced to complete synchronously */
    int fallback_on_n = -1;           /* 1-based connect index forced to report TCP on UBS_OPT_PROTOCOL */
    int ub_handshake_error_errno = 0; /* non-zero: TCP connects, but SO_ERROR reports this UB error */
    int immediate_connect_errno = 0;  /* non-zero: connect() fails immediately with this errno */
    bool force_zero_so_error = false; /* true: SO_ERROR returns 0 even on EPOLLERR/EPOLLHUP */
    int fail_epoll_create_on_n = -1;  /* 1-based epoll_create1 index to fail with EMFILE */
    int fail_epoll_add_on_n = -1;     /* 1-based server epoll_ctl(ADD) index to fail with ENOMEM */
    int accept_transient_econnreset = 0;
    int accept_permanent_errno = 0;

    std::atomic<bool> wrap_active{false};
    std::atomic<int> connect_calls{0};
    std::atomic<int> epoll_create_calls{0};
    std::atomic<int> epoll_add_calls{0};
    std::atomic<int> init_calls{0};
    std::atomic<int> sol_ub_calls{0};
    std::atomic<int> server_ready{0};

    std::set<int> fd_fallback_tcp;
    std::map<int, int> fd_pending_so_error;

    socket_api orig_socket = nullptr;
    connect_api orig_connect = nullptr;
    getsockopt_api orig_getsockopt = nullptr;
    close_api orig_close = nullptr;
    epoll_create1_api orig_epoll_create1 = nullptr;

    void Reset()
    {
        std::lock_guard<std::mutex> lk(mu);
        seen_conn_mode = false;
        seen_conn_mode_val.clear();
        seen_dev_name = false;
        seen_dev_name_val.clear();
        seen_dev_eid = false;
        seen_dev_eid_val.clear();
        listen_fd = -1;
        native_tcp_requested = false;
        sync_connect = false;
        sync_on_n = -1;
        fallback_on_n = -1;
        ub_handshake_error_errno = 0;
        immediate_connect_errno = 0;
        force_zero_so_error = false;
        fail_epoll_create_on_n = -1;
        fail_epoll_add_on_n = -1;
        accept_transient_econnreset = 0;
        accept_permanent_errno = 0;
        connect_calls.store(0, std::memory_order_relaxed);
        epoll_create_calls.store(0, std::memory_order_relaxed);
        epoll_add_calls.store(0, std::memory_order_relaxed);
        sol_ub_calls.store(0, std::memory_order_relaxed);
        server_ready.store(0, std::memory_order_release);
        fd_fallback_tcp.clear();
        fd_pending_so_error.clear();
    }
};

ConnTestState g_state;

int MockUbsocketInit(u_init_options_t *options)
{
    if (options == nullptr) {
        errno = EINVAL;
        return -1;
    }
    g_state.init_calls.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_state.mu);
    ReadEnv("UBS_CONNECTS_MODE", g_state.seen_conn_mode, g_state.seen_conn_mode_val);
    ReadEnv("UBS_DEV_NAME", g_state.seen_dev_name, g_state.seen_dev_name_val);
    ReadEnv("UBS_DEV_EID_INDEX", g_state.seen_dev_eid, g_state.seen_dev_eid_val);
    g_state.native_tcp_requested = (options->allowed_protocol == UBS_PROTOCOL_TCP);
    return 0;
}

int MockUbsocketListen(int fd, int backlog)
{
    const int rc = ock::ubs::LibcApi::listen(fd, backlog);
    if (rc == 0) {
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            g_state.listen_fd = fd;
            g_state.server_ready.fetch_add(1, std::memory_order_release);
        }
        g_state.ready_cv.notify_all();
    }
    return rc;
}

int MockUbsocketAccept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (g_state.accept_permanent_errno != 0) {
            errno = g_state.accept_permanent_errno;
            return -1;
        }
        if (g_state.accept_transient_econnreset > 0) {
            --g_state.accept_transient_econnreset;
            errno = ECONNRESET;
            return -1;
        }
    }
    return ock::ubs::LibcApi::accept(fd, addr, addrlen);
}

int MockUbsocketEpollCtl(int epfd, int op, int fd, struct epoll_event *event)
{
    if (op == EPOLL_CTL_ADD) {
        const int n = g_state.epoll_add_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (g_state.fail_epoll_add_on_n > 0 && n == g_state.fail_epoll_add_on_n) {
            errno = ENOMEM;
            return -1;
        }
    }
    return ock::ubs::LibcApi::epoll_ctl(epfd, op, fd, event);
}

void ClearFdState(int fd)
{
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.fd_fallback_tcp.erase(fd);
    g_state.fd_pending_so_error.erase(fd);
}

int HookLibcSocket(int domain, int type, int protocol)
{
    const int real_domain = (domain == AF_SMC) ? AF_INET : domain;
    const int fd = g_state.orig_socket(real_domain, type, protocol);
    if (fd >= 0) {
        ClearFdState(fd);
    }
    return fd;
}

int HookLibcClose(int fd)
{
    ClearFdState(fd);
    return g_state.orig_close(fd);
}

int HookLibcConnect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    const int n = g_state.connect_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    bool force_sync = false;
    bool is_native_tcp = false;
    int ub_err = 0;
    int immediate_err = 0;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (g_state.fallback_on_n > 0 && n == g_state.fallback_on_n) {
            g_state.fd_fallback_tcp.insert(fd);
        }
        force_sync = g_state.sync_connect || (g_state.sync_on_n > 0 && n == g_state.sync_on_n);
        is_native_tcp = g_state.native_tcp_requested;
        ub_err = g_state.ub_handshake_error_errno;
        immediate_err = g_state.immediate_connect_errno;
    }

    if (immediate_err != 0) {
        errno = immediate_err;
        return -1;
    }

    if (force_sync) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        }
        const int rc = g_state.orig_connect(fd, addr, addrlen);
        const int saved = errno;
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags);
        }
        errno = saved;
        return rc;
    }

    const int rc = g_state.orig_connect(fd, addr, addrlen);
    const bool in_progress = (rc < 0 && errno == EINPROGRESS);
    if ((rc == 0 || in_progress) && !is_native_tcp) {
        if (ub_err != 0) {
            /* TCP succeeded/started (kernel SO_ERROR == 0), UB handshake failed with ub_err. */
            std::lock_guard<std::mutex> lk(g_state.mu);
            g_state.fd_pending_so_error[fd] = ub_err;
        }
        errno = EINPROGRESS;
        return -1;
    }
    return rc;
}

int MockUbsocketGetsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (level == static_cast<int>(UbsocketLevel::SOL_UB)) {
        g_state.sol_ub_calls.fetch_add(1, std::memory_order_relaxed);
        bool is_native_tcp = false;
        bool is_fallback_tcp = false;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            is_native_tcp = g_state.native_tcp_requested;
            is_fallback_tcp = (g_state.fd_fallback_tcp.find(fd) != g_state.fd_fallback_tcp.end());
        }
        if (is_native_tcp) {
            return g_state.orig_getsockopt(fd, level, optname, optval, optlen);
        }
        if (optname == static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL)) {
            if (optval == nullptr || optlen == nullptr || *optlen < static_cast<socklen_t>(sizeof(int))) {
                errno = EINVAL;
                return -1;
            }
            const int proto = is_fallback_tcp ? static_cast<int>(UbsocketProtocol::TCP) :
                                                static_cast<int>(UbsocketProtocol::URMA);
            std::memcpy(optval, &proto, sizeof(int));
            *optlen = sizeof(int);
            return 0;
        }
        errno = EINVAL;
        return -1;
    }

    if (level == SOL_SOCKET && optname == SO_ERROR) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        const bool valid_out =
            (optval != nullptr && optlen != nullptr && *optlen >= static_cast<socklen_t>(sizeof(int)));
        if (g_state.force_zero_so_error && valid_out) {
            const int zero = 0;
            std::memcpy(optval, &zero, sizeof(int));
            *optlen = sizeof(int);
            return 0;
        }
        auto it = g_state.fd_pending_so_error.find(fd);
        if (it != g_state.fd_pending_so_error.end() && it->second != 0 && valid_out) {
            const int pending_err = it->second;
            it->second = 0; /* POSIX SO_ERROR clear-on-read */
            std::memcpy(optval, &pending_err, sizeof(int));
            *optlen = sizeof(int);
            return 0;
        }
    }

    return g_state.orig_getsockopt(fd, level, optname, optval, optlen);
}

int HookLibcEpollCreate1Fault(int flags)
{
    const int n = g_state.epoll_create_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (g_state.fail_epoll_create_on_n > 0 && n == g_state.fail_epoll_create_on_n) {
            errno = EMFILE;
            return -1;
        }
    }
    return g_state.orig_epoll_create1(flags);
}

int PickFreePort()
{
    const int base = 22000 + static_cast<int>(getpid() % 20000);
    for (int port = base; port < 65000; ++port) {
        ScopedFd fd(::socket(AF_INET, SOCK_STREAM, 0));
        if (fd.Get() < 0) {
            continue;
        }
        int opt = 1;
        (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::bind(fd.Get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
            return port;
        }
    }
    return 25001;
}

template <typename Pred>
bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

int RunConnecting(const golden::ParamMap &params)
{
    golden::SubCommandConnecting cmd("conn", params);
    return cmd.Execute();
}
} // namespace

/*
 * Thread-safe linker --wrap hooks for ubsocket_* C APIs called by golden_cmd_connecting.cpp.
 * Avoids mockcpp ProcStub::result data races when client/server threads call ubsocket_getsockopt
 * or ubsocket_epoll_ctl concurrently.
 */
extern "C" {
int __real_ubsocket_init(u_init_options_t *options);
void __real_ubsocket_uninit();
void *__real_ubsocket_iobuf_allocate(size_t size, uint32_t flags);
int __real_ubsocket_listen(int fd, int backlog);
int __real_ubsocket_accept(int fd, struct sockaddr *addr, socklen_t *addrlen);
int __real_ubsocket_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
int __real_ubsocket_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen);

int __wrap_ubsocket_init(u_init_options_t *options)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_init(options);
    }
    return MockUbsocketInit(options);
}

void __wrap_ubsocket_uninit()
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        __real_ubsocket_uninit();
    }
}

void *__wrap_ubsocket_iobuf_allocate(size_t size, uint32_t flags)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_iobuf_allocate(size, flags);
    }
    return nullptr;
}

int __wrap_ubsocket_listen(int fd, int backlog)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_listen(fd, backlog);
    }
    return MockUbsocketListen(fd, backlog);
}

int __wrap_ubsocket_accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_accept(fd, addr, addrlen);
    }
    return MockUbsocketAccept(fd, addr, addrlen);
}

int __wrap_ubsocket_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_epoll_ctl(epfd, op, fd, event);
    }
    return MockUbsocketEpollCtl(epfd, op, fd, event);
}

int __wrap_ubsocket_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (!g_state.wrap_active.load(std::memory_order_acquire)) {
        return __real_ubsocket_getsockopt(fd, level, optname, optval, optlen);
    }
    return MockUbsocketGetsockopt(fd, level, optname, optval, optlen);
}
} // extern "C"

class GoldenCmdConnectingTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        for (const char *name : kConnEnvNames) {
            SavedEnv &saved = saved_env_[name];
            ReadEnv(name, saved.present, saved.value);
        }
        ClearConnEnv();

        (void)sigaction(SIGINT, nullptr, &saved_sigint_);
        (void)sigaction(SIGTERM, nullptr, &saved_sigterm_);
        sig_saved_ = true;

        saved_log_level_ = ock::ubs::Logger::Instance().GetLogLevel();
        ock::ubs::Logger::Instance().SetLogLevel(ock::ubs::LEVEL_ERR);

        ASSERT_EQ(ock::ubs::UBS_OK, ock::ubs::LibcApi::Load());
        saved_native_tcp_ = ock::ubs::GlobalSetting::UBS_NATIVE_TCP_MODE;
        ock::ubs::GlobalSetting::UBS_NATIVE_TCP_MODE = true;

        g_state.Reset();
        g_state.orig_socket = ock::ubs::LibcApi::socket_ptr;
        g_state.orig_connect = ock::ubs::LibcApi::connect_ptr;
        g_state.orig_getsockopt = ock::ubs::LibcApi::getsockopt_ptr;
        g_state.orig_close = ock::ubs::LibcApi::close_ptr;
        g_state.orig_epoll_create1 = ock::ubs::LibcApi::epoll_create1_ptr;
        hooks_installed_ = true;

        ock::ubs::LibcApi::socket_ptr = HookLibcSocket;
        ock::ubs::LibcApi::connect_ptr = HookLibcConnect;
        ock::ubs::LibcApi::close_ptr = HookLibcClose;
        g_state.wrap_active.store(true, std::memory_order_release);
    }

    void TearDown() override
    {
        /* Stop and join server first so no worker/server thread runs while restoring hooks. */
        (void)StopServer();
        g_state.wrap_active.store(false, std::memory_order_release);

        if (hooks_installed_) {
            ock::ubs::LibcApi::socket_ptr = g_state.orig_socket;
            ock::ubs::LibcApi::connect_ptr = g_state.orig_connect;
            ock::ubs::LibcApi::getsockopt_ptr = g_state.orig_getsockopt;
            ock::ubs::LibcApi::close_ptr = g_state.orig_close;
            ock::ubs::LibcApi::epoll_create1_ptr = g_state.orig_epoll_create1;
            hooks_installed_ = false;
        }

        ock::ubs::GlobalSetting::UBS_NATIVE_TCP_MODE = saved_native_tcp_;
        ock::ubs::Logger::Instance().SetLogLevel(saved_log_level_);

        if (sig_saved_) {
            (void)sigaction(SIGINT, &saved_sigint_, nullptr);
            (void)sigaction(SIGTERM, &saved_sigterm_, nullptr);
            sig_saved_ = false;
        }

        for (const auto &entry : saved_env_) {
            if (entry.second.present) {
                setenv(entry.first.c_str(), entry.second.value.c_str(), 1);
            } else {
                unsetenv(entry.first.c_str());
            }
        }
        g_state.Reset();
    }

    bool StartServer(const golden::ParamMap &params, std::chrono::milliseconds timeout = kDefaultServerTimeout)
    {
        (void)StopServer();
        {
            std::lock_guard<std::mutex> lk(server_mu_);
            server_rc_ = -1;
            server_exited_ = false;
        }
        g_state.server_ready.store(0, std::memory_order_release);

        server_thread_ = std::thread([this, params]() {
            const int rc = RunConnecting(params);
            {
                std::lock_guard<std::mutex> lk(server_mu_);
                server_rc_ = rc;
                server_exited_ = true;
            }
            server_cv_.notify_all();
            g_state.ready_cv.notify_all();
        });

        std::unique_lock<std::mutex> lk(g_state.mu);
        const bool woke = g_state.ready_cv.wait_for(lk, timeout, [&]() {
            if (g_state.server_ready.load(std::memory_order_acquire) > 0) {
                return true;
            }
            std::lock_guard<std::mutex> slk(server_mu_);
            return server_exited_;
        });
        lk.unlock();

        if (woke && g_state.server_ready.load(std::memory_order_acquire) > 0) {
            return true;
        }
        (void)StopServer();
        return false;
    }

    bool WaitForServerExit(std::chrono::milliseconds timeout = kDefaultServerTimeout)
    {
        std::unique_lock<std::mutex> lk(server_mu_);
        const bool exited = server_cv_.wait_for(lk, timeout, [&]() { return server_exited_; });
        lk.unlock();
        if (exited && server_thread_.joinable()) {
            server_thread_.join();
        }
        return exited;
    }

    bool StopServer(std::chrono::milliseconds timeout = kDefaultServerTimeout)
    {
        if (!server_thread_.joinable()) {
            return true;
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock<std::mutex> lk(server_mu_);
        while (!server_exited_ && std::chrono::steady_clock::now() < deadline) {
            if (g_state.server_ready.load(std::memory_order_acquire) > 0) {
                /* Signal the server thread directly so epoll_wait wakes with EINTR immediately. */
                (void)pthread_kill(server_thread_.native_handle(), SIGTERM);
            }
            (void)server_cv_.wait_for(lk, std::chrono::milliseconds(20), [&]() { return server_exited_; });
        }
        const bool exited = server_exited_;
        lk.unlock();
        if (!exited && g_state.server_ready.load(std::memory_order_acquire) > 0) {
            (void)pthread_kill(server_thread_.native_handle(), SIGTERM);
        }
        server_thread_.join();
        return exited;
    }

    int ServerRc() const
    {
        std::lock_guard<std::mutex> lk(server_mu_);
        return server_rc_;
    }

private:
    std::map<std::string, SavedEnv> saved_env_;
    mutable std::mutex server_mu_;
    std::condition_variable server_cv_;
    std::thread server_thread_;
    int server_rc_ = -1;
    bool server_exited_ = false;

    bool hooks_installed_ = false;
    bool saved_native_tcp_ = false;
    int saved_log_level_ = ock::ubs::LEVEL_INFO;
    bool sig_saved_ = false;
    struct sigaction saved_sigint_{};
    struct sigaction saved_sigterm_{};
};

TEST_F(GoldenCmdConnectingTest, HelpAndParamValidation)
{
    {
        FdStdoutCapture cap;
        const int rc = RunConnecting({{"-h", ""}});
        const std::string out = cap.ReadAndRestore();
        EXPECT_EQ(0, rc);
        EXPECT_NE(std::string::npos, out.find("--thread-count"));
        EXPECT_EQ(std::string::npos, out.find("--epoll-count"));
    }

    const int init_before = g_state.init_calls.load();
    {
        FdStdoutCapture cap;
        const int rc_ip = RunConnecting({{"role", "client"}, {"ip", "999.1.1.1"}, {"port", "20001"}});
        const int rc_unknown_epoll =
            RunConnecting({{"role", "client"}, {"ip", "127.0.0.1"}, {"port", "20001"}, {"epoll-count", "1"}});
        const int rc_thread_zero =
            RunConnecting({{"role", "client"}, {"ip", "127.0.0.1"}, {"port", "20001"}, {"thread-count", "0"}});
        for (const char *eid : {"-1", "257", "abc"}) {
            InitOnlyConnecting cmd(
                "conn", {{"role", "client"}, {"ip", "127.0.0.1"}, {"port", "20001"}, {"device-eid-index", eid}});
            EXPECT_NE(0, cmd.Execute()) << eid;
        }
        (void)cap.ReadAndRestore();

        EXPECT_NE(0, rc_ip);
        EXPECT_NE(0, rc_unknown_epoll);
        EXPECT_NE(0, rc_thread_zero);
    }
    EXPECT_EQ(init_before, g_state.init_calls.load());
}

TEST_F(GoldenCmdConnectingTest, DeviceArgs_PassThroughToEnvAndOverridePresetEnv)
{
    const auto check = [](const golden::ParamMap &deviceArgs, const char *presetDev, const char *presetEid,
                          const char *expectedDev, const char *expectedEid, const char *expectedNotice) {
        SCOPED_TRACE(::testing::PrintToString(deviceArgs));
        SCOPED_TRACE(::testing::PrintToString(presetDev));
        ClearConnEnv();
        if (presetDev != nullptr) {
            ASSERT_EQ(0, setenv("UBS_DEV_NAME", presetDev, 1));
        }
        if (presetEid != nullptr) {
            ASSERT_EQ(0, setenv("UBS_DEV_EID_INDEX", presetEid, 1));
        }
        golden::ParamMap params = {{"role", "client"}, {"ip", "127.0.0.1"}, {"port", "20001"}};
        params.insert(deviceArgs.begin(), deviceArgs.end());
        const int initBefore = g_state.init_calls.load();
        FdStdoutCapture cap;
        const int rc = InitOnlyConnecting("conn", params).Execute();
        const std::string out = cap.ReadAndRestore();

        EXPECT_EQ(0, rc);
        ASSERT_EQ(initBefore + 1, g_state.init_calls.load());
        EXPECT_STREQ(expectedDev, g_state.seen_dev_name ? g_state.seen_dev_name_val.c_str() : nullptr);
        EXPECT_STREQ(expectedEid, g_state.seen_dev_eid ? g_state.seen_dev_eid_val.c_str() : nullptr);
        EXPECT_STREQ(expectedDev, std::getenv("UBS_DEV_NAME"));
        EXPECT_STREQ(expectedEid, std::getenv("UBS_DEV_EID_INDEX"));
        if (expectedNotice != nullptr) {
            EXPECT_NE(std::string::npos, out.find(expectedNotice)) << out;
        }
    };

    check({{"device-name", "udmac0"}}, nullptr, nullptr, "udmac0", nullptr,
          "Notice: effective device source: UBS_DEV_NAME=udmac0.");
    check({{"device-name", "udmac0"}, {"device-eid-index", "2"}}, nullptr, nullptr, "udmac0", "2",
          "Notice: effective device source: UBS_DEV_NAME=udmac0, UBS_DEV_EID_INDEX=2.");
    /* CLI flags override pre-existing UBS_DEV_NAME / UBS_DEV_EID_INDEX environment variables. */
    check({{"device-name", "udmac0"}, {"device-eid-index", "2"}}, "preset_dev", "17", "udmac0", "2",
          "Notice: effective device source: UBS_DEV_NAME=udmac0, UBS_DEV_EID_INDEX=2.");
    /* --device-eid-index alone overrides UBS_DEV_EID_INDEX while keeping preset UBS_DEV_NAME. */
    check({{"device-eid-index", "2"}}, "preset_dev", "17", "preset_dev", "2",
          "Notice: effective device source: UBS_DEV_NAME=preset_dev, UBS_DEV_EID_INDEX=2.");
    /* --device-eid-index without any device name still writes env, warns, and keeps auto discovery. */
    check({{"device-eid-index", "2"}}, nullptr, nullptr, nullptr, "2",
          "Notice: --device-eid-index requires --device-name or UBS_DEV_NAME; effective device source: automatic "
          "device discovery.");
    for (const char *eid : {"0", "256"}) {
        const std::string expectedNotice =
            std::string("Notice: effective device source: UBS_DEV_NAME=udmac0, UBS_DEV_EID_INDEX=") + eid + ".";
        check({{"device-name", "udmac0"}, {"device-eid-index", eid}}, nullptr, nullptr, "udmac0", eid,
              expectedNotice.c_str());
    }
    /* Without CLI flags, an explicit UBS_DEV_NAME env still logs the effective device source. */
    check({}, "udmac1d1e2", "0", "udmac1d1e2", "0",
          "Notice: effective device source: UBS_DEV_NAME=udmac1d1e2, UBS_DEV_EID_INDEX=0.");
}

TEST_F(GoldenCmdConnectingTest, ServerBindAnyAddress_PrintsPlaceholderClientIpAndNoReusePort)
{
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer(
        {{"role", "server"}, {"ip", "0.0.0.0"}, {"port", port}, {"device-name", "udmac0"}, {"device-eid-index", "1"}}));

    int reuseAddr = 0;
    int reusePort = -1;
    socklen_t len = sizeof(int);
    EXPECT_EQ(0, g_state.orig_getsockopt(g_state.listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuseAddr, &len));
    EXPECT_NE(0, reuseAddr);
    EXPECT_EQ(0, g_state.orig_getsockopt(g_state.listen_fd, SOL_SOCKET, SO_REUSEPORT, &reusePort, &len));
    EXPECT_EQ(0, reusePort);
    EXPECT_TRUE(StopServer());
    const std::string out = cap.ReadAndRestore();
    EXPECT_EQ(0, ServerRc());
    EXPECT_NE(std::string::npos, out.find("--ip=<SERVER_IP> --port=" + port));
    EXPECT_EQ(std::string::npos, out.find("--ip=0.0.0.0"));
    EXPECT_EQ(std::string::npos, out.find("--device-name="));
    EXPECT_EQ(std::string::npos, out.find("--device-eid-index="));
    EXPECT_EQ(std::string::npos, out.find("--epoll-count="));
}

TEST_F(GoldenCmdConnectingTest, ClientConnectImmediateError_RecordsFirstErrorAndFails)
{
    g_state.immediate_connect_errno = ECONNREFUSED;
    FdStdoutCapture cap;
    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", "25998"}, {"thread-count", "6"}});
    const std::string out = cap.ReadAndRestore();

    EXPECT_NE(0, cli_rc);
    EXPECT_NE(std::string::npos, out.find("Established (URMA):           0"));
    EXPECT_NE(std::string::npos, out.find("Failed:                       6"));
    EXPECT_NE(std::string::npos, out.find("First error:                  " + std::to_string(ECONNREFUSED)));
}

TEST_F(GoldenCmdConnectingTest, ClientAsyncEpollErrorWithZeroSoError_FailsWithEconnreset)
{
    const std::string unused_port = std::to_string(PickFreePort());
    g_state.force_zero_so_error = true;
    FdStdoutCapture cap;
    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", unused_port}, {"thread-count", "4"}});
    const std::string out = cap.ReadAndRestore();

    EXPECT_NE(0, cli_rc);
    EXPECT_NE(std::string::npos, out.find("Established (URMA):           0"));
    EXPECT_NE(std::string::npos, out.find("Failed:                       4"));
    EXPECT_NE(std::string::npos, out.find("First error:                  " + std::to_string(ECONNRESET)));
}

TEST_F(GoldenCmdConnectingTest, FullAsyncUb_AllAsyncUrma_Succeeds)
{
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "urma_rtp"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "32"}});
    (void)WaitUntil([&]() { return g_state.sol_ub_calls.load(std::memory_order_relaxed) >= 64; }, kDefaultDrainTimeout);
    const bool stopped = StopServer();
    const std::string out = cap.ReadAndRestore();

    EXPECT_EQ(0, cli_rc);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_EQ(nullptr, std::getenv("UBS_DEV_NAME"));
    EXPECT_EQ(nullptr, std::getenv("UBS_DEV_EID_INDEX"));
    EXPECT_FALSE(g_state.seen_dev_name);
    EXPECT_FALSE(g_state.seen_dev_eid);

    EXPECT_NE(std::string::npos, out.find("--ip=127.0.0.1 --port=" + port));
    EXPECT_EQ(std::string::npos, out.find("--ip=<SERVER_IP>"));
    EXPECT_EQ(std::string::npos, out.find("Connect mode:"));
    EXPECT_NE(std::string::npos, out.find("Client threads:               32"));
    EXPECT_NE(std::string::npos, out.find("Established (URMA):           32"));
    EXPECT_NE(std::string::npos, out.find("  - via epoll (async):        32"));
    EXPECT_NE(std::string::npos, out.find("  - immediate (sync):         0"));
    EXPECT_NE(std::string::npos, out.find("TCP fallback:                 0"));
    EXPECT_NE(std::string::npos, out.find("total_accepted=32, urma=32, tcp=0, register_failed=0"));
}

TEST_F(GoldenCmdConnectingTest, FullAsyncUb_SyncFallback_Fails)
{
    /* Case A: all 8 fall back to sync URMA connect -> MUST fail under full_async + ub */
    {
        const std::string port = std::to_string(PickFreePort());
        FdStdoutCapture cap;
        ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

        g_state.sync_connect = true;
        const int cli_rc = RunConnecting(
            {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "8"}});
        const bool stopped = StopServer();
        const std::string out = cap.ReadAndRestore();

        EXPECT_NE(0, cli_rc);
        EXPECT_TRUE(stopped);
        EXPECT_EQ(0, ServerRc());
        EXPECT_NE(std::string::npos, out.find("Async check:"));
        EXPECT_NE(std::string::npos, out.find("FAILED (8 connections fell back to sync connect)"));
    }

    /* Case B: 1 of 16 falls back to sync URMA connect -> MUST fail under full_async + ub */
    {
        const std::string port = std::to_string(PickFreePort());
        FdStdoutCapture cap;
        ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

        g_state.sync_connect = false;
        g_state.sync_on_n = 7;
        g_state.connect_calls.store(0, std::memory_order_relaxed);
        const int cli_rc = RunConnecting(
            {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "16"}});
        const bool stopped = StopServer();
        const std::string out = cap.ReadAndRestore();

        EXPECT_NE(0, cli_rc);
        EXPECT_TRUE(stopped);
        EXPECT_EQ(0, ServerRc());
        EXPECT_NE(std::string::npos, out.find("FAILED (1 connections fell back to sync connect)"));
    }
}

TEST_F(GoldenCmdConnectingTest, FullAsyncUb_TcpConnectedUbHandshakeTimeout_Fails)
{
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    /* TCP succeeds & stays writable, UBS_OPT_PROTOCOL still says URMA, but SO_ERROR reports ETIMEDOUT */
    g_state.ub_handshake_error_errno = ETIMEDOUT;
    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "8"}});
    const bool stopped = StopServer();
    const std::string out = cap.ReadAndRestore();

    EXPECT_NE(0, cli_rc);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_NE(std::string::npos, out.find("Established (URMA):           0"));
    EXPECT_NE(std::string::npos, out.find("Failed:                       8"));
    EXPECT_NE(std::string::npos, out.find("First error:                  " + std::to_string(ETIMEDOUT)));
}

TEST_F(GoldenCmdConnectingTest, FullAsyncUb_SilentTcpFallback_Fails)
{
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    g_state.fallback_on_n = 5;
    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "16"}});
    const bool stopped = StopServer();
    const std::string out = cap.ReadAndRestore();

    EXPECT_NE(0, cli_rc);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_NE(std::string::npos, out.find("TCP fallback:                 1"));
}

TEST_F(GoldenCmdConnectingTest, ConnMode_ForcedToFullAsyncForUbAndUntouchedForTcp)
{
    /* UB mode always forces UBS_CONNECTS_MODE=full_async before ubsocket_init() regardless of preset env. */
    for (const char *role : {"client", "server"}) {
        for (const char *protocol : {"ub", "urma_rtp"}) {
            for (const char *mode :
                 {static_cast<const char *>(nullptr), "", "sync", "half_async", "invalid", "full_async"}) {
                SCOPED_TRACE(::testing::Message()
                             << role << " " << protocol << " mode=" << ::testing::PrintToString(mode));
                ClearConnEnv();
                if (mode != nullptr) {
                    ASSERT_EQ(0, setenv("UBS_CONNECTS_MODE", mode, 1));
                }
                const int init_before = g_state.init_calls.load();
                FdStdoutCapture cap;
                const int rc =
                    InitOnlyConnecting("conn",
                                       {{"role", role}, {"protocol", protocol}, {"ip", "127.0.0.1"}, {"port", "20001"}})
                        .Execute();
                (void)cap.ReadAndRestore();
                EXPECT_EQ(0, rc);
                ASSERT_EQ(init_before + 1, g_state.init_calls.load());
                EXPECT_TRUE(g_state.seen_conn_mode);
                EXPECT_EQ("full_async", g_state.seen_conn_mode_val);
                EXPECT_STREQ("full_async", std::getenv("UBS_CONNECTS_MODE"));
            }
        }
    }

    /* Pure TCP control mode leaves UBS_CONNECTS_MODE untouched and allows synchronous completion. */
    ClearConnEnv();
    ASSERT_EQ(0, setenv("UBS_CONNECTS_MODE", "sync", 1));
    g_state.sync_connect = true;
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "tcp"}, {"ip", "127.0.0.1"}, {"port", port}}));
    const int tcp_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "tcp"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "4"}});
    const bool stopped = StopServer();
    (void)cap.ReadAndRestore();
    EXPECT_EQ(0, tcp_rc);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_TRUE(g_state.seen_conn_mode);
    EXPECT_EQ("sync", g_state.seen_conn_mode_val);
    EXPECT_STREQ("sync", std::getenv("UBS_CONNECTS_MODE"));
}

TEST_F(GoldenCmdConnectingTest, PureTcpMode_SkipsSolUbAndSucceeds)
{
    const std::string port = std::to_string(PickFreePort());
    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "tcp"}, {"ip", "127.0.0.1"}, {"port", port}}));

    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "tcp"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "8"}});
    const bool stopped = StopServer();
    (void)cap.ReadAndRestore();

    EXPECT_EQ(0, cli_rc);
    EXPECT_EQ(0, g_state.sol_ub_calls.load());
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
}

TEST_F(GoldenCmdConnectingTest, WorkerEpollCreateFailure_AbortsCleanly)
{
    g_state.fail_epoll_create_on_n = 3;
    ock::ubs::LibcApi::epoll_create1_ptr = HookLibcEpollCreate1Fault;

    FdStdoutCapture cap;
    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", "25999"}, {"thread-count", "8"}});
    const std::string out = cap.ReadAndRestore();

    EXPECT_NE(0, cli_rc);
    EXPECT_NE(std::string::npos, out.find("Failed to create client ubsocket_epoll instance"));
    EXPECT_NE(std::string::npos, out.find("fs.epoll.max_user_instances"));
}

TEST_F(GoldenCmdConnectingTest, ServerAccept_EconnresetRetriesAndContinues)
{
    const std::string port = std::to_string(PickFreePort());
    g_state.accept_transient_econnreset = 2;

    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    const int cli_rc = RunConnecting(
        {{"role", "client"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}, {"thread-count", "8"}});
    (void)WaitUntil([&]() { return g_state.sol_ub_calls.load(std::memory_order_relaxed) >= 16; }, kDefaultDrainTimeout);
    const bool stopped = StopServer();
    const std::string out = cap.ReadAndRestore();

    EXPECT_EQ(0, cli_rc);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_EQ(0, g_state.accept_transient_econnreset);
    EXPECT_NE(std::string::npos, out.find("total_accepted=8, urma=8, tcp=0, register_failed=0"));
}

TEST_F(GoldenCmdConnectingTest, ServerAccept_EmfileExitsNonZero)
{
    const int port_num = PickFreePort();
    const std::string port = std::to_string(port_num);
    g_state.accept_permanent_errno = EMFILE;

    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    ScopedFd probe(::socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_GE(probe.Get(), 0);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port_num));
    ASSERT_EQ(1, inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr));
    ASSERT_EQ(0, g_state.orig_connect(probe.Get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)))
        << "probe connect failed, errno=" << errno;

    const bool exited = WaitForServerExit(kDefaultServerTimeout);
    if (!exited) {
        (void)StopServer();
    }
    probe.Reset();
    const std::string out = cap.ReadAndRestore();

    ASSERT_TRUE(exited);
    EXPECT_EQ(-EMFILE, ServerRc());
    EXPECT_NE(std::string::npos, out.find("Server accept failed permanently"));
}

TEST_F(GoldenCmdConnectingTest, ServerEpollRegisterFailure_CountsConsistently)
{
    const int port_num = PickFreePort();
    const std::string port = std::to_string(port_num);
    /* 1st epoll_ctl(ADD) is listen_fd, 2nd is the first accepted client fd (fail it). */
    g_state.fail_epoll_add_on_n = 2;

    FdStdoutCapture cap;
    ASSERT_TRUE(StartServer({{"role", "server"}, {"protocol", "ub"}, {"ip", "127.0.0.1"}, {"port", port}}));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port_num));
    ASSERT_EQ(1, inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr));

    ScopedFd clients[4];
    for (ScopedFd &client : clients) {
        client.Reset(::socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GE(client.Get(), 0);
        ASSERT_EQ(0, g_state.orig_connect(client.Get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)))
            << "client connect failed, errno=" << errno;
    }

    (void)WaitUntil([&]() { return g_state.sol_ub_calls.load(std::memory_order_relaxed) >= 3; }, kDefaultDrainTimeout);
    const bool stopped = StopServer();
    for (ScopedFd &client : clients) {
        client.Reset();
    }
    const std::string out = cap.ReadAndRestore();

    EXPECT_TRUE(stopped);
    EXPECT_EQ(0, ServerRc());
    EXPECT_NE(std::string::npos, out.find("total_accepted=3, urma=3, tcp=0, register_failed=1"));
}

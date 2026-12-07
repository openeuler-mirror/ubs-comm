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
#include "golden_cmd_pingpong.h"
#include <fcntl.h>
#include <sys/epoll.h>
#include <cstring>

namespace golden {
/***************************/
/* function of sub command pingpong */
void SubCommandPingpong::SetRules() noexcept
{
    param_rules_[PARAM_ROLE] = {PARAM_ROLE, PDT_STR_ENUM, true, "", "client|server", ""};
    param_rules_[PARAM_PROTOCOL] = {PARAM_PROTOCOL, PDT_STR_ENUM, true, "tcp", "tcp|ub", ""};
    param_rules_[PARAM_IP] = {PARAM_IP, PDT_STR, true, "", "", ""};
    param_rules_[PARAM_PORT] = {PARAM_PORT, PDT_INT64, true, 10001L, 10000, 65535, ""};

    example_.push_back("server: " + program + " " + name_ + " --" + PARAM_ROLE + "=server --" + PARAM_PROTOCOL +
                       "=tcp --" + PARAM_IP + "=127.0.0.1 --" + PARAM_PORT + "=10001");
    example_.push_back("client: " + program + " " + name_ + " --" + PARAM_ROLE + "=client --" + PARAM_PROTOCOL +
                       "=tcp --" + PARAM_IP + "=127.0.0.1 --" + PARAM_PORT + "=10001");
}

int SubCommandPingpong::DoParamByRule() noexcept
{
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

int SubCommandPingpong::DoInitialize() noexcept
{
    role_ = param_rules_[PARAM_ROLE].strRule.value;
    protocol_ = param_rules_[PARAM_PROTOCOL].strRule.value;
    ip_ = param_rules_[PARAM_IP].strRule.value;
    port_ = param_rules_[PARAM_PORT].int64Rule.value;

    LOG_DEBUG(*this);

    return InitUbsocket(protocol_);
}

int SubCommandPingpong::DoExecute() noexcept
{
    /* run client and server */
    if (role_ == "client") {
        PPClient client(*this);
        return client.Run();
    } else if (role_ == "server") {
        PPServer server(*this);
        return server.Run();
    }

    std::cout << "Un-reachable path" << std::endl;
    return -1;
}

/* pp client */
PPClient::~PPClient()
{
    if (epoll_fd_ != -1) {
        close(epoll_fd_);
        epoll_fd_ = -1;
    }

    if (fd_ != -1) {
        ubsocket_close(fd_); /* fd 由 ubsocket_socket 创建，必须走 ubsocket_close 摘除注册表项 */
        fd_ = -1;
    }
}
constexpr uint32_t GOLDEN_WAIT_READY_TIMEOUT_US = 1000;
constexpr int32_t GOLDEN_ACCEPT_RETRY_TIMES = 60000; /* 1ms * 60000 = 60s upper bound */
constexpr int32_t GOLDEN_IO_RETRY_TIMES = 60000;     /* 1ms * 60000 = 60s upper bound, same as accept retry */

/*
 * Mirrors brpc's errno discipline (ubiobuf ub_append_from_file_descriptor):
 * when result > 0, consume it and never judge by errno; only when result < 0 and
 * errno is EAGAIN/EINTR, retry with a short poll (bounded by GOLDEN_IO_RETRY_TIMES).
 * Combined with a non-blocking fd (the library's ReadV/WriteV returns once via
 * shortReadAllowed and does no internal wait-retry), this eliminates the issue #1
 * "success but errno still EAGAIN" deadlock.
 * Returns: >0 bytes read; 0 EOF; -1 error/timeout (see errno).
 */
static ssize_t ReadvWithRetry(int fd, struct iovec *iov, int iovcnt)
{
    int32_t retry = 0;
    for (;;) {
        errno = 0;
        ssize_t r = ubsocket_readv(fd, iov, iovcnt);
        if (r >= 0 || (errno != EAGAIN && errno != EINTR)) {
            return r;
        }
        if (++retry >= GOLDEN_IO_RETRY_TIMES) {
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(GOLDEN_WAIT_READY_TIMEOUT_US);
    }
}

/* Write side of the same discipline: returns once expect bytes are written; partial writes or 0 are returned to the caller to judge against the message boundary. */
static ssize_t WritevWithRetry(int fd, struct iovec *iov, int iovcnt, ssize_t expect)
{
    int32_t retry = 0;
    for (;;) {
        errno = 0;
        ssize_t r = ubsocket_writev(fd, iov, iovcnt);
        if (r == expect) {
            return r;
        }
        if (r >= 0) {
            return r;
        }
        if (errno != EAGAIN && errno != EINTR) {
            return r;
        }
        if (++retry >= GOLDEN_IO_RETRY_TIMES) {
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(GOLDEN_WAIT_READY_TIMEOUT_US);
    }
}

int PPClient::Run()
{
    LOG_DEBUG("start to run");

    /* step1: create socket */
    int fd = ubsocket_socket(Func::SocketDomain(cmd_.protocol_), SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERROR("Create socket failed");
        return -errno;
    }
    LOG_DEBUG("created a socket");

    fd_ = fd;

    /* step2: connect */
    struct sockaddr_in serv_addr;
    serv_addr.sin_port = htons(cmd_.port_);
    serv_addr.sin_family = AF_INET;
    inet_pton(AF_INET, cmd_.ip_.c_str(), &serv_addr.sin_addr);
    auto result = ubsocket_connect(fd, (struct sockaddr *)&serv_addr, sizeof(struct sockaddr_in));
    if (result != 0) {
        std::cout << "Connect to '" << cmd_.ip_ << ":" << std::to_string(cmd_.port_) << "' failed\n";
        return result;
    }

    /* Mirror brpc: set the client fd non-blocking so the library's ReadV/WriteV returns once
     * via shortReadAllowed (EAGAIN is handed back to the caller to poll), with no internal
     * wait-retry, removing the issue #1 source of stale errno. connect already completed on a
     * blocking fd, so EINPROGRESS need not be handled. */
    if (SetNonBlocking(fd) < 0) {
        LOG_ERROR("set client fd non-blocking failed, errno: " << errno);
        return -errno;
    }

    /* Note: this used to create and register the fd with epoll, but PPClient never calls
     * epoll_wait, so it was dead code and has been removed; non-blocking I/O is driven directly
     * by ReadvWithRetry/WritevWithRetry. */

    constexpr size_t PING_LEN = 4;      /* "ping" payload length */
    constexpr size_t PONG_LEN = 4;      /* "pong" payload length (expected by receiver) */
    constexpr size_t PONG_BUF_LEN = 10; /* receive buffer, must be >= PONG_LEN */
    /* pp messages are small 4-10B packets that always take the inline path, so pooled registered memory is unnecessary; use heap allocation uniformly. */
    MsgBufGuard pingBuf(PING_LEN, false);
    MsgBufGuard pongBuf(PONG_BUF_LEN, false);
    if (pingBuf.Get() == nullptr || pongBuf.Get() == nullptr) {
        std::cout << "Allocate ping/pong buffer failed" << std::endl;
        return -1;
    }
    memcpy(pingBuf.Get(), "ping", PING_LEN);

    struct iovec send_data[1];
    send_data[0].iov_base = pingBuf.Get();
    send_data[0].iov_len = PING_LEN;
    ssize_t expect_send_len = PING_LEN;

    struct iovec recv_data[1];
    recv_data[0].iov_base = pongBuf.Get();
    recv_data[0].iov_len = PONG_BUF_LEN;

    int i = 0;
    auto time_start = Func::TimeUs();
    while (i++ < cmd_.loop_times) {
        result = WritevWithRetry(fd, send_data, 1, expect_send_len);
        LOG_DEBUG("send data " << std::string(static_cast<const char *>(pingBuf.Get()), PING_LEN) << ", "
                               << send_data[0].iov_len << ", result " << result);
        if (result != expect_send_len) {
            std::cout << "Write 'ping' to server failed, result " << result << " errno " << errno << std::endl;
            return result < 0 ? -errno : -1;
        }
        LOG_DEBUG("write ping successfully");
        result = ReadvWithRetry(fd, recv_data, 1);
        if (result != static_cast<ssize_t>(PONG_LEN)) {
            /* 0 = peer closed (EOF); short or oversized reads are protocol errors and must not be silently treated as success. */
            std::cout << "Read 'pong' from server failed, result " << result << " errno " << errno << std::endl;
            return result < 0 ? -errno : -1;
        }
        LOG_DEBUG("read pong successfully");
    }

    auto time_end = Func::TimeUs();

    std::cout << "Pingpong client finished successfully after " << cmd_.loop_times << " times pingpong" << std::endl;
    std::cout << "- loop times:\t" << cmd_.loop_times << std::endl;
    std::cout << "- cost time:\t" << (time_end - time_start) << "us" << std::endl;

    return 0;
}

/* pp server */
PPServer::~PPServer()
{
    if (epoll_fd_ != -1) {
        close(epoll_fd_);
        epoll_fd_ = -1;
    }

    if (fd_ != -1) {
        ubsocket_close(fd_); /* fd 由 ubsocket_socket 创建，必须走 ubsocket_close 摘除注册表项 */
        fd_ = -1;
    }

    if (client_fd_ != -1) {
        ubsocket_close(client_fd_); /* accept 得到的 fd 必须走 ubsocket_close 摘除注册表项 */
        client_fd_ = -1;
    }
}

int PPServer::Run()
{
    LOG_DEBUG("start to run");

    /* step1: create socket */
    int fd = ubsocket_socket(Func::SocketDomain(cmd_.protocol_), SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERROR("Create socket failed");
        return -errno;
    }
    LOG_DEBUG("created a socket");

    fd_ = fd;

    /* The listen fd must be non-blocking: in async establishment mode ubsocket_accept() returns
     * EAGAIN after submitting a background task, so accept must be called repeatedly in a retry
     * loop to pop ready connections from ready_queue; a blocking fd would hang in the underlying
     * raw accept waiting for the next new connection. */
    if (SetNonBlocking(fd_) < 0) {
        LOG_ERROR("set listen fd non-blocking failed, errno: " << errno);
        return -errno;
    }

    int opt = 1;
    struct sockaddr_in address {
    };
    ubsocket_setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    ubsocket_setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

    address.sin_family = AF_INET;
    address.sin_port = htons(cmd_.port_);
    inet_pton(AF_INET, cmd_.ip_.c_str(), &address.sin_addr);

    /* step2: bind and listen */
    ubsocket_bind(fd_, (struct sockaddr *)&address, sizeof(address));
    auto result = ubsocket_listen(fd_, 3);
    if (result < 0) {
        std::cout << "Listen at '" << cmd_.ip_ << ":" << cmd_.port_ << "' failed, errnor " << errno;
        return -errno;
    }

    LOG_DEBUG("listen at '" << cmd_.ip_ << ":" << cmd_.port_ << "'");

    /* Register the listen fd into epoll (EPOLLIN|EPOLLET, same as pp-epoll):
     * in async establishment mode InitWakeupEvent() obtains epoll_fd via GetSocketEpollMapper to
     * initialize wakeup_event_; without registration every accept completion would emit the
     * "WakeUpReadyEventFd not initialized" warning (issue #5). The same epoll is reused for the
     * accepted client fd (EPOLLOUT). */
    epoll_fd_ = ubsocket_epoll_create(1024 * 1024);
    if (epoll_fd_ < 0) {
        LOG_ERROR("create epollFd error, ret: '" << epoll_fd_ << ", errno: " << errno);
        return -errno;
    }
    LOG_INFO("create epollFd success, fd: '" << epoll_fd_);
    epoll_event listen_evt;
    listen_evt.events = EPOLLIN | EPOLLET;
    listen_evt.data.fd = fd_;
    if (ubsocket_epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd_, &listen_evt) < 0) {
        LOG_ERROR("ubsocket_epoll_ctl add listen fd error, errno: " << errno);
        return -errno;
    }

    /* step3: accept one client */
    struct sockaddr_in client_address {
    };
    socklen_t addr_len = sizeof(client_address);
    /*
     * In half/full async establishment mode, ubsocket_accept() deliberately returns -1 + EAGAIN
     * after submitting a background establishment task; only a later accept call pops the
     * established UB connection fd from ready_queue. We must retry before accept completes rather
     * than failing immediately, otherwise an early uninit lets the background task access already
     * released urma resources (SelectJfc: NO jfc created). In SYNC mode accept returns the fd
     * directly and the loop exits on the first round.
     */
    int32_t accept_retry = 0;
    do {
        client_fd_ =
            ubsocket_accept(fd_, static_cast<struct sockaddr *>(static_cast<void *>(&client_address)), &addr_len);
        if (client_fd_ >= 0) {
            break;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            std::cout << "Accept client failed, errno " << errno << std::endl;
            return -errno;
        }
        usleep(GOLDEN_WAIT_READY_TIMEOUT_US);
    } while (++accept_retry < GOLDEN_ACCEPT_RETRY_TIMES);

    if (client_fd_ < 0) {
        std::cout << "Accept client timed out, no UB connection established within "
                  << static_cast<uint64_t>(GOLDEN_ACCEPT_RETRY_TIMES) * GOLDEN_WAIT_READY_TIMEOUT_US / 1000 << " ms"
                  << std::endl;
        return -1;
    }
    LOG_DEBUG("accepted one");

    /* Mirror brpc: the accepted fd does not inherit the listen fd's O_NONBLOCK (Linux
     * semantics), so it must be set non-blocking separately, making the library's ReadV/WriteV
     * take the shortReadAllowed single-return path and, together with the result-first check,
     * eliminate issue #1. */
    if (SetNonBlocking(client_fd_) < 0) {
        LOG_ERROR("set accepted fd non-blocking failed, errno: " << errno);
        return -errno;
    }

    /* Reuse the created epoll: register the client fd write-ready event (behavior unchanged) */
    epoll_event evt;
    evt.data.u64 = -1;
    evt.events = EPOLLOUT | EPOLLET;
    if (ubsocket_epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, client_fd_, &evt) < 0) {
        LOG_ERROR("ubsocket_epoll_ctl error, errno: " << errno);
        return -errno;
    }

    /* step4: recv and send back */
    constexpr size_t PING_LEN = 4;      /* "ping" payload length (expected by receiver) */
    constexpr size_t PING_BUF_LEN = 10; /* receive buffer, must be >= PING_LEN */
    constexpr size_t PONG_LEN = 4;      /* "pong" payload length */
    /* pp messages are small 4-10B packets that always take the inline path, so pooled registered memory is unnecessary; use heap allocation uniformly. */
    MsgBufGuard pingBuf(PING_BUF_LEN, false);
    MsgBufGuard pongBuf(PONG_LEN, false);
    if (pingBuf.Get() == nullptr || pongBuf.Get() == nullptr) {
        std::cout << "Allocate ping/pong buffer failed" << std::endl;
        return -1;
    }
    memcpy(pongBuf.Get(), "pong", PONG_LEN);

    struct iovec recv_data[1];
    recv_data[0].iov_base = pingBuf.Get();
    recv_data[0].iov_len = PING_BUF_LEN;

    struct iovec send_data[1];
    send_data[0].iov_base = pongBuf.Get();
    send_data[0].iov_len = PONG_LEN;
    ssize_t expect_send_len = PONG_LEN;

    int i = 0;
    while (i++ < cmd_.loop_times) {
        result = ReadvWithRetry(client_fd_, recv_data, 1);
        if (result != static_cast<ssize_t>(PING_LEN)) {
            /* 0 = peer closed (EOF); short or oversized reads are protocol errors and must not be silently treated as success. */
            std::cout << "Read 'ping' from client failed, result " << result << " errno " << errno << std::endl;
            return result < 0 ? -errno : -1;
        }
        LOG_DEBUG("read ping successfully");
        result = WritevWithRetry(client_fd_, send_data, 1, expect_send_len);
        if (result != expect_send_len) {
            std::cout << "Write 'pong' to client failed, result " << result << " errno " << errno << std::endl;
            return result < 0 ? -errno : -1;
        }
        LOG_DEBUG("write pong successfully");
    }

    std::cout << "Pingpong server finished after times pingpong" << std::endl;
    std::cout << "- loop times:\t" << cmd_.loop_times << std::endl;
    return 0;
}
} // namespace golden

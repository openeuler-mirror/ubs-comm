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

#include "cli_server.h"

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "cli_message_buffer.h"
#include "cli_message_header.h"
#include "common/ubsocket_fd_table.h"
#include "common/ubsocket_functions.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_logger.h"
#include "common/ubsocket_profiling.h"
#include "common/ubsocket_scope_exit.h"
#include "core/ubsocket_socket_helper.h"
#include "profiling/ubsocket_prof.h"
#include "stat_collector.h"
#include "stat_counters.h"
#include "under_api/dl_libc_api.h"

namespace ock {
namespace ubs {

namespace {
#ifdef UBSOCKET_UNIT_TEST
constexpr uint32_t LISTENER_SEND_RECV_TIMEOUT_MS = 100;
constexpr int UDS_SEND_RECV_TIMEOUT_S = 1;
#else
constexpr uint32_t LISTENER_SEND_RECV_TIMEOUT_MS = 8000;
constexpr int UDS_SEND_RECV_TIMEOUT_S = 8;
#endif
constexpr int MAX_EPOLL_EVENT_NUM = 32;
constexpr int MAX_EPOLL_FD_NUM = 16;
constexpr size_t UDS_SUN_PATH_NAME_MAX = 32;

const char *IobufError(int error)
{
    switch (error) {
        case EOPNOTSUPP:
            return "the shrink allocator is disabled or unavailable on this backend";
        case ENODEV:
            return "the URMA memory pool is not initialized";
        case EBUSY:
            return "the URMA backend is busy";
        case EINVAL:
            return "invalid iobuf request";
        case EMSGSIZE:
            return "the DFX dump exceeds the CLI response limit";
        default:
            return "could not collect or format the DFX snapshot";
    }
}

class FdGuard {
public:
    explicit FdGuard(int fd) : fd_(fd) {}

    ~FdGuard()
    {
        LibcApi::close(fd_);
    }

    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;

private:
    int fd_;
};
} // namespace

std::atomic<CLIServer *> CLIServer::instance_{nullptr};

void CLIServer::Start()
{
    static CLIServer server;
    (void)server;
}

void CLIServer::Stop()
{
    if (auto *server = instance_.load()) {
        server->StopWorker();
    }
}

CLIServer::CLIServer()
{
    auto cleanup = MakeScopeExit([this] { CloseDescriptors(); });
    InitSocket();
    if (InternalEpollEnable() != 0) {
        throw std::runtime_error("Failed to enable internal epoll logic");
    }

    try {
        event_loop_ = std::thread([this] {
            while (running_) {
                Poll();
            }
        });
    } catch (const std::exception &e) {
        UBS_VLOG_ERR("%s", e.what());
        throw std::runtime_error("Failed to launch internal thread for statistics");
    }
    instance_.store(this);
    cleanup.Deactivate();
}

CLIServer::~CLIServer()
{
    StopWorker();
    instance_.store(nullptr);
}

void CLIServer::InitSocket()
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    // The leading byte of sun_path stays zero for an abstract Unix socket.
    const int nameLength =
        snprintf(addr.sun_path + 1, UDS_SUN_PATH_NAME_MAX, "ubscli-%u", static_cast<unsigned>(getpid()));
    if (nameLength < 0 || static_cast<size_t>(nameLength) >= UDS_SUN_PATH_NAME_MAX) {
        throw std::runtime_error("Failed to format the CLI socket name");
    }

    uds_fd_ = LibcApi::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (uds_fd_ < 0) {
        throw std::runtime_error(std::string("Failed to create unix domain socket, ") + Func::Error2Str(errno));
    }
    if (LibcApi::bind(uds_fd_, static_cast<const sockaddr *>(static_cast<const void *>(&addr)), sizeof(addr)) < 0) {
        throw std::runtime_error(std::string("Failed to bind unix domain socket, ") + Func::Error2Str(errno));
    }
    if (LibcApi::listen(uds_fd_, 1) < 0) {
        throw std::runtime_error(std::string("Failed to listen unix domain socket, ") + Func::Error2Str(errno));
    }
}

int CLIServer::InternalEpollEnable()
{
    epoll_fd_ = LibcApi::epoll_create(MAX_EPOLL_FD_NUM);
    if (epoll_fd_ < 0) {
        UBS_VLOG_ERR("Failed to create epoll file descriptor");
        return -1;
    }

    wakeup_fd_ = CreateHighEventFd();
    if (wakeup_fd_ < 0) {
        UBS_VLOG_ERR("Failed to create wakeup event file descriptor");
        return -1;
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = wakeup_fd_;
    if (LibcApi::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &event) != 0) {
        UBS_VLOG_ERR("Failed to add epoll event for wakeup event file descriptor");
        return -1;
    }
    event.data.fd = uds_fd_;
    if (LibcApi::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, uds_fd_, &event) != 0) {
        UBS_VLOG_ERR("Failed to add epoll control event, %s", Func::Error2Str(errno));
        return -1;
    }
    return 0;
}

void CLIServer::CloseDescriptors() noexcept
{
    for (auto *fd : {&wakeup_fd_, &epoll_fd_, &uds_fd_}) {
        if (*fd >= 0) {
            LibcApi::close(*fd);
            *fd = -1;
        }
    }
}

void CLIServer::StopWorker()
{
    std::lock_guard<std::mutex> stopLock(stop_mutex_);
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        if (!running_.exchange(false)) {
            return;
        }
        LibcApi::shutdown(uds_fd_, SHUT_RDWR);
        if (request_fd_ >= 0) {
            LibcApi::shutdown(request_fd_, SHUT_RDWR);
        }
    }
    WakeupEpoll();
    event_loop_.join();
    CloseDescriptors();
}

void CLIServer::Poll()
{
    epoll_event events[MAX_EPOLL_EVENT_NUM];
    const int eventCount = LibcApi::epoll_wait(epoll_fd_, events, MAX_EPOLL_EVENT_NUM, -1);
    if (eventCount < 0) {
        if (errno != EINTR) {
            UBS_VLOG_ERR("CLI epoll_wait failed, epfd=%d, errno=%d", epoll_fd_, errno);
        }
        return;
    }
    ProcessEpollEvents(events, eventCount);
}

void CLIServer::ProcessEpollEvents(const epoll_event *events, int eventCount)
{
    for (int i = 0; i < eventCount; ++i) {
        if (events[i].data.fd == wakeup_fd_) {
            AckWakeupEpoll();
            return;
        }
        if (running_ && events[i].data.fd == uds_fd_) {
            Process(events[i].events);
        }
    }
}

void CLIServer::WakeupEpoll()
{
    const uint64_t value = 1;
    const auto written = TEMP_FAILURE_RETRY(LibcApi::write(wakeup_fd_, &value, sizeof(value)));
    if (written != sizeof(value) && errno != EAGAIN) {
        UBS_VLOG_ERR("Failed to wake up the CLI server thread");
    }
}

void CLIServer::AckWakeupEpoll()
{
    uint64_t value;
    if (TEMP_FAILURE_RETRY(LibcApi::read(wakeup_fd_, &value, sizeof(value))) != sizeof(value)) {
        UBS_VLOG_ERR("Failed to acknowledge the CLI server wakeup");
    }
}

void CLIServer::DealDelayOperation(CLIDelayHeader &delayHeader, std::string &trace, CLIControlHeader header)
{
    int ret = UBS_OK;
    switch (header.type) {
        case CLITypeParam::TRACE_OP_QUERY:
            ret = Profiling::Combine(trace);
            delayHeader.tracePointDataSize = trace.size();
            if (ret != UBS_OK) {
                UBS_VLOG_WARN("Cli request profiling combine is not completed.");
            }
            break;
        case CLITypeParam::TRACE_OP_RESET:
            Profiling::Reset();
            break;
        case CLITypeParam::TRACE_OP_ENABLE_TRACE:
            ret = Profiling::Init(ProfilingTPId::UBSOCKET_PROF_COUNT, GlobalSetting::UBS_PROF_DUMP_PATH.c_str(),
                                  GlobalSetting::UBS_PROF_DUMP_INTERVAL_MIN);
            if (ret != UBS_OK) {
                UBS_VLOG_WARN("Profiling is not initialize.");
            }
            {
                std::lock_guard<std::mutex> lock(StatCounters::URMA_PERF_MUTEX);
                GlobalSetting::UBS_PROF_ENABLE = true;
            }
            break;
        case CLITypeParam::INVALID:
        default:
            delayHeader.retCode = -1;
            UBS_VLOG_WARN("OpType error for trace operation.");
            break;
    }
}

void CLIServer::ProcessDelayRequest(int fd, CLIMessageBuffer &msg, CLIControlHeader header)
{
    CLIDelayHeader delayHeader{};
    std::string trace;
    DealDelayOperation(delayHeader, trace, header);
    uint32_t headerSize = sizeof(CLIDelayHeader);
    uint32_t traceDataSize = trace.size();
    uint32_t totalSize = headerSize + traceDataSize;
    if (!msg.AllocateIfNeed(totalSize)) {
        UBS_VLOG_ERR("Failed to alloc reponsese memory.");
        return;
    }
    memcpy(msg.Data(), &delayHeader, headerSize);

    if (delayHeader.tracePointDataSize > 0) {
        uint8_t *data = static_cast<uint8_t *>(msg.Data()) + sizeof(CLIDelayHeader);
        memcpy(data, trace.c_str(), traceDataSize);
    }
    header.Reset();
    header.data_size = totalSize;
    if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        UBS_VLOG_ERR("Failed to send CLIControlHeader.");
        return;
    }

    if (SocketConnHelper::SendSocketData(fd, msg.Data(), totalSize, LISTENER_SEND_RECV_TIMEOUT_MS) != totalSize) {
        UBS_VLOG_ERR("Failed to send delay response data.");
        return;
    }
}

void CLIServer::ProcessStatRequest(int fd, CLIMessageBuffer &msg, CLIControlHeader &header)
{
    const bool validRequest = header.data_size == 0;
    if (validRequest && !GlobalSetting::UBS_STAT_EXPORT_ENABLE) {
        StatCounters::UpdateReTxCount();
    }
    const bool ok = validRequest && CollectStat(msg);
    header.Reset();
    header.cmd_id = CLICommand::STAT;
    header.error_code = ok ? CLIErrorCode::OK : CLIErrorCode::INTERNAL_ERROR;
    header.data_size = ok ? msg.DataLen() : 0;
    if (SocketConnHelper::SendSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        UBS_VLOG_ERR("Failed to send stat response header. State: fd=%d, errno=%d. "
                     "Impact: the client missed the response. Action: check the CLI connection and retry stat.",
                     fd, errno);
        return;
    }

    if (ok && SocketConnHelper::SendSocketData(fd, msg.Data(), msg.DataLen(), LISTENER_SEND_RECV_TIMEOUT_MS) !=
                  msg.DataLen()) {
        UBS_VLOG_ERR("Failed to send stat response payload. State: fd=%d, expected=%u bytes, errno=%d. "
                     "Impact: the client cannot read a complete snapshot. "
                     "Action: check the CLI connection and retry stat.",
                     fd, msg.DataLen(), errno);
        return;
    }
}

void CLIServer::ProcessIobufRequest(int fd, CLIControlHeader header)
{
    std::string dump;
    int error = header.data_size == 0 ? CollectIobuf(dump) : EINVAL;
    if (error == 0 && dump.size() > CLI_MAX_RESPONSE_SIZE) {
        error = EMSGSIZE;
    }
    const char *payload = error == 0 ? dump.data() : IobufError(error);
    const auto size = static_cast<uint32_t>(error == 0 ? dump.size() : std::strlen(payload));

    header.Reset();
    header.cmd_id = CLICommand::IOBUF;
    header.error_code = error == 0 ? CLIErrorCode::OK : CLIErrorCode::INTERNAL_ERROR;
    header.data_size = size;
    if (SocketConnHelper::SendSocketData(fd, &header, sizeof(header), LISTENER_SEND_RECV_TIMEOUT_MS) !=
            sizeof(header) ||
        SocketConnHelper::SendSocketData(fd, payload, size, LISTENER_SEND_RECV_TIMEOUT_MS) != size) {
        UBS_VLOG_ERR("Failed to send iobuf response. State: fd=%d, errno=%d. "
                     "Impact: the client cannot read a complete dump. Action: retry iobuf.",
                     fd, errno);
    }
}

void CLIServer::Process(uint32_t events)
{
    CLIMessageBuffer msg{};
    if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
        return;
    }

    int fd = LibcApi::accept(uds_fd_, nullptr, nullptr);
    if (fd < 0) {
        UBS_VLOG_ERR("Failed to accept connection, %s\n", Func::Error2Str(errno));
        return;
    }
    FdGuard tmpFd(fd);
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        if (!running_) {
            return;
        }
        request_fd_ = fd;
    }
    auto clearRequest = MakeScopeExit([this] {
        std::lock_guard<std::mutex> lock(request_mutex_);
        request_fd_ = -1;
    });
    struct timeval tv = {};
    tv.tv_sec = UDS_SEND_RECV_TIMEOUT_S;
    if (LibcApi::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
        UBS_VLOG_ERR("Failed to set socket send timeout option\n");
        return;
    }

    if (LibcApi::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        UBS_VLOG_ERR("Failed to set socket recv timeout option\n");
        return;
    }

    CLIControlHeader header{};
    if (SocketConnHelper::RecvSocketData(fd, &header, sizeof(CLIControlHeader), LISTENER_SEND_RECV_TIMEOUT_MS) !=
        sizeof(CLIControlHeader)) {
        UBS_VLOG_ERR("Failed to recv CLIControlHeader\n");
        return;
    }

    if (header.cmd_id == CLICommand::STAT) {
        ProcessStatRequest(fd, msg, header);
    } else if (header.cmd_id == CLICommand::IOBUF) {
        ProcessIobufRequest(fd, header);
    } else if (header.cmd_id == CLICommand::DELAY) {
        ProcessDelayRequest(fd, msg, header);
    }
}

} // namespace ubs
} // namespace ock

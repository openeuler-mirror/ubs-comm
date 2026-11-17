/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "ubsocket_socket_acceptor.h"
#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_thread_pool.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_conn_reactor.h"
#include "include/ubsocket_sock.h"
#include "profiling/statistics/statistics_statsmgr.h"
#include "ubsocket_core_types.h"
#include "ubsocket_event_epoll.h"
#include "ubsocket_raw_socket.h"
#include "ubsocket_socket.h"
#include "ubsocket_wakeup_event.h"

namespace ock {
namespace ubs {

// ======================== AcceptorOps 基类共用方法 ========================

Result AcceptorOps::DoVersionNegotiate(int fd, uint32_t &negotiated_version, uint32_t &peer_version)
{
    // 1. 读取对端版本号 (4B)
    if (SocketConnHelper::RecvSocketData(fd, &peer_version, sizeof(peer_version), NEGOTIATE_ACCEPT_TIMEOUT_MS) !=
        sizeof(peer_version)) {
        UBS_VLOG_ERR("DoVersionNegotiate: failed to recv version, fd: %d\n", fd);
        return UBS_TCP_EXCHANGE;
    }

    // 2. 校验 + 协商：Major 不一致返回 kMajorMismatch
    UBSVersion local_version = UBS_PROTOCOL_VERSION;
    UBSVersion peer_ver(peer_version);
    UBSVersion negotiated;
    VersionCheckResult vc_result = local_version.Negotiate(peer_ver, negotiated);
    negotiated_version = negotiated.GetWhole();

    if (vc_result == VersionCheckResult::kMajorMismatch) {
        UBS_VLOG_WARN("Version major mismatch: peer=%u, local=%u, fd=%d, Peer IP:%s, fallback to TCP\n", peer_ver.major,
                      local_version.major, fd, conn_info.peer_ip.c_str());
        // 发送 mismatch 版本号通知对端
        uint32_t mismatch_version = local_version.GetWhole();
        SocketConnHelper::SendSocketData(fd, &mismatch_version, sizeof(mismatch_version), CONTROL_PLANE_TIMEOUT_MS);
        // 丢弃对端后续 body
        uint32_t body_len = 0;
        SocketConnHelper::RecvSocketData(fd, &body_len, sizeof(body_len), CONTROL_PLANE_TIMEOUT_MS);
        std::vector<uint8_t> discard(body_len);
        SocketConnHelper::RecvSocketData(fd, discard.data(), body_len, CONTROL_PLANE_TIMEOUT_MS);
        return UBS_TCP_EXCHANGE | UBS_DEGRADABLE_MASK;
    }

    return UBS_OK;
}

int AcceptorOps::ValidateProtocol(int fd, uint64_t &protocol_negotiation, ssize_t &protocol_negotiation_recv_size)
{
    protocol_negotiation_recv_size = SocketConnHelper::RecvSocketData(
        fd, &protocol_negotiation, sizeof(protocol_negotiation), NEGOTIATE_ACCEPT_TIMEOUT_MS);
    if (protocol_negotiation_recv_size <= 0) {
        UBS_VLOG_ERR("Validate protocol failed, fd: %d, ret: %zd\n", fd, protocol_negotiation_recv_size);
        return -1;
    }
    if (protocol_negotiation_recv_size != sizeof(protocol_negotiation) ||
        protocol_negotiation != CONTROL_PLANE_PROTOCOL_NEGOTIATION) {
        UBS_VLOG_ERR("Validate protocol mismatch, fd: %d, ret: %zd\n", fd, protocol_negotiation_recv_size);
        return protocol_negotiation_recv_size;
    }
    return 0;
}

// ======================== Acceptor 基础方法 ========================
int Acceptor::Accept(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len)
{
    UBS_VLOG_TRACE("accept on socket(%d)", sock->Fd());
    bool continueAccept = false;
    if (GlobalSetting::GetConnMode() == ConnMode::SYNC) {
        return AcceptOne(sock, address, address_len, continueAccept);
    }

    int fd = -1;
    if (TryPopAsyncReadyFd(fd, address, address_len)) {
        UBS_VLOG_TRACE("accept on socket(%d) async got fd=%d", sock->Fd(), fd);
        return fd;
    }

    for (;;) {
        struct sockaddr acceptedAddr {};
        socklen_t acceptedLen = 0;
        fd = AcceptOne(sock, address == nullptr ? nullptr : &acceptedAddr, &acceptedLen, continueAccept);
        if (continueAccept) {
            continue;
        }
        if (fd >= 0 && address != nullptr && acceptedLen != 0) {
            *address = acceptedAddr;
            *address_len = acceptedLen;
        }
        return fd;
    }
}

int Acceptor::AcceptOne(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len, bool &continueAccept)
{
    continueAccept = false;
    struct sockaddr addr_tmp;
    socklen_t len_tmp = sizeof(addr_tmp); // 初始化 addrlen
    int fd = LibcApi::accept(raw_fd_, &addr_tmp, &len_tmp);
    if (fd >= 0) {
        UBS_VLOG_TRACE("accept on socket(%d) raw tcp connected fd=%d", sock->Fd(), fd);
        // 前置判断，如果不是TFO连接，作为普通TCP连接处理
        if (!SocketConnHelper::IsUbsConnection(fd)) {
            UBS_VLOG_TRACE("accept on socket(%d) raw tcp connected fd=%d, not TFO return", sock->Fd(), fd);
            Result ret = RawSocket::SetRawSocket(fd, SOCK_CREATE_TYPE_ACCEPT);
            if (ret != UBS_OK) {
                LibcApi::close(fd);
                return -1;
            }
            return fd;
        }
        int tcpNoDelayRet = SocketConnHelper::SetTcpNoDelay(fd);
        if (tcpNoDelayRet != 0) {
            UBS_VLOG_WARN("Set TCP_NODELAY failed, fd %d, ret %d, errno %d\n", fd, tcpNoDelayRet, errno);
        }
    }
    std::string peerIp;
    if (fd >= 0 && address != nullptr) {
        *address = addr_tmp;
        *address_len = len_tmp;
        // 使用提取的接口获取IP地址
        peerIp = SocketConnHelper::ExtractIpFromSockAddr(address);
        SocketPtr sock_obj = ArraySet<Socket>::GetInstance().GetItem(fd);
        if (sock_obj != nullptr && sock_obj->Type() != SocketType::SOCK_TYPE_TCP) {
            UBS_VLOG_TRACE("accept on socket(%d) raw tcp connected fd=%d array set exist", sock->Fd(), fd);
            auto sockBase = RefStaticCastToRaw<SocketBase>(sock_obj);
            sockBase->acceptor_->acceptor_ops_->conn_info.peer_ip = peerIp;
            sockBase->acceptor_->acceptor_ops_->conn_info.peer_fd = fd;
            sockBase->acceptor_->acceptor_ops_->conn_info.create_time = std::chrono::system_clock::now();
        }
    }
    if (fd < 0) {
        /*
         * 1. 若全连接队列不为空：
         * a. 正常情况下，返回非负整数的fd，tcp连接已完成，则执行DoAccept，且需要等待ub连接完成再返回，
         * b. 异常情况下，比如内存不足、文件描述符达到系统上限、客户端异常中止连接等，保持原错误码直接返回上层，由上层应用决定后续动作
         * 2. 若全连接队列为空：
         * a. fd为非阻塞，则返回-1，errno为EAGAIN/EWOULDBLOCK，保持原错误码直接返回上层
         * b. fd为阻塞，则等待直到有连接完成或者触发异常，比如被信号中断，返回-1，errno为EINTR，保持原错误码直接返回上层
         */
        if ((errno != EAGAIN) && (errno != EWOULDBLOCK)) { // nonblocking
            UBS_VLOG_ERR("accept() failed, Peer IP:%s, fd: %d, ret: %d, errno: %d, errmsg: %s\n", GetPeerIp().c_str(),
                         sock->raw_socket_, fd, errno, Func::Error2Str(errno));
            return fd;
        }
        UBS_VLOG_DEBUG("tcp accept need try again, fd: %d, %d, %s\n", sock->raw_socket_, errno, Func::Error2Str(errno));
        return fd;
    }
    if (sock->State() == SOCK_STAT_RAW_ESTABLISHED) {
        UBS_VLOG_TRACE("accept on socket(%d) raw tcp connected fd=%d state established", sock->Fd(), fd);
        Result ret = RawSocket::SetRawSocket(fd, SOCK_CREATE_TYPE_ACCEPT);
        if (ret != UBS_OK) {
            LibcApi::close(fd);
            return -1;
        }
        return fd;
    }
    UBS_VLOG_DEBUG("tcp accept ip %s port %d fd: %d\n", peerIp.c_str(),
                   SocketConnHelper::ExtractPortFromSockAddr(address), fd);
#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        // 多打一和多打多的trace需要关联socket之间的关系
        struct sockaddr_storage local_addr;
        socklen_t local_addr_len = sizeof(local_addr);
        if (getsockname(fd, (struct sockaddr *)&local_addr, &local_addr_len) == 0) {
            std::string local_ip = SocketConnHelper::ExtractIpFromSockAddr((struct sockaddr *)&local_addr);
            int local_port = SocketConnHelper::ExtractPortFromSockAddr((struct sockaddr *)&local_addr);

            UBS_VLOG_INFO("tcp accept local ip %s port %d, peer ip %s port %d, fd: %d\n", local_ip.c_str(), local_port,
                          peerIp.c_str(), SocketConnHelper::ExtractPortFromSockAddr(address), fd);
        }
    }
#endif
    // 异步/同步
    // 全异步建链路径优先于半异步线程池：recv 状态机与重活均在 poll 线程内联驱动，
    // 完成后经注入的 done_cb push ready_queue + WakeUpReadyEventFd。
    if (GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC) {
        UBS_VLOG_TRACE("server async(reactor) acceptor enabled.");
        // Lazy-init wakeup_event_ (shares the ready_queue notify path with half_async); on failure fall back
        // to sync accept so the fd never sits in an unwoken ready_queue (delivery black hole)
        if (!InitWakeupEvent()) {
            UBS_VLOG_INFO("server async(reactor) wakeup init failed, fallback to sync accept. listen_fd=%d conn_fd=%d\n",
                          raw_fd_, fd);
            if (peerIp.length() == 0) {
                peerIp = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
            }
            if (!ProcessUBConnection(fd, peerIp)) {
                errno = ECONNRESET;
                return -1;
            }
            return fd;
        }
        // sock keeps the listening Socket (and its acceptor_/queue/eventfd) alive while the reactor holds done_cb
        auto done_cb = [this, sock](int done_fd, const struct sockaddr &done_addr, socklen_t done_addr_len) {
            {
                Locker sLock(ubSocket_async_accept_info.lock);
                ubSocket_async_accept_info.ready_queue.push(std::make_tuple(done_fd, done_addr, done_addr_len));
            }
            // Write the eventfd to wake up epoll_wait
            wakeup_event_.WakeUpReadyEventFd(raw_fd_);
            UBS_VLOG_DEBUG("server async(reactor) conn established. fd:%d\n", done_fd);
        };
        std::shared_ptr<UBConnOpsBase> conn_ops;
        Result submit_ret = SocketBase::CreateConnOps(ConnRole::kServer, fd, nullptr, nullptr, addr_tmp, len_tmp,
                                                      SocketType::SOCK_TYPE_URMA, conn_ops);
        if (submit_ret == UBS_OK) {
            submit_ret = ConnDispatcher::Instance().Submit(fd, addr_tmp, len_tmp, done_cb, conn_ops);
        }
        if (submit_ret == UBS_OK) {
            continueAccept = true;
            return -1;
        }
        // 创建/分发失败（类型不支持/ops 分配失败/reactor 未启动/队列满等）：回退同步建链，避免丢连接
        UBS_VLOG_DEBUG("submit server async(reactor) conn failed, use sync accept. fd:%d ret:%d\n", fd, submit_ret);
        if (peerIp.length() == 0) {
            peerIp = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
        }
        if (!ProcessUBConnection(fd, peerIp)) {
            errno = ECONNRESET;
            return -1;
        }
        return fd;
    }

    if (GlobalSetting::GetConnMode() == ConnMode::HALF_ASYNC) {
        UBS_VLOG_TRACE("async acceptor enabled.");
        // Lazy-init wakeup_event_ (ExecutorService already started globally in ubsocket_init)
        if (!InitWakeupEvent()) {
            UBS_VLOG_INFO("async accept wakeup init failed, fallback to sync accept. listen_fd=%d conn_fd=%d\n", raw_fd_,
                          fd);
            if (peerIp.length() == 0) {
                peerIp = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
            }
            if (!ProcessUBConnection(fd, peerIp)) {
                errno = ECONNRESET;
                return -1;
            }
            return fd;
        }
        UBS_VLOG_DEBUG("async accept execute. fd:%d", fd);
        ubSocket_async_accept_info.asyncTaskNum.fetch_add(1U); /* increment before submit to avoid negatives */
        // sock keeps the listening Socket (and its acceptor_/queue/eventfd) alive while the pool holds this task
        auto exec_ret = ExecutorService::GetExecutorService()->Execute([this, sock, fd, addr_tmp, len_tmp]() {
            UBS_VLOG_DEBUG("async accept start. fd:%d\n", fd);
            std::string ip = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
            if (ProcessUBConnection(fd, ip)) {
                {
                    Locker sLock(ubSocket_async_accept_info.lock);
                    ubSocket_async_accept_info.ready_queue.push(std::make_tuple(fd, addr_tmp, len_tmp));
                }
                // Write the eventfd to wake up epoll_wait
                wakeup_event_.WakeUpReadyEventFd(raw_fd_);
            }
            ubSocket_async_accept_info.asyncTaskNum.fetch_sub(1U);
            UBS_VLOG_DEBUG("async accept success. fd:%d\n", fd);
        });
        UBS_VLOG_DEBUG("Execute end. exec_ret:%d\n", exec_ret);
        if (exec_ret) {
            continueAccept = true;
            return -1;
        }
        ubSocket_async_accept_info.asyncTaskNum.fetch_sub(1U); /* revert on submit failure */
        UBS_VLOG_DEBUG("submit async accept task failed, use sync accept. fd:%d\n", fd);
        if (peerIp.length() == 0) {
            peerIp = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
        }
        if (!ProcessUBConnection(fd, peerIp)) {
            errno = ECONNRESET;
            return -1;
        }
        return fd;
    } else {
        UBS_VLOG_TRACE("async acceptor disabled.");
        if (peerIp.length() == 0) {
            peerIp = SocketConnHelper::ExtractIpFromSockAddr(&addr_tmp);
        }
        if (!ProcessUBConnection(fd, peerIp)) {
            errno = ECONNRESET;
            return -1;
        }
        return fd;
    }
}

void Acceptor::SetAcceptorOps(const AcceptorOpsPtr &acceptor_ops)
{
    acceptor_ops_ = acceptor_ops;
}

// ======================== Accept 主流程辅助函数 ========================
bool Acceptor::TryPopAsyncReadyFd(int &fd, struct sockaddr *address, socklen_t *address_len)
{
    Locker sLock(ubSocket_async_accept_info.lock);
    if (!ubSocket_async_accept_info.ready_queue.empty()) {
        auto tmp = ubSocket_async_accept_info.ready_queue.front();
        ubSocket_async_accept_info.ready_queue.pop();
        fd = std::get<0>(tmp);
        if (address != nullptr) {
            *address = std::get<1>(tmp);
            *address_len = std::get<2>(tmp);
        }
        UBS_VLOG_DEBUG("found ready fd, return directly, fd %d\n", fd);
        return true;
    }
    return false;
}

bool Acceptor::ProcessUBConnection(int fd, const std::string &peerIp)
{
    bool is_blocking = SocketConnHelper::IsBlocking(fd);
    if (is_blocking) {
        // set non_blocking to apply timeout by chrono(send/recv can be returned immediately)
        SocketConnHelper::SetNonBlocking(fd);
    }
    uint64_t protocol_negotiation = 0;
    ssize_t protocol_negotiation_recv_size = 0;
    int ret = acceptor_ops_->ValidateProtocol(fd, protocol_negotiation, protocol_negotiation_recv_size);
    if (ret > 0 || ret == -1) {
        UBS_VLOG_ERR("Protocol dismatch,Peer IP:%s, fd: %d\n", GetPeerIp().c_str(), fd);
        LibcApi::close(fd);
        return false; /* fd closed: caller must not enqueue or return it */
    }
    if (ret == 0) {
        auto err = DoAccept(fd, peerIp);
        if (!IsOk(err)) {
            UBS_VLOG_WARN("Fatal error occurred,Peer IP:%s, fd: %d fallback to TCP/IP\n", peerIp.data(), fd);
            // Clear messages that already exist on the TCP link to prevent
            // dirty messages from affecting user data transmission
            SocketConnHelper::FlushSocketMsg(fd);
        }
    }

    if (is_blocking) {
        // reset
        SocketConnHelper::SetBlocking(fd);
    }
    return true;
}

Result Acceptor::DoAccept(int new_fd, const std::string &peerIp)
{
    PROF_START(CORE_ACCEPT);
    Result ret = UBS_OK;
    int event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (event_fd < 0) {
        UBS_VLOG_ERR("eventfd() failed, ret: %d, errno: %d, errmsg: %s\n", event_fd, errno, Func::Error2Str(errno));
        PROF_END(CORE_ACCEPT, false);
        return UBS_NEW_SOCKET_FD;
    }

    // TODO；使用 Socket 工厂方法统一创建, create 增加三种create fd透传
    SocketPtr new_socket_obj;
    ret = SocketBase::Create(new_fd, SocketType::SOCK_TYPE_URMA, new_socket_obj);
    if (ret != UBS_OK) {
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }
    new_socket_obj->event_fd_ = event_fd;
    auto newSocket = RefStaticCastToRaw<SocketBase>(new_socket_obj);
    newSocket->acceptor_->acceptor_ops_->event_fd = event_fd;
    newSocket->acceptor_->acceptor_ops_->conn_info.peer_ip = peerIp;
    newSocket->acceptor_->acceptor_ops_->conn_info.peer_fd = new_fd;
    newSocket->acceptor_->acceptor_ops_->conn_info.type_fd = 0;

    ret = newSocket->acceptor_->acceptor_ops_->PrepareConnect(new_fd);
    if (ret != UBS_OK) {
        new_socket_obj->event_fd_ = -1;
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }
    ret = newSocket->acceptor_->acceptor_ops_->Negotiate(new_socket_obj);
    if (ret == UBS_OK) {
        ArraySet<Socket>::GetInstance().OverrideItem(new_fd, new_socket_obj.Get());
        ret = newSocket->acceptor_->acceptor_ops_->CreateSocketResources(new_socket_obj);
    }
    if (ret != UBS_OK) {
        if (IsDegradable(ret)) {
            ret = RawSocket::SetRawSocket(new_fd, SOCK_CREATE_TYPE_ACCEPT);
            if (ret != UBS_OK) {
                return ret;
            }
            UBS_VLOG_INFO("ubsocket is degraded to TCP.\n");
            return UBS_OK;
        }
        ArraySet<Socket>::GetInstance().OverrideItem(new_fd, nullptr);
        new_socket_obj->event_fd_ = -1;
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }

    new_socket_obj->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    newSocket->acceptor_->acceptor_ops_->conn_info.create_time = std::chrono::system_clock::now();

    if (GlobalSetting::UBS_TRACE_ENABLED) {
        newSocket->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::CONN_COUNT, 1);
    }
    //TODO: 优化建链成功的打印日志
    UBS_VLOG_TRACE("UB connection has been successfully established new fd: %d\n", new_fd);
    PROF_END(CORE_ACCEPT, true);

    return UBS_OK;
}

// ======================== Async accept wakeup init ========================
bool Acceptor::InitWakeupEvent()
{
    /* Per-listener: each Acceptor owns its wakeup_event_/ready_queue and must init separately.
     * (Multi-port: the old process-level static once_flag let only the first listener wake its
     *  completed connections; later listeners' fds were stuck in their ready_queue -- issue #3) */
    auto &ctx = ubSocket_async_accept_info;
    if (ctx.wakeup_ready.load(std::memory_order_acquire)) {
        return true;
    }
    Locker sLock(ctx.lock);
    if (ctx.wakeup_ready.load(std::memory_order_relaxed)) {
        return true; /* another thread already initialized */
    }

    /* 1. Locate the epoll of this listen fd (brpc default event_dispatcher_num=1: listeners share one EventPoll) */
    EpollMapperPtr mapper = GetSocketEpollMapper(raw_fd_);
    if (mapper == nullptr) {
        UBS_VLOG_WARN("async accept: listen_fd=%d not registered on any epoll; accept falls back to sync, retried on "
                      "next accept\n",
                      raw_fd_);
        return false;
    }
    const int epoll_fd = mapper->QueryFirst();
    if (epoll_fd < 0) {
        UBS_VLOG_WARN("async accept: no epoll mapping, listen_fd=%d; accept falls back to sync, retried on next "
                      "accept\n",
                      raw_fd_);
        return false;
    }

    /* 2. Init wakeup_event_: create eventfd + epoll ADD; Initialize is idempotent, retry on next Accept */
    if (wakeup_event_.Initialize(epoll_fd) != 0) {
        UBS_VLOG_WARN("async accept: wakeup_event_ init failed, listen_fd=%d epoll_fd=%d; accept falls back to sync, retried on next accept\n",
                      raw_fd_, epoll_fd);
        return false;
    }
    wakeup_event_.SetListenFd(raw_fd_);

    /* 3. Register into the EventPoll multi-listener wakeup table (keyed by this instance's ready_event address) */
    EventPollPtr aep_ref = ArraySet<EventPoll>::GetInstance().GetItem(epoll_fd);
    if (aep_ref == nullptr) {
        /* EventPoll not in ArraySet yet: stay not-ready, retry registration on next Accept */
        UBS_VLOG_WARN("async accept: EventPoll not yet registered, epoll_fd=%d; accept falls back to sync, registration "
                      "retried on next accept\n",
                      epoll_fd);
        return false;
    }
    aep_ref->SetWakeupCallback(wakeup_event_.GetReadyEvent(), [this](EventPoll *ep, struct epoll_event *ev, int me) {
        return wakeup_event_.ProcessReadyEvents(ep, ev, me);
    });
    ctx.wakeup_ready.store(true, std::memory_order_release);
    UBS_VLOG_DEBUG("async accept: wakeup_event_ init, epoll_fd=%d, listen_fd=%d\n", epoll_fd, raw_fd_);
    return true;
}

int Acceptor::Listen(int backlog)
{
    return 0;
}

Acceptor::~Acceptor()
{
    if (GlobalSetting::UBS_TRACE_ENABLED) {
        Statistics::StatsMgr::SubMConnCount();
    }
    /* wakeup_event_ (a member destroyed after this struct) unregisters itself in CleanUp;
     * leftover ready_queue fds and lock destruction are handled by AsyncAcceptInfo::~AsyncAcceptInfo */
}

Acceptor::AsyncAcceptInfo::~AsyncAcceptInfo()
{
    std::queue<std::tuple<int, struct sockaddr, socklen_t>> pending;
    if (lock != nullptr) {
        {
            Locker sLock(lock);
            pending.swap(ready_queue); /* swap under the lock, close outside */
            asyncTaskNum.store(0);
        }
        LockRegistry::LOCK_OPS.destroy(lock);
        lock = nullptr;
    }
    /* Undelivered fds go through managed-socket close semantics: URMA sockets are registered in
     * ArraySet<Socket>, and ubsocket_close handles OnLocalClose/ArraySet removal/peer CLOSE
     * notification/pending-close hold; a raw close would leak Socket/eventfd/epoll mappings. */
    while (!pending.empty()) {
        const int pending_fd = std::get<0>(pending.front());
        pending.pop();
        (void)UB_API_WRAP(close)(pending_fd);
    }
}
} // namespace ubs
} // namespace ock

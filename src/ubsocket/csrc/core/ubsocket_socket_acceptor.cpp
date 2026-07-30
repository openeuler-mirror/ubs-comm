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
#include "core/umq/umq_socket_acceptor.h"
#include "profiling/statistics/statistics_statsmgr.h"
#include "ubsocket_core_types.h"
#include "ubsocket_event_epoll.h"
#include "ubsocket_socket.h"
#include "ubsocket_wakeup_event.h"

namespace ock {
namespace ubs {

int Acceptor::Accept(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len)
{
    // 根据全局配置分发到 同步 / 异步 逻辑
    if (GlobalSetting::AsyncAcceptorEnabled()) {
        return AcceptAsync(sock, address, address_len);
    } else {
        return AcceptSync(sock, address, address_len);
    }
}

int Acceptor::AcceptSync(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len)
{
    struct sockaddr addr_tmp;
    socklen_t len_tmp = sizeof(addr_tmp);
    int fd = LibcApi::accept(raw_fd_, &addr_tmp, &len_tmp);
    if (fd < 0) {
        HandleAcceptError(sock, fd);
        return fd;
    }

    if (address != nullptr) {
        *address = addr_tmp;
        *address_len = len_tmp;
    }
    ProcessAcceptedFd(fd, &addr_tmp);

    // 如果不是 UBS 连接（TFO等），作为普通 TCP 直接返回
    if (!SocketConnHelper::IsUbsConnection(fd) || sock->State() == SOCK_STAT_RAW_ESTABLISHED) {
        return fd;
    }

    std::string peerIp = ExtractAndTracePeerIp(fd, &addr_tmp);
    ProcessUBConnection(fd, peerIp);
    return fd;
}

int Acceptor::AcceptAsync(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len)
{
    // 懒初始化：启动 ExecutorService + 初始化 wakeup_event_
    InitWakeupEvent();

    struct sockaddr addr_tmp;
    socklen_t len_tmp = sizeof(addr_tmp);
    uint32_t accepted_count = 0;
    // 无论 ready_queue 有没有数据，只要来了 Accept 调用，就先去内核把全新的 TCP 连接全部 accept 出来抛给线程池！
    while (true) {
        len_tmp = sizeof(addr_tmp);
        int fd = LibcApi::accept(raw_fd_, &addr_tmp, &len_tmp);

        if (fd < 0) {
            // EAGAIN / EWOULDBLOCK 表示内核全连接队列已空，正常退出循环
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            // 其他异常错误（如 EMFILE/ECONNABORTED 等）：
            // 如果连第一个 fd 都没 accept 成功，直接返回错误 fd 供上层处理；否则退出循环处理已提取的连接
            if (accepted_count == 0) {
                HandleAcceptError(sock, fd);
                return fd;
            }
            break;
        }

        accepted_count++;
        ProcessAcceptedFd(fd, &addr_tmp);

        // 非 UBS 特殊连接，直接入队准备返回，无需异步协商
        if (!SocketConnHelper::IsUbsConnection(fd)) {
            ubSocket_async_accept_info.ready_queue.push(std::make_tuple(fd, addr_tmp, len_tmp));
            continue;
        }

        std::string peerIp = ExtractAndTracePeerIp(fd, &addr_tmp);

        UBS_VLOG_DEBUG("async accept execute. fd:%d", fd);
        ubSocket_async_accept_info.asyncTaskNum.fetch_add(1U);
        bool exec_ret = ExecutorService::GetExecutorService()->Execute([this, fd, addr_tmp, len_tmp, peerIp]() {
            UBS_VLOG_DEBUG("async accept start. fd:%d\n", fd);
            ProcessUBConnection(fd, peerIp);
            {
                 Locker sLock(ubSocket_async_accept_info.lock);
                 ubSocket_async_accept_info.ready_queue.push(std::make_tuple(fd, addr_tmp, len_tmp));
             }

            // 触发 eventfd 唤醒主 epoll 线程读取 ready_queue
            wakeup_event_.WakeUpReadyEventFd(raw_fd_);
            ubSocket_async_accept_info.asyncTaskNum.fetch_sub(1U);
            UBS_VLOG_DEBUG("async accept success. fd:%d\n", fd);
        });

        if (!exec_ret) {
            ubSocket_async_accept_info.asyncTaskNum.fetch_sub(1U);
            // 线程池满/提交失败，退化为同步处理，防止连接饥饿
            UBS_VLOG_DEBUG("submit async accept task failed, fallback sync. fd:%d\n", fd);
            ProcessUBConnection(fd, peerIp);
            return fd;
        }
    }

    // 抽干内核队列后，统一从 ready_queue 中尝试弹出 1 个 FD 返回给上层
    int ready_fd = -1;
    if (TryPopAsyncReadyFd(ready_fd, address, address_len)) {
        UBS_VLOG_DEBUG("[Debug]: Accept Async fd count: %u, currently pop fd: %d\n", accepted_count, ready_fd);
        return ready_fd;
    }
    UBS_VLOG_DEBUG("[Debug]: Accept Async fd count: %u, return EAGAIN\n", accepted_count);
    // 如果内核被抽干了，且当前 ready_queue 也是空的（说明所有连接都在线程池异步处理中），
    // 设置 EAGAIN 返回 -1，告知上层等待下一次 eventfd 唤醒
    errno = EAGAIN;
    return -1;
}

void Acceptor::ProcessAcceptedFd(int fd, struct sockaddr *addr_tmp)
{
    if (SocketConnHelper::IsUbsConnection(fd)) {
        int tcpNoDelayRet = SocketConnHelper::SetTcpNoDelay(fd);
        if (tcpNoDelayRet != 0) {
            UBS_VLOG_WARN("Set TCP_NODELAY failed, fd %d, ret %d, errno %d\n", fd, tcpNoDelayRet, errno);
        }
    }

    SocketPtr sock_obj = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock_obj != nullptr) {
        auto sockBase = RefConvert<Socket, SocketBase>(sock_obj);
        sockBase->acceptor_->acceptor_ops_->conn_info.peer_ip = SocketConnHelper::ExtractIpFromSockAddr(addr_tmp);
        sockBase->acceptor_->acceptor_ops_->conn_info.peer_fd = fd;
        sockBase->acceptor_->acceptor_ops_->conn_info.create_time = std::chrono::system_clock::now();
    }
}

std::string Acceptor::ExtractAndTracePeerIp(int fd, struct sockaddr *addr_tmp)
{
    std::string peerIp = SocketConnHelper::ExtractIpFromSockAddr(addr_tmp);
    UBS_VLOG_DEBUG("tcp accept ip %s port %d fd: %d\n", peerIp.c_str(),
                   SocketConnHelper::ExtractPortFromSockAddr(addr_tmp), fd);

#ifdef UBS_SPLIT_TRACE_ENABLED_COMPILE
    if (GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
        struct sockaddr_storage local_addr;
        socklen_t local_addr_len = sizeof(local_addr);
        if (getsockname(fd, (struct sockaddr *)&local_addr, &local_addr_len) == 0) {
            std::string local_ip = SocketConnHelper::ExtractIpFromSockAddr((struct sockaddr *)&local_addr);
            int local_port = SocketConnHelper::ExtractPortFromSockAddr((struct sockaddr *)&local_addr);

            UBS_VLOG_INFO("tcp accept local ip %s port %d, peer ip %s port %d, fd: %d\n", local_ip.c_str(), local_port,
                          peerIp.c_str(), SocketConnHelper::ExtractPortFromSockAddr(addr_tmp), fd);
        }
    }
#endif
    return peerIp;
}

void Acceptor::HandleAcceptError(const SocketPtr &sock, int fd)
{
    /*
     * 1. 若全连接队列不为空：
     * a. 正常情况下，返回非负整数的fd，tcp连接已完成，则执行DoAccept，且需要等待ub连接完成再返回，
     * b. 异常情况下，比如内存不足、文件描述符达到系统上限、客户端异常中止连接等，保持原错误码直接返回上层，由上层应用决定后续动作
     * 2. 若全连接队列为空：
     * a. fd为非阻塞，则返回-1，errno为EAGAIN/EWOULDBLOCK，保持原错误码直接返回上层
     * b. fd为阻塞，则等待直到有连接完成或者触发异常，比如被信号中断，返回-1，errno为EINTR，保持原错误码直接返回上层
     */
    if ((errno != EAGAIN) && (errno != EWOULDBLOCK)) {
        UBS_VLOG_ERR("accept() failed, Peer IP:%s, fd: %d, ret: %d, errno: %d, errmsg: %s\n", GetPeerIp().c_str(),
                     sock->raw_socket_, fd, errno, Func::Error2Str(errno));
    } else {
        UBS_VLOG_DEBUG("tcp accept need try again, fd: %d, %d, %s\n", sock->raw_socket_, errno, Func::Error2Str(errno));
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

void Acceptor::ProcessUBConnection(int fd, const std::string &peerIp)
{
    bool is_blocking = SocketConnHelper::IsBlocking(fd);
    if (is_blocking) {
        // set non_blocking to apply timeout by chrono(send/recv can be returned immediately)
        SocketConnHelper::SetNonBlocking(fd);
    }
    uint64_t protocol_negotiation = 0;
    ssize_t protocol_negotiation_recv_size = 0;
    int ret = acceptor_ops_->ValidateProtocol(fd, protocol_negotiation, protocol_negotiation_recv_size);
    if (ret > 0) {
        UBS_VLOG_ERR("Protocol dismatch,Peer IP:%s, fd: %d\n", GetPeerIp().c_str(), fd);
        LibcApi::close(fd);
        return;
    }
    if (ret == 0) {
        auto err = DoAccept(fd, peerIp);
        if (!IsOk(err)) {
            // kRETRYABLE 等错误码需要特殊处理：Degradable(err)
            if (IsDegradable(err)) {
                // 降级至 TCP，客户端可正确工作，不应清理数据.
                UBS_VLOG_INFO("ubsocket is degraded to TCP, fd: %d\n", fd);
            } else {
                UBS_VLOG_WARN("Fatal error occurred,Peer IP:%s, fd: %d fallback to TCP/IP\n", peerIp.data(), fd);
                // Clear messages that already exist on the TCP link to prevent
                // dirty messages from affecting user data transmission
                SocketConnHelper::FlushSocketMsg(fd);
            }
        }
    }

    if (is_blocking) {
        // reset
        SocketConnHelper::SetBlocking(fd);
    }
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
    ret = SocketBase::Create(new_fd, SocketType::SOCK_TYPE_UMQ, new_socket_obj);
    if (ret != UBS_OK) {
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }
    new_socket_obj->event_fd_ = event_fd;
    auto newSocket = RefConvert<Socket, SocketBase>(new_socket_obj);
    newSocket->acceptor_->acceptor_ops_->event_fd = event_fd;
    newSocket->acceptor_->acceptor_ops_->conn_info.peer_ip = peerIp;
    newSocket->acceptor_->acceptor_ops_->conn_info.peer_fd = new_fd;
    newSocket->acceptor_->acceptor_ops_->conn_info.type_fd = 0;

    ret = newSocket->acceptor_->acceptor_ops_->Negotiate(new_socket_obj);
    if (ret != UBS_OK) {
        new_socket_obj->event_fd_ = -1;
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }
    ArraySet<Socket>::GetInstance().OverrideItem(new_fd, new_socket_obj.Get());
    ret = newSocket->acceptor_->acceptor_ops_->CreateSocketResources(new_socket_obj);
    if (ret != UBS_OK) {
        ArraySet<Socket>::GetInstance().OverrideItem(new_fd, nullptr);
        new_socket_obj->event_fd_ = -1;
        LibcApi::close(event_fd);
        PROF_END(CORE_ACCEPT, false);
        return ret;
    }

    new_socket_obj->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    newSocket->acceptor_->acceptor_ops_->conn_info.create_time = std::chrono::system_clock::now();
    auto *umqOps = static_cast<umq::UmqAcceptorOps *>(newSocket->acceptor_->acceptor_ops_.Get());
    umqOps->umq_conn_info_.peer_ip = peerIp;
    umqOps->umq_conn_info_.peer_fd = new_fd;
    umqOps->umq_conn_info_.type_fd = 0;
    umqOps->umq_conn_info_.create_time = std::chrono::system_clock::now();

    if (GlobalSetting::UBS_TRACE_ENABLED) {
        newSocket->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::CONN_COUNT, 1);
    }
    //TODO: 优化建链成功的打印日志
    UBS_VLOG_DEBUG("UB connection has been successfully established new fd: %d\n", new_fd);
    PROF_END(CORE_ACCEPT, true);

    return UBS_OK;
}

// ======================== 异步 Accept 唤醒初始化 ========================
void Acceptor::InitWakeupEvent()
{
    static std::once_flag initFlag;
    std::call_once(initFlag, [this]() {
        // 1. 启动 ExecutorService 线程池
        auto exec_service = ExecutorService::GetExecutorService();
        if (!exec_service->Start()) {
            UBS_VLOG_ERR("Failed to start ExecutorService for async accept");
        }

        // 2. 初始化 wakeup_event_：获取 epoll_fd，注册 eventfd 进 epoll
        EpollMapper *mapper = GetSocketEpollMapper(raw_fd_);
        if (mapper == nullptr) {
            UBS_VLOG_ERR("async accept: mapper==nullptr, fd=%d\n", raw_fd_);
            return;
        }
        int epoll_fd = mapper->QueryFirst();
        if (epoll_fd < 0) {
            UBS_VLOG_ERR("async accept: epoll_fd<0, fd=%d\n", raw_fd_);
            return;
        }

        wakeup_event_.Initialize(epoll_fd);
        wakeup_event_.SetListenFd(raw_fd_);
        UBS_VLOG_DEBUG("async accept: wakeup_event_ init, epoll_fd=%d, listen_fd=%d\n", epoll_fd, raw_fd_);

        EventPollPtr aepRef = ArraySet<EventPoll>::GetInstance().GetItem(epoll_fd);
        auto *aep = (AsyncEventPoll *)aepRef.Get();
        if (aep != nullptr) {
            aep->SetWakeupCallback(wakeup_event_.GetReadyEvent(),
                                   [this](struct epoll_event *ev, int me, std::unordered_map<int, EpollEvent *> &sd) {
                                       return wakeup_event_.ProcessReadyEvents(ev, me, sd);
                                   });
            UBS_VLOG_DEBUG("async accept: SetWakeupCallback() called for epoll_fd: %d\n", epoll_fd);
        } else {
            UBS_VLOG_ERR("async accept: failed to get AsyncEventPoll for epoll_fd: %d\n", epoll_fd);
        }
    });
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

    if (ubSocket_async_accept_info.lock != nullptr) {
        LockRegistry::LOCK_OPS.destroy(ubSocket_async_accept_info.lock);
        ubSocket_async_accept_info.lock = nullptr;
    }
}
} // namespace ubs
} // namespace ock

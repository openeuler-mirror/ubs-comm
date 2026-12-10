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
#include "ubsocket_socket.h"
#include "ubsocket_conn_reactor.h"
#include "ubsocket_data_rx.h"
#include "ubsocket_data_tx.h"
#include "ubsocket_raw_socket.h"
#include "ubsocket_tx_cqe_poller.h"
#include "urma/tx_rx/urma_data_rx_ops.h"
#include "urma/tx_rx/urma_data_tx_ops.h"
#include "urma/urma_conn_ops.h"
#include "urma/urma_socket.h"
#include "urma/urma_socket_acceptor_ops.h"
#include "urma/urma_socket_connector_ops.h"

namespace ock {
namespace ubs {
namespace {
/*
 * POSIX flags parsed by the UB managed data path. Any other bit - supported by send/recv but not
 * implemented here, or undefined - is rejected with -1/EINVAL instead of being silently ignored.
 */
constexpr int MANAGED_SEND_FLAG_MASK = MSG_DONTWAIT | MSG_NOSIGNAL;
constexpr int MANAGED_RECV_FLAG_MASK = MSG_DONTWAIT | MSG_WAITALL | MSG_NOSIGNAL;

} // namespace

pthread_spinlock_t SocketBase::defer_close_sockets_lock_;
SocketBase *SocketBase::defer_close_sockets_head_ = nullptr;
SocketBase *SocketBase::defer_close_sockets_tail_ = nullptr;
bool SocketBase::defer_close_sockets_inited_ = false;

void SocketBase::InitDeferCloseRegistry() noexcept
{
    if (defer_close_sockets_inited_) {
        return;
    }
    defer_close_sockets_head_ = defer_close_sockets_tail_ = nullptr;
    pthread_spin_init(&defer_close_sockets_lock_, 0);
    defer_close_sockets_inited_ = true;
}

void SocketBase::UninitDeferCloseRegistry() noexcept
{
    if (!defer_close_sockets_inited_) {
        return;
    }
    RealCloseSocketBefore(UINT64_MAX);
    pthread_spin_destroy(&defer_close_sockets_lock_);
    defer_close_sockets_inited_ = false;
}

void SocketBase::DeferClose() noexcept
{
    /* 幂等：并发/重复 close 只允许入队一次，避免重复 IncreaseRef 与链表自我成环 */
    bool expected = false;
    if (!defer_close_enqueued_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
        return;
    }
    if (!defer_close_sockets_inited_) {
        /* registry not initialized: fall back to closing the fd now; the caller still owns the
         * object reference and will destroy it when its SocketPtr goes out of scope. */
        if (!FdDuplicated() && Fd() >= 0) {
            (void)LibcApi::close(Fd());
        }
        return;
    }
    IncreaseRef();
    close_time_ = ubsocket_get_timeNs();
    next_close_socket_ = nullptr;

    pthread_spin_lock(&defer_close_sockets_lock_);
    if (defer_close_sockets_tail_ == nullptr) {
        defer_close_sockets_head_ = this;
    } else {
        defer_close_sockets_tail_->next_close_socket_ = this;
    }
    defer_close_sockets_tail_ = this;
    pthread_spin_unlock(&defer_close_sockets_lock_);
}

void SocketBase::RealCloseSocketBefore(uint64_t before_ns) noexcept
{
    if (!defer_close_sockets_inited_) {
        return;
    }
    SocketBase *expired = nullptr;

    pthread_spin_lock(&defer_close_sockets_lock_);
    SocketBase *prev = nullptr;
    SocketBase *cur = defer_close_sockets_head_;
    while (cur != nullptr) {
        SocketBase *next = cur->next_close_socket_;
        if (cur->close_time_ <= before_ns) {
            if (prev == nullptr) {
                defer_close_sockets_head_ = next;
            } else {
                prev->next_close_socket_ = next;
            }
            if (defer_close_sockets_tail_ == cur) {
                defer_close_sockets_tail_ = prev;
            }
            cur->next_close_socket_ = expired;
            expired = cur;
        } else {
            prev = cur;
        }
        cur = next;
    }
    pthread_spin_unlock(&defer_close_sockets_lock_);

    while (expired != nullptr) {
        SocketBase *next = expired->next_close_socket_;
        RealCloseSocket(expired);
        expired = next;
    }
}

void SocketBase::RealCloseSocket(SocketBase *sock) noexcept
{
    if (sock == nullptr) {
        return;
    }
    if (!sock->FdDuplicated() && sock->Fd() >= 0) {
        (void)LibcApi::close(sock->Fd());
    }
    sock->DecreaseRef();
}

ssize_t SocketBase::Send(const SocketPtr &sock, const void *buf, size_t len, int flags)
{
    if (UNLIKELY(sock->State() == SOCK_STAT_RAW_ESTABLISHED)) {
        return LibcApi::send(sock->Fd(), buf, len, flags);
    }

    if (UNLIKELY((flags & ~MANAGED_SEND_FLAG_MASK) != 0)) {
        errno = EINVAL;
        UBS_VLOG_WARN("send unsupported flags, fd: %d, flags: %#x, supported: %#x\n", sock->Fd(), flags,
                      MANAGED_SEND_FLAG_MASK);
        return -1;
    }

    uint32_t ioFlags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    if ((flags & MSG_DONTWAIT) != 0) {
        ioFlags |= UBS_IO_FLAG_DONT_WAIT;
    }

    struct iovec iov = {const_cast<void *>(buf), len};
    return tx_.WriteV(sock, &iov, 1, ioFlags);
}

ssize_t SocketBase::Recv(const SocketPtr &sock, void *buf, size_t len, int flags)
{
    if (UNLIKELY(buf == nullptr && len > 0)) {
        errno = EINVAL;
        UBS_VLOG_WARN("recv invalid argument, fd: %d, buf is null with len: %zu\n", sock->Fd(), len);
        return -1;
    }

    if (UNLIKELY(sock->State() == SOCK_STAT_RAW_ESTABLISHED)) {
        return LibcApi::recv(sock->Fd(), buf, len, flags);
    }

    if (UNLIKELY((flags & ~MANAGED_RECV_FLAG_MASK) != 0)) {
        errno = EINVAL;
        UBS_VLOG_WARN("recv unsupported flags, fd: %d, flags: %#x, supported: %#x\n", sock->Fd(), flags,
                      MANAGED_RECV_FLAG_MASK);
        return -1;
    }

    const bool dontWait = (flags & MSG_DONTWAIT) != 0;
    const bool waitAll = (flags & MSG_WAITALL) != 0;
    uint32_t ioFlags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    if (dontWait) {
        ioFlags |= UBS_IO_FLAG_DONT_WAIT;
    }

    size_t total = 0;
    while (total < len) {
        struct iovec iov = {static_cast<char *>(buf) + total, len - total};
        ssize_t ret = rx_.ReadV(sock, &iov, 1, ioFlags);
        if (ret > 0) {
            total += static_cast<size_t>(ret);
            if (!waitAll || dontWait) {
                return static_cast<ssize_t>(total);
            }
            continue; /* MSG_WAITALL on a blocking fd: keep reading until len is filled */
        }
        if (ret == 0) { /* EOF */
            return total > 0 ? static_cast<ssize_t>(total) : 0;
        }
        /* error/EAGAIN: bytes already read are returned, otherwise the error is passed through */
        return total > 0 ? static_cast<ssize_t>(total) : -1;
    }
    return static_cast<ssize_t>(total);
}

Result SocketBase::Create(int fd, SocketProtocol t, SocketPtr &outSocket)
{
    if (t == SocketProtocol::TCP) {
        auto rawSock = MakeRef<RawSocket>(fd);
        if (rawSock == nullptr) {
            return UBS_MALLOC_FAILED;
        }
        rawSock->State(SocketState::SOCK_STAT_RAW_ESTABLISHED);
        auto sock = RefStaticCast<Socket>(rawSock);
        outSocket = sock;
        return UBS_OK;
    }

#ifdef URMA_BACKEND_ENABLED
    if (t == SocketProtocol::URMA) {
        using namespace urma;
        auto urmaSock = MakeRef<UrmaSocket>(fd);
        if (urmaSock == nullptr) {
            return UBS_MALLOC_FAILED;
        }

        auto result = urmaSock->Initialize();
        if (result != UBS_OK) {
            return result;
        }

        auto sock = RefStaticCast<Socket>(urmaSock);
        auto sockBase = RefStaticCast<SocketBase>(urmaSock);

        AcceptorOps *acceptorOps = nullptr;
        result = CreateAcceptorOps(t, sock, acceptorOps);
        if (result != UBS_OK) {
            return result;
        }

        ConnectorOps *connectorOps = nullptr;
        result = CreateConnectorOps(t, sock, connectorOps);
        if (UNLIKELY(result != UBS_OK)) {
            delete acceptorOps;
            return result;
        }

        sockBase->acceptor_ = new (std::nothrow) Acceptor(sock, acceptorOps);
        if (UNLIKELY(sockBase->acceptor_ == nullptr)) {
            delete connectorOps;
            delete acceptorOps;
            return UBS_MALLOC_FAILED;
        }
        sockBase->connector_ = new (std::nothrow) Connector(sock, connectorOps);
        if (UNLIKELY(sockBase->connector_ == nullptr)) {
            delete sockBase->acceptor_;
            sockBase->acceptor_ = nullptr;
            delete connectorOps;
            return UBS_MALLOC_FAILED;
        }

        outSocket = sock;
        return UBS_OK;
    }
#endif

    return UBS_INVALID_PARAM;
} // namespace ubs

Result SocketBase::GenerateSocketCommOps(const SocketPtr &sock)
{
    auto sockBase = RefStaticCastToRaw<SocketBase>(sock);
    DataTxOps *txOps = nullptr;
    Result result = CreateTxOps(sock->type_, sock, txOps);
    if (UNLIKELY(result != UBS_OK)) {
        return result;
    }

    DataRxOps *rxOps = nullptr;
    result = CreateRxOps(sock->type_, sock, rxOps);
    if (UNLIKELY(result != UBS_OK)) {
        delete txOps;
        return result;
    }

    sockBase->tx_ = DataTx(sock, txOps);
    sockBase->rx_ = DataRx(sock, rxOps);
    return UBS_OK;
}

Result SocketBase::CreateTxOps(SocketProtocol value, const SocketPtr &sock, DataTxOps *&ops)
{
    if (sock == nullptr) {
        return UBS_INVALID_PARAM;
    }

#ifdef URMA_BACKEND_ENABLED
    if (value == SocketProtocol::URMA) {
        return urma::UrmaBackend::CreateTxOps(value, sock, ops);
    }
#endif

    /* invalid type */
    return UBS_INVALID_PARAM;
}

Result SocketBase::CreateRxOps(SocketProtocol value, const SocketPtr &sock, DataRxOps *&ops)
{
    if (sock == nullptr) {
        return UBS_INVALID_PARAM;
    }

#ifdef URMA_BACKEND_ENABLED
    if (value == SocketProtocol::URMA) {
        return urma::UrmaBackend::CreateRxOps(value, sock, ops);
    }
#endif

    /* invalid type */
    return UBS_INVALID_PARAM;
}
Result SocketBase::CreateAcceptorOps(SocketProtocol value, const SocketPtr &sock, AcceptorOps *&acceptorOps)
{
    if (sock == nullptr) {
        return UBS_INVALID_PARAM;
    }

#ifdef URMA_BACKEND_ENABLED
    if (value == SocketProtocol::URMA) {
        return urma::UrmaBackend::CreateAcceptorOps(value, sock, acceptorOps);
    }
#endif
    /* invalid type */
    return UBS_INVALID_PARAM;
}

Result SocketBase::CreateConnectorOps(SocketProtocol value, const SocketPtr &sock, ConnectorOps *&connectorOps)
{
    if (sock == nullptr) {
        return UBS_INVALID_PARAM;
    }

#ifdef URMA_BACKEND_ENABLED
    if (value == SocketProtocol::URMA) {
        return urma::UrmaBackend::CreateConnectorOps(value, sock, connectorOps);
    }
#endif
    /* invalid type */
    return UBS_INVALID_PARAM;
}

Result SocketBase::CreateConnOps(ConnRole role, int fd, const SocketPtr &sock, const ConnectorOpsPtr &connector_ops,
                                 const struct sockaddr &addr, socklen_t addr_len, SocketProtocol t,
                                 std::shared_ptr<UBConnOpsBase> &ops)
{
    if (t != SocketProtocol::URMA) {
        UBS_VLOG_ERR("CreateConnOps unsupported socket type: %d\n", static_cast<int>(t));
        return UBS_INVALID_PARAM;
    }
    if (role == ConnRole::kClient && (sock == nullptr || connector_ops == nullptr)) {
        return UBS_INVALID_PARAM;
    }

#ifdef URMA_BACKEND_ENABLED
    std::shared_ptr<UBConnOpsBase> conn_ops =
        std::make_shared<urma::UrmaConnOps>(role, fd, sock, connector_ops, addr, addr_len);
    if (conn_ops == nullptr) {
        return UBS_MALLOC_FAILED;
    }
    ops = std::move(conn_ops);
    return UBS_OK;
#else
    (void)role; (void)fd; (void)sock; (void)connector_ops; (void)addr; (void)addr_len;
    return UBS_INVALID_PARAM;
#endif
}

int SocketBase::ConnectAsync(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len)
{
    if (connector_ == nullptr || sock.Get() == nullptr || address == nullptr) {
        return UBS_ERROR;
    }
    ConnectorOpsPtr connector_ops = connector_->GetConnectorOps();
    if (connector_ops == nullptr) {
        return UBS_ERROR;
    }

    /* 进入异步建链：State=CONNECTING、清 writable_ready_（§8.4 初值陷阱）、清 events 与 connect_error_ */
    sock->State(SOCK_STAT_CONNECTING);
    SetWritableReady(false);
    SetEvents(0);
    connect_error_.store(0, std::memory_order_release);

    std::shared_ptr<UBConnOpsBase> ops;
    Result ret =
        CreateConnOps(ConnRole::kClient, raw_socket_, sock, connector_ops, *address, address_len, sock->Type(), ops);
    if (ret == UBS_OK) {
        ret = ConnDispatcher::Instance().Submit(raw_socket_, *address, address_len, ConnReactorThread::DoneCallback(),
                                                ops);
    }
    if (ret != UBS_OK) {
        /* 提交失败：回退同步 connect，调用方据返回值决定后续 */
        sock->State(SOCK_STAT_INIT);
        return ret;
    }
    return 0; /* 提交成功：调用方返回 -1 且 errno=EINPROGRESS */
}

void SocketBase::UpdatePendingEpoll(uint32_t events, const epoll_data_t &data)
{
    if (pending_ops_ != nullptr) {
        pending_ops_->Update(events, data);
    }
}

void SocketBase::ClearPendingEpoll()
{
    if (pending_ops_ != nullptr) {
        pending_ops_->Clear();
    }
}

void SocketBase::RegisterPendingEpollAdd()
{
    if (UNLIKELY(pending_ops_ == nullptr)) {
        return;
    }
    /* 收尾位在此自包含置位：本函数就是"建链收尾"的语义。置位后再走 ep->EpollCtl(ADD)，
     * 使重入的 ADD 不再命中延迟判据（否则会把刚取出的挂起项又挂回 pending）。
     * 收尾后应用才 ADD 的情况也由此走真实注册，不会被无限挂起。 */
    connect_finished_.store(true, std::memory_order_release);

    EventPoll *ep = nullptr;
    uint32_t events = 0;
    epoll_data_t data = {};
    /* nothing pending (application has not ADDed yet, or it was already consumed): no need to
     * register; Take has cleared it to avoid re-entry EEXIST */
    if (!pending_ops_->Take(ep, events, data)) {
        return;
    }

    /* fd 号可能已被内核复用: 只有表中该 fd 仍映射到本对象(或本连接降级后的 TCP socket)
     * 时才允许注册, 否则会把上一个连接的事件类型/应用数据落到新连接的 fd 上。 */
    SocketPtr current = ArraySet<Socket>::GetInstance().GetItem(raw_socket_);
    if (UNLIKELY(current.Get() != static_cast<Socket *>(this))) {
        if (current.Get() == nullptr || current->Type() != SocketProtocol::TCP) {
            UBS_VLOG_WARN("skip pending epoll add, fd(%d) no longer maps to this socket, current: %p\n", raw_socket_,
                          static_cast<void *>(current.Get()));
            return;
        }
    }

    struct epoll_event ev = {};
    ev.events = events;
    ev.data = data;
    (void)ep->EpollCtl(EPOLL_CTL_ADD, raw_socket_, &ev);
}

void SocketBase::NotifyConnectFailed()
{
    if (pending_ops_ != nullptr) {
        pending_ops_->MarkError();
    }
    RegisterPendingEpollAdd();
}

void SocketBase::ReleaseConnObjects()
{
    if (acceptor_ != nullptr) {
        delete acceptor_;
        acceptor_ = nullptr;
    }

    if (connector_ != nullptr) {
        delete connector_;
        connector_ = nullptr;
    }
    /* pending_ops_ 延迟到 ~SocketBase 释放, 避免与并发 EpollCtlDel::ClearPendingEpoll 竞争 */
}

void SocketBase::CaptureSockAddress() noexcept
{
    if (raw_socket_ < 0) {
        return;
    }
    local_addr_len_ = static_cast<socklen_t>(sizeof(local_addr_));
    if (LibcApi::getsockname(raw_socket_, reinterpret_cast<struct sockaddr *>(&local_addr_), &local_addr_len_) != 0) {
        local_addr_len_ = 0;
    }
    peer_addr_len_ = static_cast<socklen_t>(sizeof(peer_addr_));
    if (LibcApi::getpeername(raw_socket_, reinterpret_cast<struct sockaddr *>(&peer_addr_), &peer_addr_len_) != 0) {
        peer_addr_len_ = 0;
    }
}

bool SocketBase::GetSockName(struct sockaddr *name, socklen_t *namelen) const noexcept
{
    if (local_addr_len_ == 0) {
        return false;
    }
    /* POSIX：*namelen 是缓冲区大小，拷 min 后回写真实长度（超长即截断） */
    const socklen_t copyLen = (*namelen < local_addr_len_) ? *namelen : local_addr_len_;
    (void)memcpy(name, &local_addr_, copyLen);
    *namelen = local_addr_len_;
    return true;
}

bool SocketBase::GetPeerName(struct sockaddr *name, socklen_t *namelen) const noexcept
{
    if (peer_addr_len_ == 0) {
        return false;
    }
    const socklen_t copyLen = (*namelen < peer_addr_len_) ? *namelen : peer_addr_len_;
    (void)memcpy(name, &peer_addr_, copyLen);
    *namelen = peer_addr_len_;
    return true;
}

int SocketBase::GetSockOpt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (optval == nullptr || optlen == nullptr) {
        errno = EINVAL;
        UBS_VLOG_ERR("getsockopt optval or optlen is null\n");
        return -1;
    }

    /* dup3 之后 fd 已不是 socket：SO_ERROR 从 socket 状态回答，POSIX 约定读后清零 */
    if (level == SOL_SOCKET && optname == SO_ERROR) {
        if (optlen == nullptr || *optlen < sizeof(int)) {
            errno = EINVAL;
            return -1;
        }
        int err = connect_error_.exchange(0, std::memory_order_acq_rel);
        if (err == 0 && State() == SOCK_STAT_BROKEN) {
            err = ECONNRESET;
        }
        *static_cast<int *>(optval) = err;
        *optlen = sizeof(int);
        return 0;
    }

    if (level == static_cast<int>(UbsocketLevel::SOL_UB)) {
        switch (static_cast<UbSocketOpt>(optname)) {
            case UbSocketOpt::UBS_OPT_PROTOCOL: {
                if (*optlen < static_cast<socklen_t>(sizeof(int))) {
                    errno = EINVAL;
                    UBS_VLOG_ERR("getsockopt optlen too small\n");
                    return -1;
                }
                int connectType = static_cast<int>(type_);
                memcpy(optval, &connectType, sizeof(int));
                *optlen = sizeof(int);
                return 0;
            }
            default: {
                errno = EINVAL;
                return -1;
            }
        }
    }
    errno = EINVAL;
    return -1;
}
} // namespace ubs
} // namespace ock

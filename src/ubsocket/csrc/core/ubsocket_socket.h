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
#ifndef UBS_COMM_UBSOCKET_CONNECTION_H
#define UBS_COMM_UBSOCKET_CONNECTION_H

#include <pthread.h>
#include <sys/socket.h>
#include <chrono>
#include <memory>
#include <mutex>

#include "common/ubsocket_common_includes.h"
#include "include/ubsocket_def.h"
#include "profiling/statistics/stat_counters.h"
#include "ubsocket_conn_types.h"
#include "ubsocket_core_types.h"
#include "ubsocket_data_rx.h"
#include "ubsocket_data_tx.h"
#include "ubsocket_event_epoll.h"
#include "ubsocket_socket_acceptor.h"
#include "ubsocket_socket_connector.h"
#include "under_api/dl_libc_api.h"

namespace ock {
namespace ubs {
class SocketBase;
using SocketBasePtr = Ref<SocketBase>;

class UBConnOpsBase; /* defined in core/ubsocket_conn_ops_base.h */

class PendingConnectOps {
public:
    void Set(EventPoll *ep, uint32_t events, const epoll_data_t &data)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ep_ = ep;
        events_ = events;
        data_ = data;
    }

    void Update(uint32_t events, const epoll_data_t &data)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ep_ != nullptr) {
            events_ = events;
            data_ = data;
        }
    }

    void MarkError()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ep_ != nullptr) {
            events_ |= EPOLLERR;
        }
    }

    /* Take out and clear the pending entry; returns false when nothing is pending */
    bool Take(EventPoll *&ep, uint32_t &events, epoll_data_t &data)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ep_ == nullptr) {
            return false;
        }
        ep = ep_;
        events = events_;
        data = data_;
        ResetLocked();
        return true;
    }

    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ResetLocked();
    }

    bool Valid() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return ep_ != nullptr;
    }

private:
    void ResetLocked()
    {
        ep_ = nullptr;
        events_ = 0;
        data_ = {};
    }

    mutable std::mutex mutex_; /* protects the pending entry below */
    EventPoll *ep_ = nullptr;  /* epoll used by the application's epoll_ctl(ADD) */
    uint32_t events_ = 0;      /* events the application is interested in */
    epoll_data_t data_ = {};   /* data the application passed in */
};

class SocketBase : public Socket {
public:
    static Result Create(int fd, SocketProtocol t, SocketPtr &sock);

    static Result GenerateSocketCommOps(const SocketPtr &sock);

    /*
     * 全异步建链状态机工厂（通用层唯一可引用具体实现的地方，约束同 SocketBase::Create）。
     * 按 role 创建统一的 UrmaConnOps：client 额外注入应用 socket 与 per-socket connector ops
     * （route/retry 状态必须复用同一实例），server 传 nullptr。当前目标传输层固定 URMA，
     * 后续扩展传输时在此按 SocketProtocol 分发即可。
     */
    static Result CreateConnOps(ConnRole role, int fd, const SocketPtr &sock, const ConnectorOpsPtr &connector_ops,
                                const struct sockaddr &addr, socklen_t addr_len, SocketProtocol t,
                                std::shared_ptr<UBConnOpsBase> &ops);

    static void InitDeferCloseRegistry() noexcept;
    static void UninitDeferCloseRegistry() noexcept;
    static void RealCloseSocketBefore(uint64_t before_ns) noexcept;

public:
    SocketBase(int fd, SocketProtocol type) : Socket(fd, type)
    {
        if (type == SocketProtocol::TCP) {
            return;
        }
        if (GlobalSetting::ClientAsyncConnectEnabled()) {
            pending_ops_ = new (std::nothrow) PendingConnectOps();
            if (UNLIKELY(pending_ops_ == nullptr)) {
                UBS_SLOG_ERR("UrmaSocket: pending_ops_ alloc failed, fd=" << raw_socket_);
            }
        }
    }

    ~SocketBase() override
    {
        if (type_ == SocketProtocol::TCP) {
            return;
        }
        ReleaseConnObjects();
        /* pending_ops_ 不随 ReleaseConnObjects 提前释放: 并发 epoll_ctl(DEL) 在观察到
         * SOCK_STAT_CONNECTING 后会调用 ClearPendingEpoll(), 提前 delete 会造成
         * use-after-free。对象析构时已无其它线程持有引用, 此处释放安全。 */
        delete pending_ops_;
        pending_ops_ = nullptr;
    }

    virtual Result Initialize() noexcept = 0;
    virtual void UnInitialize() noexcept = 0;

    virtual int Accept(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len);
    virtual int Connect(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len);
    /*
     * 非阻塞异步建链：置 CONNECTING + 创建 client 状态机 + 提交共享 poll 池，立即返回 0（调用方据此
     * 返回 -1/EINPROGRESS）。提交失败（工厂/reactor/队列）返回非 0，调用方回退同步 Connect。
     * 不改变 POSIX 语义：仅对非阻塞 fd 使用。
     */
    int ConnectAsync(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len);
    virtual ssize_t WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt);
    virtual ssize_t ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt);
    virtual ssize_t Send(const SocketPtr &sock, const void *buf, size_t len, int flags);
    virtual ssize_t Recv(const SocketPtr &sock, void *buf, size_t len, int flags);
    virtual int GetSockOpt(int fd, int level, int optname, void *optval, socklen_t *optlen);

    void SetEvents(uint32_t events)
    {
        events_.store(events, std::memory_order_release);
    }

    uint32_t GetEvents() const
    {
        return events_.load(std::memory_order_acquire);
    }

    bool ExchangeWritableReady(bool b)
    {
        return writable_ready_.exchange(b, std::memory_order_acq_rel);
    }

    void SetWritableReady(bool b)
    {
        return writable_ready_.store(b, std::memory_order_release);
    }

    int NotifyWritable();

    /*
     * CONNECTING 期 epoll_ctl 延迟注册（详见 Client 设计文档 §8.3）：
     * 建链中应用 epoll_ctl(ADD) 时最终类型未定（可能降级纯 TCP），故先只记录应用的 epoll/events/data，
     * 待建链收尾按最终类型注册。写 pending 与读 State / 读 pending 与切终态构成双重检查，保证事件不丢。
     */
    bool DeferEpollAdd(EventPoll *ep, uint32_t events, const epoll_data_t &data);
    void SetAsyncConnectState(SocketState state);
    void UpdatePendingEpoll(uint32_t events, const epoll_data_t &data);
    void ClearPendingEpoll();
    void RegisterPendingEpollAdd();
    /* 失败收尾：把 EPOLLERR 并入待注册事件后落注册，保证应用 epoll_wait 被唤醒 */
    void NotifyConnectFailed();

    /*
     * Connect finish: release the deferred-registration object that is only used during connect,
     * and release acceptor_/connector_ (set to nullptr after free).
     */
    void ReleaseConnObjects();

    /* 异步建链状态：connect 失败原因（POSIX errno，读后由 getsockopt(SO_ERROR) 清零） */
    std::atomic<int> connect_error_{0};

    DataRx *GetRx()
    {
        return &rx_;
    }
    DataTx *GetTx()
    {
        return &tx_;
    }

    StatCounters &GetStatistics()
    {
        return statistics_;
    }

    void DeferClose() noexcept override;

protected:
    virtual int DoNotifyWritable();
    static Result CreateTxOps(SocketProtocol value, const SocketPtr &sock, DataTxOps *&ops);
    static Result CreateRxOps(SocketProtocol value, const SocketPtr &sock, DataRxOps *&ops);
    static Result CreateAcceptorOps(SocketProtocol value, const SocketPtr &sock, AcceptorOps *&acceptor);
    static Result CreateConnectorOps(SocketProtocol value, const SocketPtr &sock, ConnectorOps *&connector);

protected:
    DataTx tx_;                              /* take charge of send */
    DataRx rx_;                              /* take charge of receive */
    Acceptor *acceptor_ = nullptr;           /* acceptor of ubsocket */
    Connector *connector_ = nullptr;         /* connector of ubsocket */
    PendingConnectOps* pending_ops_ = nullptr; /* created only in async connect mode */
    std::atomic<uint32_t> events_{0};        /* 上层关注的 epoll events 事件 */

    StatCounters statistics_ = {};
    std::atomic<bool> writable_ready_{true}; /* 为 true 表示已经接收到对端的流控回复报文，可写 */

    SocketBase *next_close_socket_{nullptr};
    uint64_t close_time_ = 0;
    std::atomic<bool> defer_close_enqueued_{false}; /* 防止同一 socket 重复入延迟关闭链表 */

    static pthread_spinlock_t defer_close_sockets_lock_;
    static SocketBase *defer_close_sockets_head_;
    static SocketBase *defer_close_sockets_tail_;
    static bool defer_close_sockets_inited_;

    static void RealCloseSocket(SocketBase *sock) noexcept;

    friend class DataTx;
    friend class DataRx;
    friend class Acceptor;
    friend class Connector;
};

ALWAYS_INLINE int SocketBase::Accept(const SocketPtr &sock, struct sockaddr *address, socklen_t *address_len)
{
    if (acceptor_ == nullptr) {
        UBS_VLOG_ERR("acceptor is not set for socket(%d)", raw_socket_);
        errno = EINVAL;
        return UBS_ERROR;
    }

    return acceptor_->Accept(sock, address, address_len);
}

ALWAYS_INLINE int SocketBase::Connect(SocketPtr &sock, const struct sockaddr *address, socklen_t address_len)
{
    if (connector_ == nullptr) {
        errno = EINVAL;
        return UBS_ERROR;
    }

    int ret = connector_->Connect(sock, address, address_len);
    if (ret == UBS_OK) {
        ReleaseConnObjects();
    }
    return ret;
}

inline void SocketBase::SetAsyncConnectState(SocketState state)
{
    State(state);
}

inline bool SocketBase::DeferEpollAdd(EventPoll *ep, uint32_t events, const epoll_data_t &data)
{
    (void)pthread_spin_lock(&connect_state_lock_);
    if (state_ != SOCK_STAT_CONNECTING || pending_ops_ == nullptr) {
        (void)pthread_spin_unlock(&connect_state_lock_);
        return false;
    }
    pending_ops_->Set(ep, events, data);
    (void)pthread_spin_unlock(&connect_state_lock_);
    return true;
}

ALWAYS_INLINE ssize_t SocketBase::WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt)
{
    if (sock->State() == SOCK_STAT_RAW_ESTABLISHED) {
        UBS_VLOG_TRACE("socket(%d) state raw established, run libc writev.", sock->Fd());
        return LibcApi::writev(sock->Fd(), iov, iovcnt);
    }

    /* 建链中数据面拒绝：不得落进 UB 路径；错误优先于 EAGAIN（对齐 POSIX 非阻塞 connect 语义） */
    if (UNLIKELY(sock->State() == SOCK_STAT_CONNECTING)) {
        int err = connect_error_.load(std::memory_order_acquire);
        errno = (err != 0) ? err : EAGAIN;
        return -1;
    }
    return tx_.WriteV(sock, iov, iovcnt, UBS_IO_FLAG_USE_BRPC_BLOCK);
}

ALWAYS_INLINE ssize_t SocketBase::ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt)
{
    if (sock->State() == SOCK_STAT_RAW_ESTABLISHED) {
        UBS_VLOG_TRACE("socket(%d) state raw established, run libc readv.", sock->Fd());
        return LibcApi::readv(sock->Fd(), iov, iovcnt);
    }

    if (UNLIKELY(sock->State() == SOCK_STAT_CONNECTING)) {
        int err = connect_error_.load(std::memory_order_acquire);
        errno = (err != 0) ? err : EAGAIN;
        return -1;
    }
    auto ret = rx_.ReadV(sock, iov, iovcnt, UBS_IO_FLAG_USE_BRPC_BLOCK);
    UBS_VLOG_TRACE("enter SocketBase::ReadV fd=%d, iovcnt=%d, iov[0]=(buf=%p, size=%zu) return %zd", sock->Fd(), iovcnt,
                   iov[0].iov_base, iov[0].iov_len, ret);
    return ret;
}

ALWAYS_INLINE int SocketBase::NotifyWritable()
{
    const uint32_t current = events_.load(std::memory_order_acquire);

    // 如果上层还未关注 EPOLLOUT 事件，说明 UB 链路上的流控回复报文先于 `epoll_ctl(.., MOD, ..)` 到达了.
    if (!(current & EPOLLOUT)) {
        writable_ready_.store(true, std::memory_order_release);
        // 如果另外一个线程 EpollCtlMod 也修改了 events...
        if (events_.load(std::memory_order_acquire) & EPOLLOUT) {
            if (writable_ready_.exchange(false, std::memory_order_acq_rel)) {
                return DoNotifyWritable();
            }
        }
        return 0;
    }

    // 上层已关注 EPOLLOUT 事件
    return DoNotifyWritable();
}

/*
 * 基类默认实现：经 event_fd_ 唤醒应用 epoll（urma 模式下 registered socket 的 added_epoll_fd_ 恒为
 * nullptr，具体唤醒细节由 UrmaSocket::DoNotifyWritable 覆写实现）。
 */
ALWAYS_INLINE int SocketBase::DoNotifyWritable()
{
    return eventfd_write(event_fd_, 1);
}

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_CONNECTION_H

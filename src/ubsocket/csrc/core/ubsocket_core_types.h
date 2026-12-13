/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_UBSOCKET_CORE_TYPES_H
#define UBS_COMM_UBSOCKET_CORE_TYPES_H

#include <atomic>
#include <pthread.h>
#include <sys/socket.h> /* struct linger */

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "include/ubsocket_def.h"
#include "profiling/trace/ubsocket_trace.h"

namespace ock {
namespace ubs {
enum SocketState : uint8_t {
    SOCK_STAT_INIT = 0,        /* init */
    SOCK_STAT_RAW_ESTABLISHED, /* the raw socket established */
    SOCK_STAT_ESTABLISHED,     /* all things established */
    SOCK_STAT_SHUTDOWN,        /* shutdown */
    SOCK_STAT_BROKEN,          /* broken */
    SOCK_STAT_CLOSE,           /* closed */
    SOCK_STAT_CONNECTING,      /* non-blocking connect in flight (async connector) */
                               /* add state before COUNT */
    SOCK_STATE_COUNT
};

using SocketProtocol = ::UbsocketProtocol;

enum SocketCreateType : uint8_t {
    SOCK_CREATE_TYPE_UNKNOWN = 0, /* unknown */
    SOCK_CREATE_TYPE_LISTEN,      /* created because of listen */
    SOCK_CREATE_TYPE_CONNECT,     /* created because of connect */
    SOCK_CREATE_TYPE_ACCEPT,      /* created because of accept */
                                  /* add here */
    SOCK_CREATE_TYPE_COUNT
};

class Socket;
using SocketPtr = Ref<Socket>;

class Socket {
public:
    Socket(int fd, SocketProtocol type) : type_(type), raw_socket_(fd)
    {
        (void)pthread_spin_init(&connect_state_lock_, PTHREAD_PROCESS_PRIVATE);
    }

    virtual ~Socket()
    {
        (void)pthread_spin_destroy(&connect_state_lock_);
    }

    /**
     * Get and set socket state
     */
    SocketState State() const noexcept;
    void State(const SocketState state) noexcept;

    /**
     * Get the socket type tcp, urma, etc
     */
    SocketProtocol Type() const noexcept;

    /**
     * Get the raw fd
     */
    int Fd() const noexcept;

    uint64_t GetPeerAddrId() const noexcept;
    void SetPeerAddrId(uint64_t peerAddrId) noexcept;

    uint64_t GetConnId() const noexcept;
    void SetConnId(uint64_t id) noexcept;

    uint32_t GetPeerPid() const noexcept;
    void SetPeerPid(uint32_t pid) noexcept;

    uint32_t GetPeerFd() const noexcept;
    void SetPeerFd(uint32_t peerFd) noexcept;

    /*
     * Connection identity for logs: local_fd / conn_id / peer_ip:port / peer_fd / peer_pid.
     * Thread-local buffer — do not call twice in the same printf-style line.
     * peer_ip is emitted once SetPeerAddrId has run; peer_fd/peer_pid wait until peer_pid is bound.
     */
    const char *LogInfo() const noexcept;

public:
    virtual void RecordConnectionStats(bool) noexcept {}
    virtual bool IsBindRemote() = 0;

    /*
     * Local-close hook invoked by ubsocket_close before the fd is dropped.
     * No-op unless a transport keeps waiters (e.g., condvar broadcast).
     */
    virtual void OnLocalClose() noexcept {}

    /*
     * Actively notify the peer that closing this socket, e.g. post a
     * FIN-like message if the transport supports it (URMA CLOSE opcode).
     * @param timeout_ms: drain timeout override in ms; -1 (default) derives
     *                    from the socket's SO_LINGER shadow config.
     * @return true: the transport took over the fd (placeholder swap); the hold
     *               registry returns the fd number later — caller must NOT close it.
     *               false: caller still owns the fd and must close it (skipped,
     *               post failed, or placeholder degraded).
     */
    virtual bool PostCloseToPeer(int timeout_ms = -1) noexcept
    {
        (void)timeout_ms;
        return false;
    }

    /*
     * SOL_SOCKET/SO_LINGER transport hook (shadow config).
     * return 0: consumed by the transport; -1: not supported, caller falls
     * back to libc passthrough.
     */
    virtual int SetLingerOpt(const struct linger &value) noexcept
    {
        (void)value;
        return -1;
    }
    virtual int GetLingerOpt(struct linger &value) noexcept
    {
        (void)value;
        return -1;
    }

    virtual bool FdDuplicated() const noexcept
    {
        return false;
    }

    /*
     * shutdown(how) transport hook (half-close, SHUT_WR/SHUT_RD/SHUT_RDWR).
     * return 0: consumed by the transport; -1: not supported, caller falls
     * back to libc passthrough.
     */
    virtual int Shutdown(int how) noexcept
    {
        (void)how;
        return -1;
    }

    virtual void DeferClose() noexcept = 0;

    DEFINE_REF_OPERATION_FUNC_32

public:
    DECLARE_REF_COUNT_VARIABLE_32;                            /* ref count int32_t */
    SocketState state_ = SOCK_STAT_INIT;                      /* guarded by connect_state_lock_ */
    const SocketProtocol type_ = SocketProtocol::TCP;         /* type of ubsocket */
    SocketCreateType create_type_ = SOCK_CREATE_TYPE_UNKNOWN; /* created because of what */
    int raw_socket_ = -1;                                     /* fd of raw socket */
    int event_fd_ = -1;                                       /* event fd */
    uint64_t conn_add_id = 0;                                 /* packed peer address: (ipv4 << 16) | port, 0 = unset */
    mutable pthread_spinlock_t connect_state_lock_{};
    uint64_t conn_id_{0};                                     /* connection id, 0 means not negotiated */
    uint32_t peer_pid_{0};                                    /* peer OS pid, 0 if unbound */
    uint32_t peer_fd_{0};                                     /* peer socket fd, 0 if unbound */
};

ALWAYS_INLINE SocketState Socket::State() const noexcept
{
    (void)pthread_spin_lock(&connect_state_lock_);
    const SocketState state = state_;
    (void)pthread_spin_unlock(&connect_state_lock_);
    return state;
}

ALWAYS_INLINE SocketProtocol Socket::Type() const noexcept
{
    return type_;
}

ALWAYS_INLINE void Socket::State(const SocketState state) noexcept
{
    (void)pthread_spin_lock(&connect_state_lock_);
    state_ = state;
    (void)pthread_spin_unlock(&connect_state_lock_);
}

ALWAYS_INLINE int Socket::Fd() const noexcept
{
    return raw_socket_;
}

ALWAYS_INLINE uint64_t Socket::GetPeerAddrId() const noexcept
{
    return conn_add_id;
}

ALWAYS_INLINE void Socket::SetPeerAddrId(uint64_t peerAddrId) noexcept
{
    conn_add_id = peerAddrId;
}

ALWAYS_INLINE uint64_t Socket::GetConnId() const noexcept
{
    return conn_id_;
}

ALWAYS_INLINE void Socket::SetConnId(uint64_t id) noexcept
{
    conn_id_ = id;
}

ALWAYS_INLINE uint32_t Socket::GetPeerPid() const noexcept
{
    return peer_pid_;
}

ALWAYS_INLINE void Socket::SetPeerPid(uint32_t pid) noexcept
{
    peer_pid_ = pid;
}

ALWAYS_INLINE uint32_t Socket::GetPeerFd() const noexcept
{
    return peer_fd_;
}

ALWAYS_INLINE void Socket::SetPeerFd(uint32_t peerFd) noexcept
{
    peer_fd_ = peerFd;
}

struct ConnInfo {
    std::string peer_ip; // 对端IP地址
    int peer_fd = -1;    // 对端socket fd
    int type_fd = 0;     // 0 server; 1 client
    std::chrono::system_clock::time_point create_time;
};

struct RawConnInfoV4 {
    // TODO: 考虑内存分配, 优化变量类型
    std::string peer_ip; // 对端IP地址
    int peer_fd = -1;    // 对端socket fd
    int type_fd = 0;     // 0 server; 1 client
    std::chrono::system_clock::time_point create_time;
};

struct AsyncAcceptInfo {
    std::queue<std::tuple<int, struct sockaddr, socklen_t>> ready_queue;
    std::atomic<int32_t> asyncTaskNum{0U};
    u_mutex_t *lock = nullptr;
};

const std::string &SocketStateToStr(const SocketState value);
const std::string &SocketProtocolToStr(SocketProtocol value);
const std::string &SocketCreateTypeToStr(SocketCreateType value);
bool SocketStateValid(SocketState value);
bool SocketProtocolValid(SocketProtocol value);
bool SocketCreateTypeValid(SocketCreateType value);
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_CORE_TYPES_H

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

#include <arpa/inet.h> // INET6_ADDRSTRLEN

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "profiling/trace/ubsocket_trace.h"

namespace ock {
namespace ubs {
enum SocketState : uint8_t
{
    SOCK_STAT_INIT = 0,        /* init */
    SOCK_STAT_RAW_ESTABLISHED, /* the raw socket established */
    SOCK_STAT_ESTABLISHED,     /* all things established */
    SOCK_STAT_SHUTDOWN,        /* shutdown */
    SOCK_STAT_CLOSE,           /* closed */
                               /* add state before COUNT */
    SOCK_STATE_COUNT
};

enum class SocketType : uint8_t
{
    SOCK_TYPE_TCP = 0, /* only contains raw socket */
    SOCK_TYPE_UMQ,     /* an ubsocket based on umq */
    SOCK_TYPE_SHM,     /* an ubsocket based on shm */
    SOCK_TYPE_COUNT    /* add type before COUNT */
};

enum SocketCreateType : uint8_t
{
    SOCK_CREATE_TYPE_UNKNOWN = 0, /* unknown */
    SOCK_CREATE_TYPE_LISTEN,      /* created because of listen */
    SOCK_CREATE_TYPE_CONNECT,     /* created because of connect */
    SOCK_CREATE_TYPE_ACCEPT,      /* created because of accept */
                                  /* add here */
    SOCK_CREATE_TYPE_COUNT
};

enum class EpollRunnerType : uint8_t
{
    SHARE_JFR_RX_RUNNER = 0,     /* Share JFR Rx Epoll Runner */
    TRANSPORT_POOL_TX_RUNNER,    /* Transport Pool Tx Epoll Runner */
    TRANSPORT_POOL_EVENT_RUNNER, /* Transport Pool Event Epoll Runner */
};

struct ConnInfo {
    /* 定长 IP 字符串，理由同 RawConnInfoV4::peer_ip */
    char peer_ip[INET6_ADDRSTRLEN] = {}; // 对端IP地址
    int peer_fd = -1;                    // 对端socket fd
    int type_fd = 0;                     // 0 server; 1 client
    std::chrono::system_clock::time_point create_time;

    void SetPeerIp(const char *ip)
    {
        int ret = snprintf(peer_ip, sizeof(peer_ip), "%s", (ip != nullptr) ? ip : "");
        if (ret < 0) {
            peer_ip[0] = '\0';
        }
    }
};

struct RawConnInfoV4 {
    /* 定长 IP 字符串：std::string 每链路一份堆分配（IPv6 超 SSO 还会二次分配），
     * 改为 INET6_ADDRSTRLEN 内联缓冲，消除 basic_string::_M_mutate 热点 */
    char peer_ip[INET6_ADDRSTRLEN] = {}; // 对端IP地址
    int peer_fd = -1;                    // 对端socket fd
    int type_fd = 0;                     // 0 server; 1 client
    std::chrono::system_clock::time_point create_time;

    void SetPeerIp(const char *ip)
    {
        int ret = snprintf(peer_ip, sizeof(peer_ip), "%s", (ip != nullptr) ? ip : "");
        if (ret < 0) {
            peer_ip[0] = '\0';
        }
    }
};

class Socket;
using SocketPtr = Ref<Socket>;

class Socket {
public:
    Socket(int fd, SocketType type) : raw_socket_(fd), type_(type)
    {
    }
    virtual ~Socket()
    {
        if (split_trace_ != nullptr) {
            TRACE_FLUSH(split_trace_);
            delete split_trace_;
            split_trace_ = nullptr;
            split_trace_count_.fetch_sub(1);
        }
    }

    ALWAYS_INLINE SocketState State() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }

    void State(SocketState state)
    {
        state_.store(state, std::memory_order_release);
        if (state == SOCK_STAT_CLOSE) {
            TRACE_FLUSH(split_trace_);
        }
    }

    SocketType Type() const noexcept
    {
        return type_;
    }

    int Fd() const noexcept
    {
        return raw_socket_;
    }

    void TryCreateSplitTrace()
    {
        if (!GlobalSetting::UBS_SPLIT_TRACE_ENABLED) {
            return;
        }

        if ((GlobalSetting::UBS_SPLIT_TRACE_LEVEL & SplitTraceLevel::LEVEL_UBSOCKET) == SplitTraceLevel::LEVEL_NONE) {
            return;
        }

        uint32_t current_count = split_trace_count_.load(std::memory_order_relaxed);
        while (current_count < GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS) {
            uint32_t new_count = current_count + 1;
            if (split_trace_count_.compare_exchange_weak(current_count, new_count, std::memory_order_acq_rel)) {
                split_trace_ = new SplitTrace();
                break;
            }
        }
    }

    /* 连接身份由 socket 自持（原分散在 acceptor/connector 两份 ops 的 conn_info 中），
     * 无 connector 亦可判定角色：未走过 connect 路径即非 client */
    ALWAYS_INLINE bool IsClient() const noexcept
    {
        return conn_info_.type_fd == 1;
    }

public:
    virtual int GetTxFd() = 0;
    virtual bool IsBindRemote() = 0;
    virtual Result AddTxEvent(const SocketPtr &sock, int epoll_fd, struct epoll_event *event) = 0;
    virtual Result DelTxEvent(const SocketPtr &sock, int epoll_fd) = 0;
    virtual bool ShouldRegisterTxEvent() = 0;
    virtual Result ProcessEpollEvent(struct epoll_event &event) = 0;
    DEFINE_REF_OPERATION_FUNC

public:
    DECLARE_REF_COUNT_VARIABLE;                               /* ref count int16_t */
    int raw_socket_ = -1;                                     /* fd of raw socket */
    std::atomic<SocketState> state_{SOCK_STAT_INIT};            /* state of ubsocket */
    SocketType type_ = SocketType::SOCK_TYPE_TCP;             /* type of ubsocket */
    SocketCreateType create_type_ = SOCK_CREATE_TYPE_UNKNOWN; /* created because of what */
    SplitTrace *split_trace_ = nullptr;
    /* TxCqePoller bookkeeping (see TxCqePoller::MarkActive / AddSocket):
     * tx_poller_active_ — this socket is in the poller's active set (needs
     *   per-round attention: in-flight TX WRs, pending/posted READs, deadline
     *   pins). Set by whoever creates such work, cleared by the poller once
     *   it finds nothing left to do. Idle sockets cost the poller nothing.
     * tx_poller_slot_ — index in the poller's registry (-1 = not registered);
     *   makes AddSocket/DelSocket O(1). Guarded by the poller's mutex_. */
    std::atomic<bool> tx_poller_active_{false};
    std::atomic<int32_t> tx_poller_slot_{-1};
    static std::atomic<uint32_t> split_trace_count_;
    RawConnInfoV4 conn_info_;                                 /* 连接身份（对端IP/fd/角色/建链时间） */
};

const std::string &SocketStateToStr(SocketState value);
const std::string &SocketTypeToStr(SocketType value);
const std::string &SocketCreateTypeToStr(SocketCreateType value);
bool SocketStateValid(SocketState value);
bool SocketTypeValid(SocketType value);
bool SocketCreateTypeValid(SocketCreateType value);
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_CORE_TYPES_H

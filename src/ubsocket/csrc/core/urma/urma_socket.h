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
#ifndef UBS_COMM_URMA_SOCKET_H
#define UBS_COMM_URMA_SOCKET_H

#include <map>
#include <mutex>

#include "core/ubsocket_socket.h"
#include "urma_backend.h"
#include "urma_setting.h"
#include "urma_socket_buf.h"
#include "urma_socket_types.h"
#include "urma_wrapper.h"
#include "jetty/urma_jetty_abstract.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;

class UrmaRxOps; /* defined in urma_data_rx_ops.h (included only by .cpp; avoids the include cycle) */

struct UrmaSockSegExInfo; /* defined in urma_socket_seg_ex.h */

/*
 * Installed onto an UrmaSocket by the event poll it is registered on. When the socket becomes
 * readable, NotifySocketReadable asks the notifier to surface the event without a kernel wakeup
 * (inline record into the poll's pending-readable queue). The notifier returns false when it
 * cannot deliver inline (different thread, non-dispatcher poll, socket not registered there) and
 * the socket then falls back to writing its eventfd.
 *
 * Keeping this behind an interface keeps the socket layer independent of the poll implementation
 * (in particular of the poll's thread-local "active wait" bookkeeping).
 */
class UrmaReadableNotifier {
public:
    virtual ~UrmaReadableNotifier() = default;

    /* @return true if the readable event was delivered inline; false -> caller uses the eventfd. */
    virtual bool NotifyReadable(UrmaSocket &sock) noexcept = 0;
};

constexpr uint32_t URMA_SOCKET_MASK_LINK_SWITCH = 0x1; /* bit 0: link switch enabled */
constexpr uint32_t URMA_SOCKET_MASK_DEGRADE = 0x2;     /* bit 1: degrade to tcp enabled */
constexpr uint32_t URMA_SOCKET_MASK_BIND_REMOTE = 0x4; /* bit 2: remote resources bound (local state, never on wire) */

ALWAYS_INLINE Result SocketMaskToErrnoFlag(uint32_t conn_flag)
{
    Result ret = 0;
    if ((conn_flag & URMA_SOCKET_MASK_DEGRADE) != 0) {
        ret |= UBS_DEGRADABLE_MASK;
    }
    if ((conn_flag & URMA_SOCKET_MASK_LINK_SWITCH) != 0) {
        ret |= UBS_RETRYABLE_MASK;
    }
    return ret;
}

class UrmaSocket : public SocketBase {
public:
    explicit UrmaSocket(int fd) noexcept;
    ~UrmaSocket() override
    {
        UnInitialize();
    }

    Result Initialize() noexcept override;
    void UnInitialize() noexcept override;
    Result InitBufs(uint32_t send_kb, uint32_t recv_kb) noexcept;

    Result CreateUrmaResources();
    void DestroyUrmaResources();

    Result ExchangeSocketResources(bool send_first = true);

    /*
     * 全异步 server 建链专用入口（无 friend 注入通道，供外部状态机复用本 socket 资源状态）：
     * - BuildLocalSegExInfo: CreateUrmaResources() 完成后调用，填充本端段信息 wire 帧，
     *   并缓存本端控制面 target seg 供 ImportPeerSegments/CommitRemotePeer 使用。
     * - ImportPeerSegments: 收到对端段信息后调用（重活线程），导入对端 jetty、注册对端段、
     *   绑定本地收包 seg 并预投空 recv WR。
     * - CommitRemotePeer: 收到对端 ack 后调用（轻量），记录对端地址信息并置 bind-remote。
     * 以上方法与同步路径的阻塞流程互不共享，仅在本 socket 对象上做等价的状态推进。
     */
    Result BuildLocalSegExInfo(UrmaSockSegExInfo &local) noexcept;
    Result ImportPeerSegments(const UrmaSockSegExInfo &peer) noexcept;
    void CommitRemotePeer(const UrmaSockSegExInfo &peer) noexcept;

    UrmaAbstractJettyPtr Jetty() const
    {
        return jetty_;
    }

    /* CQE 分发入口判活: 仅拦截 jetty_ 为空的场景 (fd 复用后尚未建链的新 socket,
     * 以及 DestroyUrmaResources 已执行完置空的 socket), 其上的晚到 CQE 不可分发处理。
     * 注意: 本校验是普通非原子读, 与 DestroyUrmaResources (ctrl_mutex_ 下 Destroy 后置空)
     * 之间无同步语义 —— 判活通过到后续使用之间仍存在并发销毁的 TOCTOU 窗口;
     * 本校验只消除空指针面, 不覆盖并发销毁竞态 (UAF 由 Ref 对象存活语义兜底) */
    bool JettyReady() const
    {
        return jetty_ != nullptr;
    }

    /* fd 世代号(per-fd epoch): 进程级按 fd 索引的世代表, 仅同一 fd 被复用(重新构造
     * UrmaSocket)时自增, 构造时盖章到本 socket 发出的所有 user_ctx; fd 复用后新旧
     * socket 世代不同, CQE 分发时比对即可识别并丢弃上一连接的晚到 CQE。
     * 位宽不变量: 返回值必须与 SenderCRContext.gen 同宽(低 10 位) —— 成员存的是
     * fd epoch 全量值(uint32_t), 盖章侧被 SenderCRContext 构造掩到 10 位, 比对侧
     * 必须同样掩码, 否则同一 fd 复用 1024 次后 epoch >= 1024 时盖章值回绕而比对值
     * 不回绕, 恒不相等, 该 fd 上所有 CQE 被误判陈旧丢弃, 连接静默挂死。
     * 注意: 若未来支持同一对象 DestroyUrmaResources 后再 CreateUrmaResources 复用,
     * 须在销毁点提升 gen 并重新给 empty_recv_wr_ 等在途 WR 盖章, 否则旧 jetty 的晚到
     * CQE 会因 gen 相同被放行 */
    uint16_t CqeGeneration() const
    {
        return static_cast<uint16_t>(cqe_generation_ & 0x3FF);
    }

    /* Raw fd generation (uint32 storage, 16-bit value domain: the per-fd epoch table
     * fetch_add is uint16_t). Used as the flow-control wait-table key to tell connections
     * apart across fd reuse; constant for the socket's lifetime, readable on any thread. */
    uint32_t SockGeneration() const noexcept
    {
        return cqe_generation_;
    }

    bool IsBindRemote() override;

    uint32_t GetPeerVersion() const
    {
        return peer_version_;
    }

    void SetPeerVersion(uint32_t version)
    {
        peer_version_ = version;
    }

    IdentifyNode GetPeerNode() const
    {
        return peer_node_;
    }

    void SetTransMode(ub_trans_mode mode)
    {
        trans_mode = mode;
    }

    urma_transport_mode_t GetUrmaTransMode()
    {
        return UrmaTransModeOf(trans_mode);
    }

    urma_tp_type_t GetUrmaTpType()
    {
        return UrmaTpTypeOf(trans_mode);
    }

    void SetSocketFlags(uint32_t mask)
    {
        socket_flags.fetch_or(mask, std::memory_order_release);
    }

    uint64_t GetConnId() const
    {
        return conn_id_;
    }

    void SetConnId(uint64_t id)
    {
        conn_id_ = id;
    }

    bool DegradeEnable()
    {
        return (socket_flags.load(std::memory_order_relaxed) & URMA_SOCKET_MASK_DEGRADE) != 0;
    }

    bool LinkSwitchEnable()
    {
        return (socket_flags.load(std::memory_order_relaxed) & URMA_SOCKET_MASK_LINK_SWITCH) != 0;
    }

    UrmaAliveInfoPtr GetAliveInfo()
    {
        return alive_Info_;
    }

    int NotifySocketReadable();
    int NotifyClosed();
    /* Exposes the receive-side ops for the flow-control adapter, which drains the parked
     * READ chains of the connection addressed by (fd, sockGeneration). */
    UrmaRxOps *GetUrmaRxOps() noexcept;
    /* Closed state check: after NotifyClosed injects, HUP bit is persistent */
    bool IsClosed() const
    {
        return (GetReachEpollEvents() & EPOLLHUP) != 0;
    }

    /* graceful close — peer sent CLOSE (FIN-like), readv returns 0/EOF after drain */
    bool IsPeerClosed() const noexcept
    {
        return peer_close_.load(std::memory_order_relaxed) == PeerCloseState::CLOSED;
    }

    /* abnormal close — connection-level error CQE, readv returns -1/ECONNRESET */
    bool IsPeerReset() const noexcept
    {
        return peer_close_.load(std::memory_order_relaxed) == PeerCloseState::RESET;
    }

    void OnPeerClose() noexcept;
    void OnPeerReset() noexcept;

    /* peer half-closed its write side (SHUTDOWN opcode, FIN-like) — readv drains then EOF,
     * but peer still receives: our close must still post CLOSE (unlike CLOSED) */
    void OnPeerShutdownWrite() noexcept;
    /* 对端已进入 CLOSED/RESET 时返回 false (终态覆写了半关闭态) */
    bool IsPeerWriteShutdown() const noexcept
    {
        return peer_close_.load(std::memory_order_relaxed) == PeerCloseState::SHUT_WR;
    }
    /* local SHUT_WR done — writev gated with EPIPE */
    bool IsWriteShutdown() const noexcept
    {
        return (static_cast<uint8_t>(local_close_.load(std::memory_order_relaxed)) &
                static_cast<uint8_t>(LocalCloseState::SHUT_WR)) != 0;
    }
    /* local SHUT_RD done — readv returns 0/EOF immediately */
    bool IsReadShutdown() const noexcept
    {
        return (static_cast<uint8_t>(local_close_.load(std::memory_order_relaxed)) &
                static_cast<uint8_t>(LocalCloseState::SHUT_RD)) != 0;
    }
    /* shutdown(how) half-close — SHUT_WR posts a SHUTDOWN notification to the peer,
     * SHUT_RD gates local reads. return 0 on success, -1 with errno (EINVAL/ENOTCONN) */
    int Shutdown(int how) noexcept override;
    /* SHUTDOWN WR flushed (send CQE) — release the ctrl slot; */
    void OnPostCtrlOnlyNotificationFinished(uint64_t buf_offset_units) noexcept;

    bool PostCloseToPeer(int timeout_ms = -1) noexcept override;

    /* SO_LINGER shadow config: drain timeout derived from linger on close. */
    int SetLingerOpt(const struct linger &value) noexcept override;
    int GetLingerOpt(struct linger &value) noexcept override;

    void HandleRecvCqe(const WriteImmData &imm);
    void HandlePostWrite(const WriteImmData &imm);
    void HandleWriteInBandAck(const WriteImmData &imm);
    void HandlePreWrite(const WriteImmData &imm);
    void HandleWriteInBand(const WriteImmData &imm);
    void DataReadFinished(uint32_t seq_no);

    /*
     * 回执身份校验: 发送路径 (WriteInline/WriteZeroCopy) 在 post 成功前登记在途消息,
     * 回执 (POST_WRITE/WRITE_IN_BAND_ACK) 按 imm 携带的 seq 查表并比对 offset,
     * 匹配才释放; 发送失败用 Untrack 回滚; 连接销毁时 Clear 摘除全部残留并释放
     * 未决 block_refs。
     */
    void TrackPendingTxMsg(uint64_t seq, uint64_t offset, uint32_t size, void *user_ctx) noexcept;
    void UntrackPendingTxMsg(uint64_t seq) noexcept;
    void ClearPendingTxMsgs() noexcept;

    void PostEmptyRecvWorkerRecords(uint32_t count = 1);
    /*
     * JFS (SQ) depth: 220% of the ring slots, capped at the JFS hardware limit (8K). The SQ is
     * shared by READ WRs, control ACKs (POST_WRITE / WRITE_IN_BAND_ACK) and outgoing data
     * WRITE_WITH_IMM, so the same 2x headroom is kept here as for the JFR. Used as the JFS depth and
     * for the notify cadence.
     */
    ALWAYS_INLINE uint32_t CalcJfsDepth() const
    {
        return CalcJfsDepthOf(recv_buf_size_);
    }
    /*
     * JFR (RQ) depth: 220% of the ring slots. A single connection's JFR recv WRs are consumed by the
     * peer's data WRITE_WITH_IMM AND by its ACKs (POST_WRITE / WRITE_IN_BAND_ACK); each stream is
     * bounded by one send ring (~slots), so 2x covers the sum and 2.2x leaves headroom. Capped at the
     * JFC/receive-side hardware limit (32K). The number of pre-posted recv WRs must equal this value.
     */
    ALWAYS_INLINE uint32_t CalcJfrDepth() const
    {
        return CalcJfrDepthOf(recv_buf_size_);
    }

    bool ExchangeSocketReadableReady(bool b)
    {
        return socket_readable_ready_.exchange(b, std::memory_order_acq_rel);
    }

    void SetSocketReadableReady(bool b)
    {
        socket_readable_ready_.store(b, std::memory_order_release);
    }

    void SetReachEpollEvents(uint32_t events)
    {
        reach_epoll_events_.store(events, std::memory_order_relaxed);
    }

    uint32_t FetchOrReachEpollEvents(uint32_t events)
    {
        /* acq_rel: pairs with clear-side FetchAnd via release/acquire,
         * ensures post-clear re-check sees pre-set state writes */
        return reach_epoll_events_.fetch_or(events, std::memory_order_acq_rel);
    }

    uint32_t FetchAndReachEpollEvents(uint32_t events)
    {
        /* acq_rel: pairs with set-side FetchOr via release/acquire,
         * ensures post-clear re-check sees notifier's prior state writes */
        return reach_epoll_events_.fetch_and(~events, std::memory_order_acq_rel);
    }

    uint32_t GetReachEpollEvents() const
    {
        return reach_epoll_events_.load(std::memory_order_relaxed);
    }

    /* The poll this socket is registered on may deliver readable events inline. */
    void SetReadableNotifier(UrmaReadableNotifier *notifier) noexcept
    {
        readable_notifier_.store(notifier, std::memory_order_release);
    }

    UrmaReadableNotifier *GetReadableNotifier() const noexcept
    {
        return readable_notifier_.load(std::memory_order_acquire);
    }

    void OnLocalClose() noexcept override;

    UrmaContextPtr GetContext() noexcept
    {
        return context_;
    }

protected:
    int DoNotifyWritable() override;

private:
    int DeliverReadable();
    /* Transport resources detached from the socket under ctrl_mutex_. Destroying the bundle must
     * happen OUTSIDE ctrl_mutex_ (jetty/jfr/jfs delete can take hundreds of ms; holding the lock
     * across it stalls control posts and, if the waiter is a shared poller/worker, other sockets). */
    struct DetachedUrmaResources {
        UrmaAbstractJettyPtr jetty;
        UrmaSockBufPtr send_buf;
        UrmaContextPtr context;
        void *buffer{nullptr};
        UrmaIoBufferPool *allocator{nullptr};
    };
    /* Detach under ctrl_mutex_ (fast, O(1)). include_io_buffers=true also detaches send_buf_ and
     * the recv/send buffer allocation (destructor path); false keeps them in place (error path). */
    DetachedUrmaResources DetachUrmaResources(bool include_io_buffers) noexcept;
    /* Destroy a detached bundle. MUST NOT be called while holding ctrl_mutex_. */
    static void DestroyDetachedUrmaResources(DetachedUrmaResources &&res) noexcept;
    /* Detach transport resources and hand them to the dedicated reaper thread (see
     * UrmaResourceReaper). Used on the destructor path to avoid running heavyweight
     * jetty/jfr/jfs destroy inline on the upper layer's thread. */
    void DeferDestroyUrmaResources() noexcept;
    Result DoExchangeSocketResources(bool send_first);
    Result PostShutdownWriteToPeer() noexcept;

    /*
     * 在途消息登记表条目。回执仅携带 16-bit buffer_offset, 且回执本身的 DMA 会把
     * 对端 recv_buf 槽位 head 原样写回本端 send_buf 同 offset —— 迟到/重复/错位
     * 回执会覆盖槽位内容 (含旧消息的 user_ctx 指针), 因此槽位 head 不可作为释放
     * 依据; 必须按回执 imm 携带的 seq 查本表并比对 offset, 匹配才 Release 并删除
     * block_refs, 查无或错配一律丢弃, 不触碰内存。
     */
    struct UrmaTxPendingMsg {
        uint64_t offset;      /* send_buf 字节偏移 */
        uint32_t size;        /* 分配尺寸 (Release 参数) */
        void *user_ctx;       /* PRE_WRITE: std::vector<BlockRef>*; inline 消息为 nullptr */
        uintptr_t trace_time; /* 发送时刻 (profiling) */
    };
    /* 按 seq 查表并比对 offset, 命中则摘除条目返回 true; 查无/错配返回 false (错配不摘除,
     * 该 seq 的真实回执仍可能随后到达) */
    bool TakePendingTxMsg(uint64_t seq, uint64_t offset, UrmaTxPendingMsg &out) noexcept;

    /* 在途消息登记表: seq → 发送参数。写路径登记/摘除, poller 线程回执时消费 */
    std::mutex tx_pending_mutex_;
    std::map<uint64_t, UrmaTxPendingMsg> tx_pending_msgs_;

    Result PostCtrlOnlyNotification(IOOpcode opcode, OneSideSenderType notify) noexcept;
    bool CanKeepAlive() noexcept;

    /* 对端状态推进: 终态 (CLOSED/RESET) 吸收后续事件, 其余按序前进  */
    void AdvancePeerCloseState(PeerCloseState next) noexcept;
    /* 本端半关闭置位: 位或合并 (SHUT_WR + SHUT_RD → SHUT_RDWR) */
    void MergeLocalCloseState(LocalCloseState next) noexcept;

    UrmaAbstractJettyPtr jetty_; /* could be dedicated jetty or shared (virtual) jetty */
    uintptr_t send_buf_addr_ = 0; /* dedicate send buffer, i.e. not shared */
    uintptr_t recv_buf_addr_ = 0; /* dedicate send buffer, i.e. not shared */
    uintptr_t rmt_send_buf_addr_ = 0;
    uintptr_t rmt_recv_buf_addr_ = 0;
    uint32_t send_buf_size_ = 0;       /* size of dedicate send buffer, max size 4GB */
    uint32_t recv_buf_size_ = 0;       /* size of dedicate recv buffer, max size 4GB */
    UrmaSockBufPtr send_buf_{nullptr}; /* local/send buffer and remote buffer allocator */
    UrmaContextPtr context_{nullptr};
    UrmaJfcPtr jfc_{nullptr};
    urma_target_seg_t *local_ctrl_target_seg_{nullptr};
    UrmaAliveInfoPtr alive_Info_{nullptr};

    urma_user_tseg_t remote_user_tseg{};
    ub_trans_mode trans_mode{RM_CTP};
    std::atomic<uint32_t> socket_flags{0};
    std::mutex ctrl_mutex_; /* serializes control posts with transport resource destruction */

    IdentifyNode peer_node_{};
    uint32_t remote_uasid_{0};
    uint32_t peer_version_{0};
    /* fd 世代号 (CqeGeneration), 构造时从 per-fd 世代表取值; 置于 uint32 组避免
     * 夹在指针与 8 字节成员间产生对齐填充 */
    uint32_t cqe_generation_{0};
    uint64_t conn_id_{0}; /* acceptor-assigned connection id, 0 means not negotiated yet */
    std::atomic<uint32_t> reach_epoll_events_{0};
    std::atomic<bool> socket_readable_ready_{false};                  // socket初始状态为不可读
    std::atomic<PeerCloseState> peer_close_{PeerCloseState::NONE};    /* 对端: SHUT_WR/CLOSED/RESET */
    std::atomic<LocalCloseState> local_close_{LocalCloseState::NONE}; /* 本端: SHUT_WR/SHUT_RD 位 */
    std::atomic<UrmaReadableNotifier *> readable_notifier_{nullptr};  /* poll that may deliver readable inline */
    /* SO_LINGER 影子配置 */
    struct linger linger_ = {0, 0};

    static bool IsAbortiveLinger(const struct linger &l) noexcept
    {
        return l.l_onoff != 0 && l.l_linger == 0;
    }
    static uint32_t LingerToDrainTimeoutMs(const struct linger &l) noexcept
    {
        return l.l_onoff == 0 ? 0U : static_cast<uint32_t>(l.l_linger) * 1000U;
    }

    urma_sge_t empty_recv_sge_;
    urma_jfr_wr_t empty_recv_wr_;

    std::atomic<bool> locally_closed_{false};

    friend class UrmaAcceptorOps;
    friend class UrmaConnOps;
    friend class UrmaConnectorOps;
    friend class UrmaTxOps;
    friend class UrmaRxOps;
    friend class QueueRxDispatcher; /* drains deferred events: re-reads seq from recv_buf */
    friend class UrmaAliveManager;
};
using UrmaSocketPtr = Ref<UrmaSocket>;

ALWAYS_INLINE int UrmaSocket::DoNotifyWritable()
{
    PROF_START(___URMA_EVENT_WRITE);
    FetchOrReachEpollEvents(EPOLLOUT);
    auto ret = eventfd_write(event_fd_, 1);
    PROF_END(___URMA_EVENT_WRITE, true);
    return ret;
}

ALWAYS_INLINE int UrmaSocket::NotifyClosed()
{
    PROF_START(___URMA_EVENT_CLOSED);
    FetchOrReachEpollEvents(EPOLLHUP | EPOLLRDHUP);
    auto ret = eventfd_write(event_fd_, 1);
    PROF_END(___URMA_EVENT_CLOSED, true);
    return ret;
}

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SOCKET_H

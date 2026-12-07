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

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "core/ubsocket_conn_types.h"
#include "core/ubsocket_socket.h"
#include "jetty/urma_jetty_abstract.h"
#include "jetty/urma_jetty_shared.h"
#include "tx_rx/urma_data_rx_handler.h"
#include "tx_rx/urma_data_tx_plan.h"
#include "tx_rx/urma_data_tx_send_buf.h"
#include "tx_rx/urma_data_ring_buf.h"
#include "urma_backend.h"
#include "urma_periodic_manager.h"
#include "urma_setting.h"
#include "urma_socket_types.h"
#include "urma_wrapper.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;

class UrmaRxOps; /* defined in urma_data_rx_ops.h (included only by .cpp; avoids the include cycle) */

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

constexpr uint16_t URMA_SOCKET_MASK_LINK_SWITCH = 0x1; /* bit 0: link switch enabled */
constexpr uint16_t URMA_SOCKET_MASK_DEGRADE = 0x2;     /* bit 1: degrade to tcp enabled */
constexpr uint16_t URMA_SOCKET_MASK_BIND_REMOTE = 0x4; /* bit 2: remote resources bound (local state, never on wire) */
constexpr uint16_t URMA_SOCKET_MASK_TCP_DUPED = 0x8;   /* bit 3: TCP fd replaced by /dev/null (local state, never on wire) */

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

class UrmaSockBuf;
class UrmaIoBufferPool;

class UrmaSocket : public SocketBase {
public:
    explicit UrmaSocket(int fd) noexcept;
    ~UrmaSocket() override
    {
        UnInitialize();
    }

    Result Initialize() noexcept override;
    void UnInitialize() noexcept override;
    Result InitBufs(uint32_t buf_kb) noexcept;

    /* Local target segment backing the send ring; falls back to the recv segment for the
     * legacy/test single-buffer layout. */
    urma_target_seg_t *SendSeg() const noexcept
    {
        return local_ctrl_target_seg_;
    }

    UrmaSockBuf *SendBuf() const noexcept
    {
        return send_buf_.Get();
    }

    uintptr_t SendBufAddr() const noexcept
    {
        return send_buf_addr_;
    }

    Result CreateUrmaResources();
    void DestroyUrmaResources();
    Result BindConnBufResources() noexcept;
    void ReleaseConnBufResources() noexcept;

    Result ExchangeSocketResources(bool send_first = true, ConnRole role = ConnRole::kClient);

    std::string GetStatPeerIp() const noexcept;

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
    void BindPeerInfo(const UrmaSockExInfo &ex) noexcept;
    Result ImportPeerSegments(const UrmaSockSegExInfo &peer) noexcept;
    void CommitRemotePeer(const UrmaSockSegExInfo &peer) noexcept;

    UrmaAbstractJettyPtr Jetty() const
    {
        return jetty_;
    }

    /**
     * @brief Typed view of the jetty when the pool runs in the shared mode
     *
     * @return the shared jetty, nullptr when the jetty is dedicated or not created yet
     */
    UrmaSharedJettyPtr SharedJetty() noexcept
    {
        if (UNLIKELY(jetty_ == nullptr)) {
            return nullptr;
        }
        return !jetty_->IsDedicated() ? RefStaticCast<UrmaSharedJetty>(jetty_) : nullptr;
    }

    urma_jetty_id_t SharedCtrlRawJettyId() noexcept
    {
        auto shared = SharedJetty();
        return shared != nullptr ? shared->RawCtrlJettyId() : urma_jetty_id_t();
    }

    uint32_t SharedCtrlJettyToken() noexcept
    {
        auto shared = SharedJetty();
        return shared != nullptr ? shared->CtrlToken() : 0;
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
     * 位宽: 成员为 uint8_t, 有效世代空间 128(低 7 位); SenderCRContext.gen 为 8 bit,
     * WriteImmData::ubsocket.gen 为 7 bit, 两者都直接容纳该值, 盖章侧与比对侧无需掩码即可
     * 保持一致(误放行需同一 fd 在晚到 CQE 存活窗口内被复用 128 次)。
     * 注意: 若未来支持同一对象 DestroyUrmaResources 后再 CreateUrmaResources 复用,
     * 须在销毁点提升 gen 并重新给已投递的 recv WR 盖章, 否则旧 jetty 的晚到
     * CQE 会因 gen 相同被放行 */
    uint8_t CqeGeneration() const
    {
        return cqe_generation_;
    }

    /* Raw fd generation (uint32 storage, 7-bit value domain: the per-fd epoch table fetch_add
     * is masked to 0x7F to match WriteImmData::ubsocket.gen). Used as the flow-control
     * wait-table key to tell connections apart across fd reuse; constant for the socket's
     * lifetime, readable on any thread. */
    uint32_t SockGeneration() const noexcept
    {
        return cqe_generation_;
    }

    bool IsBindRemote() override;
    void RecordConnectionStats(bool isClient) noexcept override;
    bool GetSocketStatInfo(StatDataEntry &row) const noexcept;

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

    void SetSocketFlags(uint16_t mask)
    {
        socket_flags.fetch_or(mask, std::memory_order_release);
    }

    bool DegradeEnable()
    {
        return (socket_flags.load(std::memory_order_relaxed) & URMA_SOCKET_MASK_DEGRADE) != 0;
    }

    bool LinkSwitchEnable()
    {
        return (socket_flags.load(std::memory_order_relaxed) & URMA_SOCKET_MASK_LINK_SWITCH) != 0;
    }

    bool FdDuplicated() const noexcept override
    {
        return (socket_flags.load(std::memory_order_relaxed) & URMA_SOCKET_MASK_TCP_DUPED) != 0;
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

    /* Table-free ack dedup validation: range check -> null/sentinel direction -> seq
     * comparison; on failure, log, drop, and return nullptr. expect_refs=true is the
     * data-message path (requires a real pointer), false the inline/ctrl path
     * (requires the sentinel) */
    UrmaMessageHead *ValidateAckSlot(const WriteImmData &imm, bool expect_refs, uintptr_t &user_ctx_out) noexcept;

    /* Disconnect fallback: when acks no longer arrive, walk the ring's in-flight window
     * to reclaim data-message block_refs */
    void ReleasePendingTxMsgs() noexcept;

    /* Error-CQE / connection-break: return this socket's in-flight TX credit so parked writers
     * resume. Must not walk pages/block_refs (races a live writer: free-list corruption / UAF);
     * teardown reclaims them. Idempotent via exchange(0). */
    void ReleaseInFlightTxCredit() noexcept;

    /* Return TX credit through the per-socket ledger: first consume any credit pre-released by
     * idle reclaim, then release the remainder to the pool. useShard=true uses the poller release
     * shard (ACK path); false releases directly (teardown path). */
    void ReleaseTxCreditWithLedger(uint64_t bytes, bool useShard) noexcept;

    /* Charge bookkeeping: track bytes admitted from the TX pool for this socket. */
    void IncreaseTxInflight(uint64_t bytes) noexcept
    {
        tx_inflight_credit_.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
    }

    /* Claim up to bytes of in-flight credit; returns the claimed amount (0 if already drained). */
    uint64_t DecreaseTxInflight(uint64_t bytes) noexcept;

    /* Idle reclaim: credit the per-socket ledger so later ACKs/teardown consume it
     * instead of double-releasing to the pool. Called with the park demand. */
    void ReclaimIdleCredit(uint64_t bytes) noexcept
    {
        tx_reclaimed_credit_.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
    }

    void PostEmptyRecvWorkerRecords(urma_target_seg_t *seg = nullptr, uint32_t count = 1) noexcept;
    /*
     * JFS (SQ) depth: 220% of the ring slots, capped at the JFS hardware limit (8K). The SQ is
     * shared by READ WRs, control ACKs (POST_WRITE / WRITE_IN_BAND_ACK) and outgoing data
     * WRITE_WITH_IMM, so the same 2x headroom is kept here as for the JFR. Used as the JFS depth and
     * for the notify cadence.
     */
    ALWAYS_INLINE uint32_t CalcJfsDepth() const
    {
        return CalcJfsDepthOf(conn_buf_size_);
    }
    /*
     * JFR (RQ) depth: 220% of the ring slots. A single connection's JFR recv WRs are consumed by the
     * peer's data WRITE_WITH_IMM AND by its ACKs (POST_WRITE / WRITE_IN_BAND_ACK); each stream is
     * bounded by one send ring (~slots), so 2x covers the sum and 2.2x leaves headroom. Capped at the
     * JFC/receive-side hardware limit (32K). The number of pre-posted recv WRs must equal this value.
     */
    ALWAYS_INLINE uint32_t CalcJfrDepth() const
    {
        return CalcJfrDepthOf(conn_buf_size_);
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

    // TODO: 确认方法是否都在使用
    ConnBufMode GetConnBufMode() const noexcept
    {
        return conn_buf_mode_;
    }

    RxDataHandler *ConnBufRxHandler() noexcept
    {
        return rx_data_handler_.get();
    }

    bool InlineCqeReleaseEnabled() const noexcept
    {
        return conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF &&
               (peer_conn_buf_caps_ & UBS_CONN_BUF_CAP_INLINE_CQE_RELEASE) != 0;
    }

    /* Shared small-IO SEND completion: buf_id is carried in SenderCRContext.seq_no. */
    void HandleInlineSendCompletion(uint32_t buf_id) noexcept;
    /* Error/flush completion for a shared small-IO send. Idempotent. */
    void ReleaseInlineSendBuf(uint32_t buf_id) noexcept;

    void SetPathInfo(int32_t path_id, int32_t local_active_index) noexcept
    {
        path_id_ = path_id;
        local_active_index_ = local_active_index;
    }

    int32_t PathId() const noexcept
    {
        return path_id_;
    }

    int32_t LocalActiveIndex() const noexcept
    {
        return local_active_index_;
    }

    void SetDstIp(uint32_t dst_ip) noexcept
    {
        dst_ip_ = dst_ip;
    }

    uint32_t DstIp() const noexcept
    {
        return dst_ip_;
    }

protected:
    int DoNotifyWritable() override;

private:
    ALWAYS_INLINE void AddTxAckInflight() noexcept
    {
        auto &timer = tx_ack_timer_;
        auto &count = timer.tx_inflight_count_;
        auto inflight = count.load(std::memory_order_relaxed);
        while (true) {
            if (inflight == 0) {
                SpinLockGuard guard(timer.timer_spin_lock_);
                inflight = count.load(std::memory_order_relaxed);
                if (inflight == 0) {
                    /* Publish a new in-flight period after clearing its send timestamp. */
                    timer.tx_last_time_.store(0, std::memory_order_relaxed);
                    count.store(1, std::memory_order_release);
                    return;
                }
            }
            if (count.compare_exchange_weak(inflight, inflight + 1, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return;
            }
        }
    }

    template <typename Post>
    urma_status_t PostTrackedData(Post post, bool expectsAck = true) noexcept
    {
        if (!expectsAck || !TracksTxAck()) {
            return post();
        }
        /* An ACK can be consumed before post() returns. */
        AddTxAckInflight();
        const auto status = post();
        if (UNLIKELY(status != URMA_SUCCESS)) {
            tx_ack_timer_.tx_inflight_count_.fetch_sub(1, std::memory_order_relaxed);
        }
        return status;
    }

    ALWAYS_INLINE urma_status_t PostTrackedWrite(const urma_rw_wr_t &wr, uint64_t userCtx, uint64_t seqNo) noexcept
    {
        const auto completeEnable = seqNo % (CalcJfsDepth() / 4) == 0 ? 1U : 0U;
        return PostTrackedData([&] { return jetty_->PostWriteImm(wr, userCtx, completeEnable); });
    }

    bool TracksTxAck() const noexcept
    {
        return UrmaSetting::UBS_TX_ACK_TIMEOUT_MS != 0 && create_type_ == SOCK_CREATE_TYPE_CONNECT;
    }
    bool CanMonitorTxAck() noexcept;
    bool TryMarkTxAckBroken() noexcept;
    void RecordBrokenConn() noexcept
    {
        UrmaBackend::Instance().RecordBrokenConn(GetPeerAddrId(), GetConnId());
    }
    void OnDataAck() noexcept;
    void RecordLastTxTime() noexcept;

    int DeliverReadable();
    void CaptureServerPeerAddrId() noexcept;
    /* Transport resources detached from the socket under ctrl_mutex_. Destroying the bundle must
     * happen OUTSIDE ctrl_mutex_ (jetty/jfr/jfs delete can take hundreds of ms; holding the lock
     * across it stalls control posts and, if the waiter is a shared poller/worker, other sockets). */
    struct DetachedUrmaResources {
        UrmaAbstractJettyPtr jetty;
        UrmaSockBufPtr send_buf;
        UrmaContextPtr context;
        void *buffer{nullptr}; /* recv/send contiguous buffer base */
        UrmaIoBufferPool *allocator{nullptr};
    };
    /* Detach under ctrl_mutex_ (fast, O(1)). include_io_buffers=true also detaches the send bundle and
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
    /* Dedicated mode returns the per-socket recv buffer; shared mode returns the shared
     * recv arena base without allocating a per-socket recv buffer. */
    uintptr_t LocalRecvBufAddr() const noexcept;

    Result PostCtrlOnlyNotification(IOOpcode opcode, OneSideSenderType notify) noexcept;
    ALWAYS_INLINE bool CanKeepAlive() noexcept;

    /* 对端状态推进: 终态 (CLOSED/RESET) 吸收后续事件, 其余按序前进  */
    void AdvancePeerCloseState(PeerCloseState next) noexcept;
    /* 本端半关闭置位: 位或合并 (SHUT_WR + SHUT_RD → SHUT_RDWR) */
    void MergeLocalCloseState(LocalCloseState next) noexcept;

    static bool IsAbortiveLinger(const struct linger &l) noexcept
    {
        return l.l_onoff != 0 && l.l_linger == 0;
    }
    static uint32_t LingerToDrainTimeoutMs(const struct linger &l) noexcept
    {
        return l.l_onoff == 0 ? 0U : static_cast<uint32_t>(l.l_linger) * 1000U;
    }

    ConnBufMode conn_buf_mode_ = ConnBufMode::DEDICATED_CONN_BUF;
    uint32_t peer_conn_buf_caps_ = 0;
    std::unique_ptr<SendBufProvider> tx_buf_provider_;

    bool TxBufValid() const noexcept
    {
        return tx_buf_provider_ != nullptr;
    }
    std::unique_ptr<RxDataHandler> rx_data_handler_;

    UrmaAbstractJettyPtr jetty_;                       /* could be dedicated jetty or shared (virtual) jetty */
    UrmaSockBufPtr send_buf_{nullptr};                  /* send ring allocator */
    uintptr_t send_buf_addr_ = 0;                       /* send ring base address */
    UrmaContextPtr context_{nullptr};                  /* urma context this socket is bound to */
    int32_t path_id_{0};                               /* negotiated logical path, 0 means unselected */
    int32_t local_active_index_{-1};                   /* local port slot of path_id_ */
    uint32_t dst_ip_{0};                               /* client connect target IPv4, host byte order */
    urma_target_seg_t *local_ctrl_target_seg_{nullptr}; /* local segment bound to recv sges of control WRs */
    UrmaAliveInfoPtr alive_Info_{nullptr};              /* keepalive entry registered in UrmaAliveManager */
    uintptr_t recv_buf_addr_ = 0;                       /* dedicate recv buffer, i.e. not shared */
    uintptr_t rmt_recv_buf_addr_ = 0;                   /* peer recv buffer address targeted by remote write */

    std::atomic<UrmaReadableNotifier *> readable_notifier_{nullptr}; /* poll that may deliver readable inline */
    // Guards control posts, stat reads and resource detachment.
    mutable std::mutex ctrl_mutex_;
    uint32_t conn_buf_size_ = 0;                     /* size of dedicate send/recv buffer (same size), max size 256k */
    std::atomic<uint32_t> reach_epoll_events_{0};    /* events reached but not yet reported to epoll_wait */
    struct linger linger_ = {0, 0};                  /* shadow copy of SO_LINGER config */
    urma_user_tseg_t remote_user_tseg{};             /* peer-imported user segment used by remote write */
    std::atomic<uint16_t> socket_flags{0};           /* bitmask of URMA_SOCKET_MASK_* flags */
    ub_trans_mode trans_mode{RM_CTP};                /* negotiated UB transport mode */
    uint8_t cqe_generation_{0};                      /* per-fd generation stamped into CQE user_ctx */
    std::atomic<bool> socket_readable_ready_{false}; /* true: readable data pending, initially not readable */
    std::atomic<PeerCloseState> peer_close_{PeerCloseState::NONE};    /* peer side: SHUT_WR/CLOSED/RESET */
    std::atomic<LocalCloseState> local_close_{LocalCloseState::NONE}; /* local side: SHUT_WR/SHUT_RD bits */

    /* TX credit idle reclaim ledger: tx_reclaimed_credit_ is credited by idle reclaim
     * (using park demand) and consumed by ACK/teardown before releasing to the pool,
     * preventing double-release. */
    std::atomic<int32_t> tx_reclaimed_credit_{0};

    /* Bytes admitted from the TX pool, not yet ACKed/refunded/drained; the error path drains
     * it in one shot. */
    std::atomic<int32_t> tx_inflight_credit_{0};

    TxAckTimerState tx_ack_timer_;

    friend class UrmaAcceptorOps;
    friend class UrmaConnOps;
    friend class UrmaConnectorOps;
    friend class UrmaTxOps;
    friend class DataTxPlanExecutor;
    friend class RingRxDataHandler;
    friend class SharedConnBufRxDataHandler;
    friend class UrmaRxOps;
    friend class QueueRxDispatcher; /* drains deferred events: re-reads seq from recv_buf */
    friend class UrmaAliveManager;
    friend class PeriodicManager;
};
using UrmaSocketPtr = Ref<UrmaSocket>;

ALWAYS_INLINE bool UrmaSocket::CanKeepAlive() noexcept
{
    return IsBindRemote() && !IsPeerClosed() && !IsPeerReset() &&
           local_close_.load(std::memory_order_acquire) != LocalCloseState::SHUT_RDWR;
}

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

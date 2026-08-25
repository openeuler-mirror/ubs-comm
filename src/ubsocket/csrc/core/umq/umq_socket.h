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
#ifndef UBS_COMM_UMQ_SOCKET_H
#define UBS_COMM_UMQ_SOCKET_H

#include <atomic>
#include <memory>
#include <tuple>

#include <new>

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_version.h"
#include "core/ubsocket_socket.h"
#include "core/umq/umq_bounded_seq.h"
#include "core/umq/umq_buffer_receive_queue.h"
#include "core/umq/umq_data_rx_ops.h"
#include "core/umq/umq_data_tx_ops.h"
#include "core/umq/umq_setting.h"
#include "iobuf/ubsocket_iobuf.h"
#include "profiling/statistics/cli_message.h"
#include "profiling/statistics/statistics_statsmgr.h"
#include "under_api/dl_umq_api.h"

namespace ock {
namespace ubs {
class UbsBigdataSocketState;

namespace umq {

enum class JettyAllocState
{
    IDLE,    // 空闲状态
    WAITING, // 等待Jetty资源分配
};

using UmqSocketSeq =
    UmqSocketBoundedSequence<UmqSetting::UMQ_SOCKET_SEQ_NUM_BIT_WIDTH, uint32_t, UmqSetting::UMQ_SOCKET_SEQ_NUM_MAX>;

/* RNR 时延汇总打印阈值：累计到该样本数后打印一次 min/avg/max 并清零累计 */
constexpr uint32_t UMQ_RNR_LATENCY_PRINT_CNT = 10;

class UmqSocket
    : public SocketBase
    , public UmqSocketSeq {
public:
    explicit UmqSocket(int fd) : SocketBase(fd, SocketType::SOCK_TYPE_UMQ)
    {
        /* rx_enqueue_mutex_ 仅在 share-JFR 模式创建：AddQbuf 的双生产者
         * （runner 线程 + TxCqePoller 的 bigdata READ 完成链）只存在于该模式，
         * 非 share-JFR 下 AddQbuf 无调用方，不再为每链路白付一把锁
         * （bthread::Mutex 包装对象 + 池化 Butex）。 */
        if (GlobalSetting::UBS_ENABLE_SHARE_JFR) {
            rx_enqueue_mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
        }
    }

    ~UmqSocket() override
    {
        UnInitialize();

        if (rx_enqueue_mutex_ != nullptr) {
            LockRegistry::LOCK_OPS.destroy(rx_enqueue_mutex_);
            rx_enqueue_mutex_ = nullptr;
        }
    }

    Result Initialize() noexcept override;
    void UnInitialize() noexcept override;

    bool IsBonding() const noexcept
    {
        return is_bonding_;
    }
    void SetBonding(bool bonding)
    {
        is_bonding_ = bonding;
    }

    uint64_t UmqHandle() const noexcept
    {
        return umq_handle_;
    }

    uint64_t ShareUmqHandle() const noexcept
    {
        return share_umq_handle_;
    }

    /* bigdata engine per-socket state (lazily created on first READ_OFFER). */
    UbsBigdataSocketState *GetOrCreateBigdataState();
    UbsBigdataSocketState *GetBigdataState() const noexcept;
    UbsBigdataSocketState *ReleaseBigdataState() noexcept;

    bool IsBindRemote() override
    {
        return umq_is_bind_remote_;
    }

    void SetBindRemote(bool bound)
    {
        umq_is_bind_remote_ = bound;
    }

    bool IsBindind() const
    {
        return is_bonding_;
    }

    void SetIsBind(bool bound)
    {
        is_bonding_ = bound;
    }

    ub_trans_mode GetTransMode() const
    {
        return trans_mode_;
    }

    void SetTransMode(ub_trans_mode mode)
    {
        trans_mode_ = mode;
    }

    umq_topo_type_t GetTopoType()
    {
        return topo_type_;
    }

    void SetTopoType(umq_topo_type_t type)
    {
        topo_type_ = type;
    }

    uint32_t GetNegotiatedVersion() const
    {
        return negotiated_version_;
    }

    void SetNegotiatedVersion(uint32_t version)
    {
        negotiated_version_ = version;
    }

    uint32_t GetPeerVersion() const
    {
        return peer_version_;
    }

    void SetPeerVersion(uint32_t version)
    {
        peer_version_ = version;
    }

    /* design §4.2: connection-level RPC timeout (ms). local_rpc_timeout_ms_ is
     * set by the client via setsockopt(UBS_OPT_RPC_TIMEOUT_MS) before connect;
     * peer_rpc_timeout_ms_ is learned from the peer's NegotiateReq at accept.
     * The bigdata engine derives sender pinned deadline and receiver ctx deadline
     * from effective_timeout = local!=0 ? local : peer. 0 = not set / old peer. */
    uint32_t GetLocalRpcTimeoutMs() const noexcept
    {
        return local_rpc_timeout_ms_;
    }
    void SetLocalRpcTimeoutMs(uint32_t ms) noexcept
    {
        local_rpc_timeout_ms_ = ms;
    }
    uint32_t GetPeerRpcTimeoutMs() const noexcept
    {
        return peer_rpc_timeout_ms_;
    }
    void SetPeerRpcTimeoutMs(uint32_t ms) noexcept
    {
        peer_rpc_timeout_ms_ = ms;
    }

    ALWAYS_INLINE void NewRxEpollIn()
    {
        DataRxOps *ops = rx_.GetRxOps();
        if (ops->epoll_event_num_.fetch_add(1, std::memory_order_acq_rel) == 0) {
            ops->get_and_ack_event_ = true;
            ops->poll_ = true;
            ops->expect_epoll_event_num_ = 1;
        }
    }

    ALWAYS_INLINE void NewTxEpollIn()
    {
        DataTxOps *ops = tx_.GetTxOps();
        if (ops->epoll_event_num_.fetch_add(1, std::memory_order_acq_rel) == 0) {
            ops->get_and_ack_event_ = true;
            ops->expect_epoll_event_num_ = 1;
        }
    }

    ALWAYS_INLINE bool TryAcquireForWaiting() noexcept
    {
        JettyAllocState expected = JettyAllocState::IDLE;
        return jetty_alloc_state_.compare_exchange_strong(expected, JettyAllocState::WAITING, std::memory_order_acq_rel,
                                                          std::memory_order_relaxed);
    }

    ALWAYS_INLINE void ResetToIdle() noexcept
    {
        jetty_alloc_state_.store(JettyAllocState::IDLE, std::memory_order_release);
    }

    ALWAYS_INLINE JettyAllocState GetJettyAllocState() noexcept
    {
        return jetty_alloc_state_.load(std::memory_order_acquire);
    }

    /* RNR backpressure: set when a soft RNR notification (透传) arrives from
     * URMA while the WR is still being retried in flight. While blocked, the
     * socket must not produce EPOLLOUT and writev/ubs_post must return EAGAIN. */
    ALWAYS_INLINE bool IsRnrBlocked() const noexcept
    {
        return rnr_blocked_.load(std::memory_order_acquire);
    }

    ALWAYS_INLINE void SetRnrBlocked(bool blocked) noexcept
    {
        rnr_blocked_.store(blocked, std::memory_order_release);
    }

    /* RNR 反压 fatal 超时判定 + 断链认领：连续反压超过
     * GlobalSetting::UBS_RNR_FATAL_TIMEOUT_MS 后返回 true；TryRnrBlockFatal
     * 通过 CAS 把 rnr_blocked_ 从 true 抢到 false（防与恢复路径/其他检查点并发
     * 竞态导致重复断链），返回 true 表示本线程负责执行断链（shutdown + State(CLOSE)）。
     * 定义在 umq_socket.cpp。 */
    bool IsRnrBlockFatal() const noexcept;
    bool TryRnrBlockFatal() noexcept;

    bool CanNotifyWritable() const override
    {
        return !IsRnrBlocked();
    }

    /* 写路径 (writev/ubs_post) 因 RNR 反压返回 EAGAIN 时的断链认领钩子：
     * 返回 true 表示本线程已执行断链。 */
    bool FatalIfWriteBlocked() override
    {
        return TryRnrBlockFatal();
    }

    /* RNR 定位统计：进入/恢复/超时断链 per-socket 计数 + 进入→恢复时延（累计 10 次打印一次汇总）。 */
    void OnRnrEnter() noexcept;
    void OnRnrRecover() noexcept;
    void OnRnrTimeout() noexcept;

    Result AddTxEvent(const SocketPtr &sock, int epoll_fd, struct epoll_event *event) override;
    Result DelTxEvent(const SocketPtr &sock, int epoll_fd) override;
    bool ShouldRegisterTxEvent() override;
    Result ProcessEpollEvent(struct epoll_event &event) override;
    int GetTxFd() override;
    void SetAddedEpollFd(EventPoll *fd, const epoll_data_t &data = {}) override;
/* ↑ RX/EPOLL_ADD 交接竞态兜底（RX_RESCUE）实现于此 override：EPOLL_ADD 时发现 RX 队列已有
 * 早到数据则补发通知。交叉 ack（UBSOCKET_EARLY_ACK）令客户端提前 ~1 RTT ESTABLISHED，
 * 首包可能早于服务端把 fd 交付数据面——强依赖该兜底。下方为存在性标记：把建链快路径
 * cherry-pick 到无此兜底的分支时，umq_socket_acceptor.cpp 的 #error 会在编译期拦截。 */
#define UBS_HAS_RX_EPOLL_ADD_RESCUE 1

    Result UpdateRxQueueAvailNum();
    Result CreateLocalUmq(const umq_eid_t *conn_eid, umq_used_ports_t &used_ports, umq_topo_type_t &topo_type);
    void UnbindAndFlushRemoteUmq(Socket *sock, uint32_t flush_timeout_ms = FLUSH_TIMEOUT_MS);
    void DestroyLocalUmq();

    /* ---- 延迟拆链（由 TxCqePoller::RetireSweep 在 poller 线程驱动） ----
     * 原路径：brpc 关闭 fd → 最后一个引用释放 → ~UmqSocket → UnInitialize 在 brpc worker 上
     * 同步 unbind + 忙轮询 drain（对端遗留在途 WR 时最长 UMQ_DESTROY_FLUSH_TIMEOUT_MS）+ destroy。
     * 规模拆链下数十个这样的关闭即可占满 worker 池，令建链严重变慢。
     * 现改为：DelSocket 把 socket 挂到 poller 的 retire 列表；poller 每 tick 对其调用
     * RetireStep() 推进一个有界切片；drain 完成或到达 deadline 后释放最后引用，
     * 此时 ~UmqSocket 里的 UnInitialize 只剩 destroy（drain 已完成，不再阻塞）。 */

    /* 第一次调用：解绑远端 + 注销 FC 事件；之后每次调用：推进一次有界 TX/RX drain 切片。
     * @return true = drain 已完成（TX 队列已空或无在途 WR），可释放；false = 仍有在途 WR。 */
    bool RetireStep() noexcept;

    bool IsRetiring() const noexcept
    {
        return retiring_.load(std::memory_order_acquire);
    }
    int AddQbuf(umq_buf_t *qbuf);
    int GetAndPopQbuf(umq_buf_t **buf, uint32_t max_buf_size);
    void FlushRxQueue();
    bool RxQueueEmpty();
    Result CheckDevAdd(const umq_eid_t &conn_eid);

    std::tuple<const umq_port_id_t *, std::size_t> GetUsedPorts() const;

    /* GetData Func Set For CLI*/
    virtual void OutputStats(std::ostringstream &oss);
    virtual void GetSocketCLIData(Statistics::CLISocketData *data);
    virtual void GetSocketFlowControlData(Statistics::CLIFlowControlData *data);
    virtual void GetSocketQbufPoolData(Statistics::CLIQbufPoolData *data);
    virtual void GetSocketUmqInfoData(Statistics::CLIUmqInfoData *data);
    virtual void GetSocketIoPacketData(Statistics::CLIIoPacketData *data);
    virtual void GetSocketUmqPerfData(Statistics::CLIUmqPerfData *data);

    /* 建链成功：把此后仍会读取的 EID/身份信息收拢到 socket 本体，随后释放
     * 两个协商 ops（UmqAcceptorOps/UmqConnectorOps，每链路合计 ~0.3-0.6KB）。 */
    void OnEstablished() override;

    /* Rx/Tx ops 按值内嵌：建链/重协商（DoUbAcceptRetry/DoUbConnectRetry 后重进
     * GenerateSocketCommOps）时以 placement-new 重建，语义等价于旧实现的
     * 释放旧 ops + new 新 ops。返回非拥有指针，由 DataTx/DataRx 持有。 */
    UmqTxOps *ReinitTxOps()
    {
        umq_tx_ops_.~UmqTxOps();
        new (&umq_tx_ops_) UmqTxOps(raw_socket_, umq_handle_);
        return &umq_tx_ops_;
    }

    UmqRxOps *ReinitRxOps()
    {
        umq_rx_ops_.~UmqRxOps();
        new (&umq_rx_ops_) UmqRxOps(raw_socket_, umq_handle_);
        return &umq_rx_ops_;
    }

    UmqTxOps *GetUmqTxOps() { return &umq_tx_ops_; }
    UmqRxOps *GetUmqRxOps() { return &umq_rx_ops_; }

private:
    uint64_t CreateSubUmq(umq_create_option_t *cfg, umq_eid_t *local_eid);
    uint64_t GetOrCreateMainUmq(umq_create_option_t *cfg, umq_eid_t *localEid);
    uint64_t RegisterFcTxEvent();
    void UnregisterFcTxEvent();

    /* Rx/Tx ops 按值内嵌（原实现每链路两次堆分配 ~0.2KB 及分配器舍入）。
     * 经 ReinitTxOps/ReinitRxOps 装配，DataTx/DataRx 仅持非拥有指针。 */
    UmqTxOps umq_tx_ops_{-1};
    UmqRxOps umq_rx_ops_{-1};

    /* 建链完成后从协商 ops 收拢的 EID 快照（64B），供 CLI 查询使用；
     * 快照落位后协商 ops 即释放，不再随链路常驻 */
    struct EstablishedEids {
        umq_eid_t conn_eid{};
        umq_eid_t peer_eid{};
        umq_eid_t bonding_eid{};
        umq_eid_t peer_bonding_eid{};
    };
    EstablishedEids eids_{};

    // 链接类型相关
    bool is_bonding_ = false;
    ub_trans_mode trans_mode_ = RM_TP;
    umq_topo_type_t topo_type_ = UMQ_TOPO_TYPE_FULLMESH_1D;
    // 版本协商
    uint32_t negotiated_version_ = 0;
    uint32_t peer_version_ = 0;
    uint32_t local_rpc_timeout_ms_ = 0; /* design §4.2: set by client via setsockopt */
    uint32_t peer_rpc_timeout_ms_ = 0;  /* design §4.2: learned from peer NegotiateReq */
    // UMQ bind
    bool umq_is_bind_remote_ = false;
    /* 延迟拆链状态：RetireStep 首次调用后置位；~UmqSocket 据此跳过同步 drain。
     * 跨线程访问：reaper 写，数据面线程（share-JFR runner / TxCqePoller）读 */
    std::atomic<bool> retiring_{false};
    bool retire_drained_ = false;
    // UMQ 句柄
    uint64_t umq_handle_ = UMQ_INVALID_HANDLE;
    int fc_event_fd_ = -1;

    uint64_t share_umq_handle_ = UMQ_INVALID_HANDLE;

    std::unique_ptr<UmqBufferReceiveQueue> rxQueue;

    std::atomic<JettyAllocState> jetty_alloc_state_{JettyAllocState::IDLE};

    // RNR 反压标志：置位期间抑制 EPOLLOUT 并使 writev/ubs_post 返回 EAGAIN
    std::atomic<bool> rnr_blocked_{false};

    // RNR 定位统计（per-socket，诊断用，非原子线程安全由调用点串行保证）
    std::atomic<uint64_t> rnr_enter_cnt_{0};      /* 进入反压次数 */
    std::atomic<uint64_t> rnr_recover_cnt_{0};    /* 解除反压（恢复）次数 */
    std::atomic<uint64_t> rnr_timeout_cnt_{0};    /* 重传耗尽断链（status=99）次数 */
    std::atomic<uint64_t> rnr_block_start_ns_{0}; /* 最近一次进入反压的时间戳 */
    std::atomic<uint64_t> rnr_latency_sum_us_{0}; /* 时延累计（us） */
    std::atomic<uint64_t> rnr_latency_cnt_{0};    /* 已累计时延样本数 */
    std::atomic<uint64_t> rnr_latency_min_us_{0}; /* 时延最小值（us） */
    std::atomic<uint64_t> rnr_latency_max_us_{0}; /* 时延最大值（us） */

    // 异常 CQE 时标记这些 port 不可用
    std::unique_ptr<umq_port_id_t[]> used_ports_;
    std::size_t used_ports_num_ = 0;

    // bigdata engine per-socket state; nullptr until the first READ_OFFER.
    std::atomic<UbsBigdataSocketState *> bigdata_state_{nullptr};

    /* Protects AddQbuf (the SPSC RX queue producer side). The bigdata READ
     * completion path calls AddQbuf from both the share-JFR runner thread
     * (DoReadOffer → PollTx → HandleTxCompletion → FinalizeIo →
     * DeliverToRxQueue → AddQbuf) and the TxCqePoller thread (PollTx → same
     * chain). SPSC assumes a single producer; concurrent AddQbuf from two
     * threads corrupts the ring and causes E22 parse errors. Uses the
     * LockRegistry-registered lock (bthread::Mutex under brpc) so locking
     * cooperates with bthread scheduling.
     * Created ONLY in share-JFR mode (see the constructor): both AddQbuf
     * producers live in the share-JFR runner / bigdata chains, and bigdata's
     * receiver entry (HandleRxControl) exists only in the share-JFR runner —
     * with share JFR off, AddQbuf has no callers and stays nullptr. */
    u_mutex_t *rx_enqueue_mutex_{nullptr};
};
using UmqSocketPtr = Ref<UmqSocket>;

// UmqAcceptor 和 UmqConnector 共用结构体
struct CpMsg {
    uint64_t protocol_negotiation = CONTROL_PLANE_PROTOCOL_NEGOTIATION;
    uint64_t queue_bind_info_size;
    uint8_t queue_bind_info[UMQ_BIND_INFO_SIZE_MAX];
};

/* NegotiateReq.cap_flags / NegotiateRsp.reserved[0] 建链能力位：
 * NEGO_CAP_EARLY_ACK       交叉 ack 轮 —— 服务端先发本端结果再收对端 ack（应答不含回声）
 * NEGO_CAP_DEGRADE_CONSENT 仅 rsp 使用 —— 服务端 UBS_ENABLE_DEGRADE=true（替代回声中的降级共识） */
constexpr uint8_t NEGO_CAP_EARLY_ACK = 0x1;
constexpr uint8_t NEGO_CAP_DEGRADE_CONSENT = 0x2;

struct NegotiateReq {
    ub_trans_mode trans_mode = RM_TP;
    uint8_t is_bonding = 0;
    uint8_t enable_share_jfr = 0;
    uint8_t schedule_policy = static_cast<uint8_t>(dev_schedule_policy::ROUND_ROBIN);
    umq_eid_t local_eid = {};
    uint32_t rpc_timeout_ms = 0; /* design §4.2: client RPC timeout for receiver ctx deadline; 0 = not set */
    /* 建链能力位（NEGO_CAP_*）。新增尾部字段的前后兼容由 RecvLengthPrefixed 保证：
     * 老服务端对超长 body 静默丢弃多余字节；新服务端对老客户端的短 body 零填充。 */
    uint8_t cap_flags = 0;
    uint8_t cap_rsv[3] = {0};
};

struct NegotiateRsp {
    int32_t ret_code = 0;
    int32_t aff_sock_id = 0;
    ub_trans_mode peer_trans_mode = RM_TP;
    uint8_t is_bonding = 0;
    uint8_t reserved[2] = {0}; /* [0]: 服务端能力位 NEGO_CAP_*（老服务端恒为 0） */
    uint32_t socket_id_count = 0;
    uint32_t socket_ids[NEGOTIATE_SOCKET_ID_MAX_NUM] = {0};
    umq_eid_t local_eid = {};
};

struct NegotiateRoute {
    enum : uint32_t
    {
        BACK_ROUTE_MAX_NUM = 3
    };
    umq_topo_type_t topo_type;
    umq_route master_route;
    umq_route back_routes[BACK_ROUTE_MAX_NUM];
    uint32_t back_route_num{0};
    NegotiateRoute() = default;
    NegotiateRoute(umq_topo_type_t t_type, const umq_route &m_route, const std::vector<umq_route_t> &b_routes)
        : topo_type(t_type),
          master_route(m_route),
          back_route_num(std::min(static_cast<uint32_t>(b_routes.size()), static_cast<uint32_t>(BACK_ROUTE_MAX_NUM)))
    {
        for (uint32_t i = 0; i < back_route_num; ++i) {
            back_routes[i] = b_routes[i];
        }
    }
};

struct OtherRouteMessage {
    UBHandshakeState ub_handshake_state;
    umq_route_t other_route;
    umq_route_t other_back_route;
};

// BuildNegotiateReqBuffer total wire size: magic(8) + version(4) + body_len(4) + NegotiateReq
constexpr uint32_t NEGOTIATE_REQ_WIRE_SIZE =
    sizeof(uint64_t) + sizeof(uint32_t) + sizeof(uint32_t) + sizeof(NegotiateReq);
static_assert(NEGOTIATE_REQ_WIRE_SIZE <= NEGOTIATE_REQ_BUFFER_SIZE,
              "NegotiateReq grew beyond NEGOTIATE_REQ_BUFFER_SIZE");

#ifndef EID_FMT
#define EID_FMT "%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x:%2.2x%2.2x"
#endif

#ifndef EID_RAW_ARGS
#define EID_RAW_ARGS(eid)                                                                                      \
    eid[0], eid[1], eid[2], eid[3], eid[4], eid[5], eid[6], eid[7], eid[8], eid[9], eid[10], eid[11], eid[12], \
        eid[13], eid[14], eid[15]
#endif

#ifndef EID_ARGS
#define EID_ARGS(eid) EID_RAW_ARGS((eid).raw)
#endif

} // namespace umq
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UMQ_SOCKET_H

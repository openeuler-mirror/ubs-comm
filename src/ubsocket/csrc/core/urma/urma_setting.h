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
#ifndef UBS_COMM_URMA_SETTING_H
#define UBS_COMM_URMA_SETTING_H

#include "common/ubsocket_common_includes.h"
#include "common/ubsocket_defines.h"
#include "common/ubsocket_global_setting.h"
#include "under_api/urma/dl_urma_api.h"
#include "under_api/urma/urma_types.h"

/* Experimental mini-block merge plan builder (UBS_TX_PLAN_MODE=merge). Off by default; enable at
 * build time with -DUBS_ENABLE_MERGE_TX_PLAN=1. */
#ifndef UBS_ENABLE_MERGE_TX_PLAN
#define UBS_ENABLE_MERGE_TX_PLAN 0
#endif

namespace ock {
namespace ubs {
namespace urma {

/* forward declaration only: including jetty/urma_jetty_types.h here would close the cycle
 * setting -> jetty_types -> context_pool -> setting and leave UrmaJettyType undefined at the
 * UrmaSetting class body (see the include-chain failure in the bazel build). The complete enum
 * (and the jetty structs) come via the jetty headers each user includes anyway. */
enum UrmaJettyType : uint8_t;

/* URMA hardware queue-depth ceilings: the send queue (JFS) is limited to 8K, the
 * completion/receive side (JFC/JFR) to 32K. Single source of truth for jetty-pool validation and
 * the per-connection depth calc. */
constexpr uint32_t URMA_MAX_JFS_DEPTH = 8U * 1024U;  /* JFS (send queue) max depth: 8K */
constexpr uint32_t URMA_MAX_JFC_DEPTH = 32U * 1024U; /* JFC/JFR (completion/receive side) max depth: 32K */
constexpr uint32_t URMA_IDLE_JETTY_DEPTH = 1U;       /* Minimal depth for the idle jetty */

/* send plan builder selection (UBS_TX_PLAN_MODE env, string form): "threshold" | "merge" | "compose" | "auto" */
enum class TxPlanMode : uint8_t {
    THRESHOLD = 0, /* threshold splitting */
    MERGE,         /* mini-block merge: coalesce iovs at 64KB granularity before planning */
    COMPOSE,       /* compose: one PRE_WRITE_COMPOSE message mixing inline small IO and page-buffer large IO */
    AUTO,          /* pick per writev from the iov size mix (SelectTxPlanBuilder); default */
};

/* flow control mode selection (UBS_FLOW_CONTROL env, string form): "none" | "rx_fc" | "tx_fc" | "tx_rx_fc" */
enum class FlowControlMode : uint8_t {
    NONE = 0,    /* flow control disabled */
    RX_FC,       /* rx credit flow control: process-level in-flight READ WR credit pool */
    TX_FC,       /* tx byte gate only: in-flight READ payload promised via PRE_WRITE */
    TX_RX_FC,    /* rx pool plus the tx byte gate */
};

/* ctrl channel mode (UBS_CTRL_CHANNEL_MODE env, string form): "isolated" | "shared" */
enum class CtrlChannelMode : uint8_t {
    ISOLATED = 0, /* one ctrl-only send pJetty per ctx (reservation needs >= 2 per ctx) */
    SHARED,       /* ctrl and data share the ctx send pJetties; default */
};

/* rx data slot storage (UBS_RX_QUEUE_TYPE env, string form): "array" | "list" */
enum class RxQueueType : uint8_t {
    ARRAY = 0, /* per-connection array indexed by (seq_no & mask); lock-free */
    LIST,      /* sorted linked list of pooled DataSlot nodes; guarded by a per-connection spinlock; default */
};

enum class BufShrinkMode : uint8_t {
    DISABLED,
    ENABLED,
};

class UrmaSetting {
public:
    static void Init() noexcept;

public:
    /* ---- protocol constants (NOT runtime-configurable; both ends identical by code) ---- */
    /* wire offset granularity in bytes: the interpretation scale of the 17-bit buffer_offset
     * wire field (see urma_socket_types.h WriteImmData) and the ring slot allocation unit */
    static constexpr uint32_t URMA_SND_BUFF_ALLOC_UNIT = 128;
    /* Max iov entries handled by one data-plane TX preprocessing/planning pass for a writev;
     * inputs with more iovs are trimmed to this bound (below POSIX IOV_MAX = 1024). */
    static constexpr int MAX_TX_IOV_CNT = 256;
    /* TX preprocessing medium/large boundary: iovs above the small threshold and below this are
     * medium IO, at or above this are large IO. */
    static constexpr uint32_t URMA_MEDIUM_IO_MAX_SIZE = 24 * 1024;
    /* Deferred-close window (seconds): a socket enqueued via DeferClose is really closed by the
     * keepalive thread once it has been on the deferred list for at least this long. */
    static constexpr uint32_t URMA_DEFER_CLOSE_TIMEOUT_SEC = 30;

public:
    static std::string UBS_DEV_NAME;
    static std::string UBS_DEV_EID;
    static uint32_t UBS_DEV_EID_INDEX;
    static bool UBS_SUPER_POD_ID_CHECK_ENABLE;
    /* setting for tp */
    static ub_trans_mode UBS_TRANS_MODE;
    static uint8_t UBS_JFS_ERR_TIMEOUT;
    static int8_t UBS_LINK_PRIORITY;
    /* setting for poller */
    static uint16_t UBS_POLLER_COUNT;
    static uint16_t UBS_POLL_BATCH_COUNT;
    static uint32_t UBS_POLLER_CQ_DEPTH;
    static bool UBS_POLLER_BUSY_POLLING;
    /* Adaptive hybrid spin budget (us) in DrainCqes before rearm+sleep; default 0.
     * 0 disables idle spin when no READ is in flight; with READ inflight, DrainCqes still
     * applies a 100us floor (MAX_JFC_CONTINUOUS_POLL_NS) so completions are not missed. */
    static uint32_t UBS_POLLER_SPIN_US;
    /* setting for ub buffer pool */
    static uint32_t UBS_BUF_POOL_SPACE_SIZE;
    static uint16_t UBS_BUF_INIT_SIZE_MB;
    static uint32_t UBS_BUF_DIRECT_INIT_SIZE_MB;
    static constexpr bool UBS_BUF_ASYNC_EXPAND = true;
    static BufShrinkMode UBS_BUF_SHRINK_MODE;
    /* externalized from constants */
    static uint32_t UBS_CONNECTS_BUF_DEFAULT_KB; /* unified send/recv buffer default KB, negotiated via handshake */
    static uint32_t
        UBS_INLINE_DATA_THRESHOLD; /* inline budget in bytes incl. header: total <= (value - header cost) goes inline (WRITE_IN_BAND), else large path; range 256-8192; capped at URMA_CONN_SHARED_BUF_PAGE_SIZE when UBS_CONN_SHARED_BUF_ENABLE is on */
    static uint32_t
        UBS_WRITE_LARGE_THRESHOLD; /* large-iov batching threshold: a large batch is flushed once it holds more iovs than this */
    static uint32_t
        UBS_WRITE_SMALL_THRESHOLD; /* small-iov merge cap: an INLINE batch is flushed once it holds more iovs than this; range 1-32 */
    /* compose: send_buf units (URMA_SND_BUFF_ALLOC_UNIT each) per message; range 1-511; default 8 (1KB) */
    static uint32_t UBS_COMPOSE_MAX_SEND_BUF_UNITS;
    /* compose: large-IO payload cap per message in 64KB units; range 4-64; default 16 (=1MB) */
    static uint32_t UBS_COMPOSE_MAX_LARGE_64K_UNITS;
    /* send plan builder selection from UBS_TX_PLAN_MODE: threshold | merge | compose | auto; default auto */
    static TxPlanMode UBS_TX_PLAN_MODE;
    static uint32_t
        UBS_TX_MERGE_MAX_IOVCNT; /* merge 模式: writev 的 iov 个数超过此值则跳过 merge 回退 threshold 原始流程; range 1-65536, 默认 128 */
    static uint32_t
        UBS_RX_MAX_IN_FLIGHT; /* rx reorder window bound: seq at or beyond consumed + this is rejected (keep > max ctrl msgs per send_buf; the 23-bit wire seq expands into the 64-bit logical space as long as this stays below 2^22) */
    /* rx data slot storage from UBS_RX_QUEUE_TYPE: array | list (see RxQueueType). Read once per
     * connection, when UrmaRxOps is created. */
    static RxQueueType UBS_RX_QUEUE_TYPE;
    /* per data jetty conn-buf page count = total send+recv pages (directions share one pool); the
     * unified pool holds one jetty's worth per data jetty (UBS_CONN_SHARED_BUF_PAGE_COUNT, default 16384). */
    static uint32_t UBS_CONN_SHARED_BUF_PAGE_COUNT;
    /* shared conn-buf send/recv page size in bytes (UBS_CONN_SHARED_BUF_PAGE_SIZE, default 2048;
     * allowed 1024 / 2048 / 4096). Runtime-configurable, read by the geometry/tx/rx paths. */
    static uint32_t URMA_CONN_SHARED_BUF_PAGE_SIZE;
    /* percentage of the conn-buf pool reserved for RX (the rest is the SEND cap);
     * UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT, default 75, range [50, 95]. */
    static uint32_t UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT;
    /* setting for shared jetty pool */
    static UrmaJettyType UBS_JETTY_POOL_MODE;
    static uint32_t UBS_JETTY_POOL_SHARED_TX_COUNT; /* send pJetty count of the shared pool */
    static uint32_t UBS_JETTY_POOL_SHARED_RX_COUNT;
    static uint32_t UBS_JETTY_POOL_SHARED_TX_DEPTH;
    /* ctrl channel mode from UBS_CTRL_CHANNEL_MODE: "isolated" | "shared" (see CtrlChannelMode).
     * ISOLATED reserves one send pJetty per ctx for control-plane WRITE_IMMs only: the shared
     * jetty's PostWriteImm decodes the imm opcode (IsCtrlOnlyOpcode) and routes ctrl notifications
     * and ACK responses onto the reserved jetty; data posts never pick it. A ctx owning a single
     * send jetty shares it between ctrl and data (reservation needs >= 2 per ctx). Dedicated-mode
     * jetty pools are unaffected (one jetty per connection). */
    static CtrlChannelMode UBS_CTRL_CHANNEL_MODE;
    /* whether the connects buffer is shared across connections (UBS_CONN_SHARED_BUF_ENABLE, default true) */
    static bool UBS_CONN_SHARED_BUF_ENABLE;
    /* flow control mode + process-level in-flight RDMA READ WR credit limit (over-limit READ chains park and resume as CQEs return credits). */
    static FlowControlMode UBS_FLOW_CONTROL;
    static uint32_t UBS_FC_RX_CREDIT_READ_WRS;
    /* process-level in-flight READ bytes: the memory-side counterpart of the WR limit (both
     * gate the same credit pool). Must be set together with the WR limit; 0 is not allowed by
     * the config rule. */
    static uint64_t UBS_FC_RX_CREDIT_BYTES;
    /* slot-park KPI counters (flowControl block in the periodic stats dump): off by default -
     * the park/resume/wake accounting only runs while enabled. */
    static bool UBS_FC_STAT_ENABLE;
    /* Process-level byte bound for READ payload promised to peers via TX (each PRE_WRITE /
     * PRE_WRITE_COMPOSE charges the bytes the peer will READ). Guards the fan-in topology where N
     * receivers pull from one source and each is bounded only by its own pool. Only effective with
     * UBS_FLOW_CONTROL=tx_fc or tx_rx_fc; 0 means unlimited (the TX gate stays disabled). */
    static uint64_t UBS_FC_TX_CREDIT_BYTES;
    /* Pre-borrow shard chunk in bytes. Default 512KB; 0=disabled (admission takes the global
     * pool path). >0: writers borrow the whole chunk from the pool into a thread-local atomic
     * account and spend admissions with a conditional CAS on it. */
    static uint64_t UBS_FC_TX_CREDIT_SHARD_CHUNK;
    /* Idle reclaim timeout (ms): when AcquireCredit denies and a socket has pending in-flight
     * bytes with no ACK for longer than this, its TX credit is reclaimed to the pool. 0=disabled. */
    static uint32_t UBS_FC_TX_CREDIT_IDLE_TIMEOUT_MS;
    /* Per-connection share of the TX gate: un-acked bytes one socket may hold at a time. Default
     * 8MiB; 0 = no per-connection cap (one connection may take the whole budget). A batch larger
     * than the cap passes only while that connection has nothing in flight. */
    static uint64_t UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    /* cross-process time page (POLLER mode only): publish the local monotonic clock in a
     * shared 4K page so peers can read it with a one-sided READ. Disabled automatically in
     * EPOLL mode. REFRESH_US bounds the minimum refresh interval of the updater poller. */
    static bool UBS_TIME_PAGE_ENABLE;
    static uint32_t UBS_TIME_PAGE_REFRESH_US;
    /* setting for epoll handle mode */
    static EpollHandleMode UBS_EPOLL_MODE;
    static uint64_t UBS_BAD_UBPORT_TTL;
    static uint64_t UBS_PATH_COOLING_TTL;
    static uint32_t UBS_KEEPALIVE_TIME;
    static uint32_t UBS_TX_ACK_TIMEOUT_MS;
    static uint32_t UBS_KEEPALIVE_INTVL;
    static uint32_t UBS_KEEPALIVE_PROBES;

private:
    static void AddRules();
    static Result LoadEnv();
};

/* Queue-depth derivation for per-socket jetties and the dedicated jetty pool.
 * recv_bytes = negotiated recv buffer size in bytes.
 * 220% of the ring slots: a connection's queues carry both data and control/ACK WRs, 2x covers
 * the sum and 0.2x leaves headroom. JFS capped at 8K, JFR at 32K (hardware ceilings above). */
inline uint32_t CalcJfsDepthOf(uint32_t recv_bytes) noexcept
{
    const uint32_t slots = recv_bytes / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    const uint32_t depth = (slots * 22U + 9U) / 10U;
    return depth < URMA_MAX_JFS_DEPTH ? depth : URMA_MAX_JFS_DEPTH;
}

inline uint32_t CalcJfrDepthOf(uint32_t recv_bytes) noexcept
{
    const uint32_t slots = recv_bytes / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    const uint32_t depth = (slots * 22U + 9U) / 10U;
    return depth < URMA_MAX_JFC_DEPTH ? depth : URMA_MAX_JFC_DEPTH;
}

/* Pages of the unified conn-buf pool reserved for RX (UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT of page_count). */
inline uint32_t CalcConnBufRxPageCount(uint32_t page_count) noexcept
{
    return static_cast<uint32_t>(static_cast<uint64_t>(page_count) *
                                 UrmaSetting::UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT / 100ULL);
}

/* Shared conn-buf RX prefill depth. The unified pool holds jetties * page_count pages (2K page;
 * page_count already covers send+recv), so UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT (default 75%) per jfr prefills
 * the RX share and the rest stays as the SEND cap. Capped by the jfr hardware depth when the
 * configured count is very large. */
inline uint32_t CalcConnBufRxPrefillDepth(uint32_t page_count, uint32_t jfr_depth) noexcept
{
    const uint64_t target = CalcConnBufRxPageCount(page_count);
    return target < jfr_depth ? static_cast<uint32_t>(target) : jfr_depth;
}
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SETTING_H

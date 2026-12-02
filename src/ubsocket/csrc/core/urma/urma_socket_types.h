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
#ifndef UBS_COMM_URMA_SOCKET_TYPES_H
#define UBS_COMM_URMA_SOCKET_TYPES_H

#include <climits>
#include <cstring>

#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_conn_types.h"
#include "under_api/urma/urma_types.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Connection buffer mode. Selected once at startup from UBS_CONNECTS_BUF_SHARED_ENABLE and
 * stored by the initialization path only; data-plane code must not branch on it.
 */
enum class ConnBufMode : uint8_t {
    DEDICATED_CONN_BUF = 0, /* per-connection ring send buffer + WRITE_WITH_IMM */
    SHARED_CONN_BUF = 1,    /* global 4K arena + SEND_WITH_IMM, shared jetty pool required */
};

inline const char *ConnBufModeName(ConnBufMode mode) noexcept
{
    return mode == ConnBufMode::SHARED_CONN_BUF ? "shared-conn-buf" : "dedicate-conn-buf";
}

constexpr uint32_t URMA_CONTROL_PLANE_MAGIC = 0x55424C49; /* "UBLI" */
/* wire offset granularity: the interpretation scale of the 16-bit wire field
 * buffer_offset below — defined as UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT (urma_setting.h) */
/* URMA_SEND_BUF_DEFAULT_KB / URMA_RECV_BUF_DEFAULT_KB externalized to UrmaSetting::UBS_CONNECTS_BUF_DEFAULT_KB;
constexpr uint32_t URMA_SEND_BUF_OFFSET_GRANULARITY = 8192;     /* 8K */
constexpr uint32_t URMA_SEND_LEN_GRANULARITY = 1024;            /* 1K */
constexpr size_t URMA_SHARED_BUF_DEFAULT_PAGE_SIZE = 16 * 1024; /* 16KB */
constexpr uint32_t kDefaultCqPollBatch = 32;
constexpr uint32_t UBSOCKET_NS_TO_SEC = 1000000000U;

/*
 * ub_trans_mode -> URMA transport mode / tp type 的集中映射，供 UrmaSocket 与预创建资源池共用，
 * 避免两处各写一份判断导致预创建 bundle 与连接实际所需模式不一致。
 */
inline urma_transport_mode_t UrmaTransModeOf(ub_trans_mode mode) noexcept
{
    if (mode == ub_trans_mode::RM_CTP || mode == ub_trans_mode::RM_TP) {
        return urma_transport_mode_t::URMA_TM_RM;
    }
    return urma_transport_mode_t::URMA_TM_RC;
}

inline urma_tp_type_t UrmaTpTypeOf(ub_trans_mode mode) noexcept
{
    if (mode == ub_trans_mode::RC_TP || mode == ub_trans_mode::RM_TP) {
        return urma_tp_type_t::URMA_RTP;
    }
    return urma_tp_type_t::URMA_CTP;
}

/*
 * OneSideSenderType encodes the single-sided operation type stored in the URMA completion record's
 * user_ctx field. The receiver uses it to dispatch the correct CQE handler upon operation completion.
 */
enum OneSideSenderType : uint8_t {
    CTRL_DATA_REQUEST = 1,   /* write-in-band: inline-data RDMA WRITE_IMM CQE */
    CTRL_DATA_RESPONSE,      /* post-write: response to a PRE_WRITE or inline-data ack */
    READ_DATA_REQUEST,       /* pre-write large IO: RDMA READ completion, data now in local blocks */
    CLOSE_NOTIFY,            /* pending-close hold: CLOSE WR flushed to peer, may release the held socket */
    SHUTDOWN_NOTIFY,         /* SHUT_WR half-close: SHUTDOWN WR flushed, release the ctrl slot (socket stays alive) */
    KEEP_ALIVE_PROBE,        /* probe message for check health status of the connection */
    CTRL_DATA_INLINE = 7,    /* shared small-IO SEND completion; seq_no carries send_buf buf_id */
    DIRECT_DATA_REQUEST = 8, /* DIRECT zero-copy SEND completion; mini_block carries the pool block index */
};

/* On-wire sequence_no is 23 bits (UrmaMessageHead); the RX side keeps a 64-bit logical
 * sequence (consume_seq_no_) and expands every received wire value into that space. The
 * expansion is unambiguous as long as the reorder window is below 2^22, which
 * UBS_RX_MAX_IN_FLIGHT is capped well under. The same width is reused for the seq_no
 * field of SenderCRContext so that READ completion tokens expand through the same rule. */
constexpr uint32_t URMA_SEQ_WIRE_BITS = 23;
constexpr uint64_t URMA_SEQ_WIRE_MOD = (1ULL << URMA_SEQ_WIRE_BITS);
constexpr uint64_t URMA_SEQ_WIRE_HALF = URMA_SEQ_WIRE_MOD / 2;

/*
 * SenderCRContext packs operation type, sequence number and socket fd into a 64-bit value
 * stored in the URMA completion record's user_ctx field. When a CQE is polled, the receiver
 * decodes user_ctx via this union to locate the corresponding connection and dispatch the handler.
 *
 * Bit layout (both views are 64 bits total, so the union stays one word):
 *   comm view:
 *     type    [ 0: 4]  5 bits  — OneSideSenderType
 *     seq_no  [ 5:27] 23 bits  — low 23 bits of seq_gen_, same width as the on-wire
 *                                UrmaMessageHead::sequence_no; RX re-expands it with RecoverSeqNo
 *                                before matching the 64-bit slot sequence.
 *     fd      [28:47] 20 bits  — socket file descriptor
 *     gen     [48:55]  8 bits  — socket fd generation (低 8 位): fd 复用后新旧 socket 世代不同,
 *                                CQE 分发时据此识别并丢弃上一连接的晚到 CQE
 *     rsvd    [56:63]  8 bits  — padding, must be 0
 *   direct view (DIRECT zero-copy SEND completion):
 *     type       [ 0: 4]  5 bits  — OneSideSenderType (DIRECT_DATA_REQUEST)
 *     mini_block [ 5:25] 21 bits  — pool mini-block index (relative to the pool base),
 *                                    enough for up to 128GB / 64KB = 2^21 blocks
 *     reserved   [26:63] 38 bits  — padding, must be 0
 */
union SenderCRContext {
    struct {
        uint64_t type : 5;    /* operation type (OneSideSenderType) */
        uint64_t seq_no : 23; /* low URMA_SEQ_WIRE_BITS of the message sequence number */
        uint64_t fd : 20;     /* socket file descriptor */
        uint64_t gen : 8;     /* socket fd generation, stamped from UrmaSocket::CqeGeneration() */
        uint64_t rsvd : 8;    /* padding, must be 0 */
    } comm;
    struct {
        uint64_t type : 5;        /* operation type (OneSideSenderType) */
        uint64_t mini_block : 21; /* pool mini-block index carried by a DIRECT message */
        uint64_t reserved : 38;   /* padding, must be 0 */
    } direct;
    uint64_t value;

    SenderCRContext(uint64_t val = 0) noexcept : value{val} {}
    /* gen 不提供默认值: 漏盖默认 0 会导致该 WR 的 CQE 被世代校验永久丢弃(连接挂死),
     * 必须显式传参 —— 无世代校验路径(如 CLOSE_NOTIFY 的 pending-close 分发)传 0 即可 */
    SenderCRContext(OneSideSenderType t, uint64_t seq, int fd_in, uint8_t gen_in) noexcept : comm{}
    {
        comm.type = t;
        comm.seq_no = seq;
        comm.fd = static_cast<uint64_t>(fd_in);
        comm.gen = gen_in;
    }
    /* DIRECT completion: no socket routing, only the pool mini-block index is needed so the
     * sender CQE handler can locate the Block and drop one reference. */
    SenderCRContext(OneSideSenderType t, uint32_t block_index) noexcept : direct{}
    {
        direct.type = t;
        direct.mini_block = block_index;
    }
};

union ReceiverCRContext {
    struct BufferedContext {
        uint64_t use_buf : 1;
        uint64_t jfr_index : 7;
        uint64_t buf_index : 16;
        uint64_t reserved : 40;

        explicit BufferedContext(uint32_t jfr = 0, uint32_t buf = 0) noexcept
            : use_buf{1U},
              jfr_index{jfr},
              buf_index{buf},
              reserved{0}
        {
        }
    } with_buf;

    struct NoBufferContext {
        uint64_t use_buf : 1;
        uint64_t reserved : 63;

        NoBufferContext() noexcept : use_buf{0U}, reserved{0} {}
    } no_buf;

    uint64_t value;

    explicit ReceiverCRContext(uint64_t val = 0) noexcept : value{val} {}
    ReceiverCRContext(uint32_t jfr_idx, uint32_t buf_idx) noexcept : with_buf{jfr_idx, buf_idx} {}
};

union WriteImmData {
    uint64_t data = 0;
    struct {
        uint64_t user_data : 20; /* bits 0-19 User-defined custom data */
        uint64_t reserved : 2;   /* bits 20-21 Reserved for URMA */
        uint64_t vjetty_id : 16; /* bits 22-37 Virtual jetty identifier (0-65535) */
        uint64_t cr_opcode : 2;  /* bits 38-39 Operation code tag (0-3) */
        uint64_t msn : 24;       /* bits 40-63 Message sequence number (0-16M) */
    } urma;
    struct {
        uint64_t opcode : 5;         /* bits 0-4 UBSocket ring buffer io op code (IOOpcode, 0~31) */
        uint64_t buffer_offset : 16; /* bits 5-20 ring buffer offset, 128B unit (0~65535 slots = 0~8MB) */
        uint64_t seq : 15;           /* bits 21-35 seq of the request being acked (0~32767) */
        uint64_t fd : 18;            /* bits 36-53 socket fd the request belongs to (0~262143) */
        uint64_t gen : 8;            /* bits 54-61 socket fd generation belongs to (0~256) */
        uint64_t reserved : 2;       /* bits 62-63 reserved, must be 0 */
    } ubsocket;

    WriteImmData() noexcept {}
    WriteImmData(uint64_t data) noexcept : data(data) {}
    WriteImmData(uint64_t op, uint64_t buf_off) noexcept : ubsocket{op, buf_off, 0, 0, 0, 0} {}
    WriteImmData(uint64_t op, uint64_t buf_off, uint64_t _seq, uint64_t _fd) noexcept
        : ubsocket{op, buf_off, _seq, _fd, 0, 0}
    {
    }
    WriteImmData(uint64_t op, uint64_t buf_off, uint64_t _seq, uint64_t _fd, uint64_t _gen) noexcept
        : ubsocket{op, buf_off, _seq, _fd, _gen, 0}
    {
    }
};

/* Ack seq stamping and the sender-side comparison must use the same bit width;
 * otherwise every seq beyond the mask width mismatches. The in-flight window is far
 * smaller than the 15-bit space (32768), so no two in-flight slots can collide on
 * the same masked seq even after wrap */
constexpr uint64_t URMA_IMM_ACK_SEQ_MASK = (1ULL << 15) - 1;

/* Slot head.user_ctx tri-state: 0 = not in flight; SENTINEL = in flight without
 * block_refs (written by inline/ctrl); real pointer = in flight (data message,
 * pointing to std::vector<BlockRef>). The sentinel is only null-checked, never
 * dereferenced */
constexpr uintptr_t URMA_INLINE_USER_CTX_SENTINEL = 1;

enum IOOpcode : uint8_t {
    PRE_WRITE = 0,         /* pre-write: trigger receiver to RDMA_READ */
    POST_WRITE = 1,        /* post-write: trigger sender to release send_buf and un-reference blocks */
    WRITE_IN_BAND = 2,     /* small IO inline write */
    WRITE_IN_BAND_ACK = 3, /* small IO write acknowledgment */
    CLOSE = 4,             /* FIN-like orderly close : sender has no more data to send */
    SHUTDOWN = 5,          /* FIN-like half-close (SHUT_WR): no more data to send, but socket stays open */
    KEEP_ALIVE = 6,        /* keep alive probe msg */
    KEEP_ALIVE_ACK = 7,    /* ack for keep alive probe msg */
    PRE_WRITE_COMPOSE = 8,
    DIRECT_SEND = 9,     /* DIRECT zero-copy SEND: no UrmaMessageHead, routing/framing carried in imm */
    POOL_DATA_BLOCK = 10 /* local-only RX marker: pool page (DIRECT/INLINE) materialized as a Block chain */
};

inline bool IsCtrlOpcode(uint64_t opcode) noexcept
{
    /* Zero-payload SEND_WITH_IMM notifications: they are received on the ctrl recv jetty so
     * they never consume a buffered 4K data page. */
    return opcode == POST_WRITE || opcode == WRITE_IN_BAND_ACK || opcode == CLOSE || opcode == SHUTDOWN ||
           opcode == KEEP_ALIVE || opcode == KEEP_ALIVE_ACK;
}

/*
 * 对端侧关闭状态 — 单向偏序: NONE →(SHUTDOWN)→ SHUT_WR →(CLOSE)→ CLOSED
 */
enum class PeerCloseState : uint8_t {
    NONE = 0,
    SHUT_WR = 1, /* 对端 SHUT_WR: 数据排尽后 readv 得 EOF, 本端仍可写 */
    CLOSED = 2,  /* 对端 CLOSE (其 fd 已关): 连接终态, readv EOF, 本端写不可达 */
    RESET = 3,   /* 连接级错误 CQE */
};

/*
 * 本端侧半关闭状态 — SHUT_WR / SHUT_RD 可分别置位并合并为 SHUT_RDWR,
 * 取值即位标志 (SHUT_RDWR == SHUT_WR | SHUT_RD), 合并用位或 + CAS。
 */
enum class LocalCloseState : uint8_t {
    NONE = 0,
    SHUT_WR = 1,   /* 本端 SHUT_WR: writev → -1/EPIPE */
    SHUT_RD = 2,   /* 本端 SHUT_RD: readv → 0/EOF */
    SHUT_RDWR = 3, /* 两个方向同时生效 */
};

/*
 * Memory layout (little-endian), sizeof(UrmaMessageHead) = 24 bytes:
 *
 *   [0..7 seq/offset/count/opcode/slice][8..15 ms_ctx][16..23 trace_time]
 *
 *   offset  bytes  field
 *   ------  -----  ------------------------------------------------------------
 *   0x00      8    one uint64_t bitfield word:
 *                    sequence_no     : 23   bits [22:0]
 *                    data_offset     : 16   bits [38:23]
 *                    data_count      : 18   bits [56:39]  (small io: bytes, large io: buffer count)
 *                    opcode          : 6    bits [62:57]  (same as WriteImmData::ubsocket.opcode)
 *                    first_slice_type: 1    bit  [63]     (0=DATA, 1=PTR; PRE_WRITE_COMPOSE only)
 *   0x08      8    ms_ctx, one uint64_t word:
 *                    message_size    : 16   bits [15:0]
 *                    user_ctx        : 48   bits [63:16]  (in-flight flag / block_refs ptr)
 *   0x10      8    trace_time             (uintptr_t)
 *   ------  -----  ------------------------------------------------------------
 *   total    24    (16-byte alignment no longer guaranteed)
 */
struct UrmaMessageHead {
    uint64_t sequence_no : 23;
    uint64_t data_offset : 16;
    uint64_t data_count : 18;      // small io: bytes count, large io: buffer count
    uint64_t opcode : 6;           // same meaning as WriteImmData::ubsocket.opcode (IOOpcode)
    uint64_t first_slice_type : 1; // PRE_WRITE_COMPOSE first slice type (never END): 0=DATA, 1=PTR
    union {
        struct {
            uint64_t message_size : 16; /* ring slot size (inline/large io) or compose message size */
            uint64_t user_ctx : 48;     /* in-flight flag or block_refs pointer (fits 48-bit user VA) */
        };
        uint64_t ms_ctx; /* whole-word access for atomic publish/clear of message_size + user_ctx */
    };
    uintptr_t trace_time = 0;
};

/* message_size occupies the low 16 bits of ms_ctx and user_ctx the high 48 bits
 * (little-endian bitfield layout). Atomic publish/clear must operate on the whole
 * ms_ctx word; these helpers pack/unpack it without touching unrelated bits. */
constexpr uint64_t URMA_MS_CTX_SIZE_MASK = 0xFFFFULL;
constexpr uint64_t URMA_MS_CTX_USER_CTX_MASK = 0xFFFFFFFFFFFFULL;

inline uint64_t PackMessageSizeUserCtx(uint32_t messageSize, uintptr_t userCtx) noexcept
{
    return (static_cast<uint64_t>(messageSize) & URMA_MS_CTX_SIZE_MASK) |
           ((static_cast<uint64_t>(userCtx) & URMA_MS_CTX_USER_CTX_MASK) << 16);
}

inline uintptr_t UnpackUserCtx(uint64_t msCtx) noexcept
{
    return static_cast<uintptr_t>(msCtx >> 16);
}

struct PageBufferInMessage {
    uint64_t addr : 48; /* buffer address (fits 48-bit user VA) */
    uint64_t size : 16; /* segment length; <= 64KB - sizeof(Block), fits 16 bits */
};
static_assert(sizeof(PageBufferInMessage) == sizeof(uint64_t), "PageBufferInMessage must be one 8-byte word");

/* Compose 小IO内联段与描述符段的分界阈值（字节）：<= 该值的 iov 内联进 PRE_WRITE_COMPOSE */
#define URMA_COMPOSE_TINY_IO_MAX 100U

/* PRE_WRITE_COMPOSE 单条消息的 send_buf/大IO上限由运行时配置提供：
 * UBS_COMPOSE_MAX_SEND_BUF_UNITS（默认 8 * 128B）与
 * UBS_COMPOSE_MAX_LARGE_64K_UNITS（默认 16 * 64KB） */

/* Protocol hard caps for one PRE_WRITE_COMPOSE message. They mirror the upper bounds of the
 * UBS_COMPOSE_* setting ranges and let the receiver reject peer-supplied slice geometry before
 * allocating local blocks (never trust the wire counters beyond the protocol maximum):
 *   64 * 64KB = 4MB large-IO payload, 511 * 128B = ~64KB control message + inline data. */
#define URMA_COMPOSE_MAX_LARGE_BYTES (64ULL * 64ULL * 1024ULL)
#define URMA_COMPOSE_MAX_CTRL_BYTES (511ULL * 128ULL)
#define URMA_COMPOSE_MAX_LOGICAL_BYTES (URMA_COMPOSE_MAX_LARGE_BYTES + URMA_COMPOSE_MAX_CTRL_BYTES)

/* next 字段编码：下一段的类型（首段类型存放在 UrmaMessageHead::first_slice_type 1 位） */
enum ComposeSliceType : uint8_t {
    COMPOSE_SLICE_DATA = 0,
    COMPOSE_SLICE_PTR = 1,
    COMPOSE_SLICE_END = 2,
};

struct __attribute__((packed)) ComposePtrSlice {
    uint64_t addr : 48;
    uint64_t size : 16;
    uint8_t next_slice_type : 2; // next slice type: 0=DATA, 1=PTR, 2=END (ComposeSliceType)
    uint8_t reserved : 6;
};
static_assert(sizeof(ComposePtrSlice) == 9, "ComposePtrSlice must be 9 packed bytes");

struct ComposeDataSlice {
    uint16_t size : 14;
    uint16_t next_slice_type : 2; // next slice type: 0=DATA, 1=PTR, 2=END (ComposeSliceType)
    uint8_t data[0];
};

struct UrmaMessageDataBody {
    PageBufferInMessage sender_buffers[0];
};

struct UrmaMessageInlineBody {
    uint8_t data[0];
};

struct UrmaCtrlMessage {
    UrmaMessageHead head;
    union {
        UrmaMessageDataBody large_io;
        UrmaMessageInlineBody small_io;
    };
};
constexpr uint32_t URMA_INLINE_BLOCK_HEAD_SIZE =
    32U; /* sizeof(ubs::Block); see static_assert in urma_data_rx_ops.cpp */
/* Inline payload offset. The 24-byte UrmaMessageHead is followed by an 8-byte pad so the payload
 * starts at sizeof(Block): the receiver overwrites [0,32) with a valid Block and hands the page to
 * the upper layer via the same zero-copy path as DIRECT. */
constexpr uint32_t URMA_INLINE_MESSAGE_CTRL_COST = URMA_INLINE_BLOCK_HEAD_SIZE;
static_assert(sizeof(UrmaMessageHead) <= URMA_INLINE_MESSAGE_CTRL_COST,
              "inline payload offset must cover UrmaMessageHead");

/* Round a byte count up to a whole multiple of `unit`: the single arithmetic form behind
 * every ring allocation size and transfer-length computation. Both arguments are fully
 * parenthesized so arbitrary expressions are safe to pass; `unit` must be > 0. */
#define URMA_ROUND_UP_TO_UNIT(bytes, unit) ((((bytes) + (unit) - 1) / (unit)) * (unit))

/* runtime helper: unit comes from UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT, replacing the former
 * compile-time URMA_CTRL_ONLY_BUF_SIZE. (The former URMA_INLINE_DATA_THRESHOLD
 * compile-time constant lives on as UrmaSetting::UBS_INLINE_DATA_THRESHOLD.) */
inline uint64_t UrmaCtrlOnlyBufSize(uint32_t unit)
{
    return URMA_ROUND_UP_TO_UNIT(sizeof(UrmaMessageHead), unit);
}
/* ctrl-only notification size (CLOSE/SHUTDOWN carry no payload) */

constexpr uint32_t URMA_MAX_CONTEXT_COUNT = 32;

struct UrmaContextHealthEntry {
    uint32_t eid_index;
    uint8_t is_bad;
};

struct UrmaNegotiateReq {
    uint32_t peer_version;
    ub_trans_mode trans_mode;
    uint32_t send_buf_kb;
    uint32_t recv_buf_kb;
    uint32_t conn_flag;
    uint32_t context_count;
    UrmaContextHealthEntry context_health[URMA_MAX_CONTEXT_COUNT]; /* deprecated: is_bad is always 0 */
    uint64_t last_conn_id; /* previous broken conn_id for this peer, 0 means none */
    uint8_t path_cooling_mask; /* client -> server: bit(path_id - 1) marks a cooled path */
    int32_t client_physical_cpu_id; /* client affinity sample; negative means unknown */
};

struct UrmaNegotiateRsp {
    int32_t ret_code;
    uint32_t negotiated_version;
    ub_trans_mode trans_mode;
    uint32_t send_buf_kb;
    uint32_t recv_buf_kb;
    uint32_t conn_flag;
    int32_t selected_context_index; /* deprecated: path selection uses selected_path_id */
    uint64_t conn_id; /* acceptor-assigned connection id, 0 means invalid */
    int32_t selected_path_id; /* 1..8 on success, 0 means no usable path */
};

/**
 * @brief Unique identifier for a remote node
 *
 * A remote node is identified by the triple (EID, process-id, namespace, conn_id).
 * Used as the key in unordered_map for remote segment lookup.
 */
struct IdentifyNode {
    urma_eid_t eid;        /**< URMA endpoint identifier (16 bytes) */
    uint32_t pid;          /**< OS process identifier */
    char ns[NAME_MAX + 1]; /**< Logical namespace for multi-tenancy */
    uint32_t ctx_id;       /**< Context id  */

    IdentifyNode() noexcept : eid({0}), pid(0), ctx_id(0)
    {
        ns[0] = '\0';
    }

    explicit IdentifyNode(urma_eid_t e, uint32_t p, const char *n, uint64_t c = 0) noexcept : eid(e), pid(p), ctx_id(c)
    {
        strncpy(ns, n, NAME_MAX + 1);
        ns[NAME_MAX] = '\0';
    }

    bool operator==(const IdentifyNode &other) const
    {
        return eid.in6.subnet_prefix == other.eid.in6.subnet_prefix &&
               eid.in6.interface_id == other.eid.in6.interface_id && pid == other.pid &&
               strncmp(ns, other.ns, NAME_MAX + 1) == 0 && ctx_id == other.ctx_id;
    }
};

/**
 * @brief Hash functor for IdentifyNode
 *
 * Combines hashes of all five fields (subnet_prefix, interface_id, pid, ns, conn_id)
 * using XOR, suitable for use as the hash policy of std::unordered_map.
 */
struct RemoteNodeHash {
    size_t operator()(const IdentifyNode &node) const noexcept
    {
        return std::hash<uint64_t>()(node.eid.in6.subnet_prefix) ^ std::hash<uint64_t>()(node.eid.in6.interface_id) ^
               std::hash<uint32_t>()(node.pid) ^ std::hash<std::string>()(node.ns) ^ std::hash<uint64_t>()(node.ctx_id);
    }
};

struct UrmaSockBufInfo {
    uintptr_t buf = 0; /* address of buf */
    uint32_t size = 0; /* size in bytes */
};

/**
 * Exchange info for connecting
 */
/* Version of the resource-exchange frame. Bump when UrmaSockExInfo/UrmaSockSegExInfo layout
 * or the conn-buf handshake semantics change. The exchange is struct-sized, so a version
 * mismatch is rejected before any of the new fields are consumed. */
constexpr uint32_t URMA_EXCHANGE_VERSION = 2;
constexpr uint32_t UBS_CONN_BUF_CAP_SHARED = 1U << 0;
/* Shared small IO releases its 4K send_buf from the sender SEND completion CQE. Peers that do not
 * advertise this bit keep the legacy WRITE_IN_BAND_ACK release path. */
constexpr uint32_t UBS_CONN_BUF_CAP_INLINE_CQE_RELEASE = 1U << 1;

struct UrmaSockExInfo {
    UrmaSockBufInfo my_send_buf; /* my address and size info for send */
    UrmaSockBufInfo my_recv_buf; /* my address and size info for receive */
    urma_jetty_id_t raw_jetty_id{};
    uint32_t jetty_token = 0; /* data recv jetty token for ImportRemoteJetty */
    urma_jetty_id_t ctrl_raw_jetty_id{};
    uint32_t ctrl_jetty_token = 0; /* ctrl recv jetty token (shared conn-buf) */
    uint8_t conn_buf_mode = 0;     /* ConnBufMode used by the peer */
    uint32_t exchange_version = URMA_EXCHANGE_VERSION;
    uint32_t conn_buf_caps = 0; /* UBS_CONN_BUF_CAP_* */
    uint32_t seg_token = 0;   /* segment token id for import-free user tseg */
    uint32_t local_fd = 0;
    uint32_t local_gen = 0;
};

/*
 * 段信息交换 wire 帧（非 LengthPrefixed，两端按 sizeof 定长收发的裸 struct）。
 * 字段类型与顺序必须与同步路径 UrmaSocket::DoExchangeSocketResources 内部定义完全一致，
 * 保证全异步 server 与既有 client/半异步 server wire 互通。
 */
struct UrmaSockSegExInfo {
    UrmaSockExInfo ex{};
    IdentifyNode node;
    uint32_t uasid;
    uintptr_t pool_start_addr;
    urma_seg_t seg{};
};

static_assert(sizeof(UrmaSockSegExInfo) <= CONN_CTRL_BUF_SIZE,
              "UrmaSockSegExInfo must fit in the per-connection control buffer");

enum UrmaDataSizeType : uint8_t {
    DST_SMALL_DATA = 0,
    DST_LARGE_DATA,

    /* add here */
    DST_COUNT
};

enum UrmaDataState : uint8_t {
    DS_INIT = 0,            /* init state */
    DS_DURING_READ_WRITE,   /* issued read/write */
    DS_READ_WRITE_FINISHED, /* read/write finished successfully */
    DS_READ_WRITE_FAILED,   /* read/write failed */
    DS_READY,               /* ready for user to read */
    DS_READ,                /* read by user */
    DS_DELETED,             /* between */

    /* add here */
    DS_COUNT,
};

enum UrmaDataRBColour : uint8_t {
    RB_RED = 0,
    RB_BLACK,
};

/* make sure the size is 64bytes */
struct UrmaDataMeta {
    UrmaDataMeta *next = nullptr;                /* link to meta for batch read/write */
    void *io_buf = nullptr;                      /* pointer to really io buf */
    UrmaDataSizeType data_type = DST_SMALL_DATA; /* data size type */
    UrmaDataState state = DS_INIT;               /* state to store the type  */
    uint8_t reserved[5]{};                       /* reserved */
    UrmaDataRBColour rb_parent_colour = RB_RED;  /* parent node color for rb tree */
    UrmaDataMeta *rb_left_child = nullptr;       /* left child for rb tree */
    UrmaDataMeta *rb_right_child = nullptr;      /* right child for rb tree */
    uint64_t reserved2[3]{};                     /* reserved */
};

/**
 * Urma cqe handler
 * @param flags            [in] optional flags
 * @param cr_count         [in] completion count
 * @param cr               [in] completion array ptr
 */
using UrmaCqeHandler = std::function<Result(uint32_t flags, int cr_count, urma_cr_t *cr)>;

/**
 * @brief Event types dispatched from the poller thread to the consumer thread in the
 *        epoll_wait-driven dispatcher mode (see EpollHandleMode).
 *
 * Names follow the UrmaRxOps processor method each event is forwarded to. Payload layout is
 * defined by EpollDispatchCommandUnion and carried through the MPSC dispatch queue
 * (MPSCRingQueue<uint64_t>).
 */
enum class EpollDispatchCommandType : uint16_t {
    DATA_REACHED,             /**< dedicate conn-buf: imm_data; forwarded to UrmaRxOps::ProcessDataReached */
    DATA_REACHED_POOL,        /**< shared conn-buf: ReceiverCRContext; forwarded to UrmaRxOps::ProcessDataReached */
    DATA_READ_FINISHED,       /**< RDMA READ completed (seq_no); forwarded to UrmaRxOps::ProcessDataReadFinished */
    DATA_REACHED_POOL_DIRECT, /**< shared conn-buf DIRECT: recv_ctx + seq + length, no header in the page */
};

/**
 * @brief 64-bit dispatch payload shared between the poller thread and the consumer thread.
 *
 * DATA_REACHED: [imm(62b) | type(2b)]; the top 2 bits overlay WriteImmData's reserved[2].
 * DATA_READ_FINISHED: [seq_no(32b) | reserved(30b) | type(2b)].
 * Produced by MakeDataReached / MakeDataReadFinished, carried as a uint64_t through the MPSC
 * queue, and decoded by the consumer thread through Type()/ImmData()/SeqNo().
 *
 * Producer and consumer always run inside the same binary, so the in-memory layout stays
 * consistent regardless of the CPU byte order of the uint64_t representation.
 */
union EpollDispatchCommandUnion {
    WriteImmData imm_data; /* DATA_REACHED: full imm word; command overlays reserved[62:63] */

    struct {
        uint64_t imm : 62;    /* bits 0-61: WriteImmData value without its reserved 2 bits */
        uint64_t command : 2; /* bits 62-63: EpollDispatchCommandType */
    } data_reached;

    /* DATA_REACHED_POOL (INLINE) reuses bit 24 of the imm word to flag that the poller already
     * reposted a fresh page and the received page is now owned by the slot (built into a Block). */
    static constexpr uint64_t DATA_REACHED_POOL_REPOSTED_BIT = 1ULL << 24;

    /* DATA_REACHED_POOL_DIRECT: the DIRECT page carries raw payload (no UrmaMessageHead), so the
     * drain side needs the wire seq and the payload length carried alongside the recv page. */
    struct {
        uint64_t recv_ctx : 24; /* bits 0-23: ReceiverCRContext low 24 bits (use_buf/jfr/buf) */
        uint64_t seq : 15;      /* bits 24-38: DIRECT wire seq (imm.ubsocket.seq) */
        uint64_t len : 13;      /* bits 39-51: payload length (<= 4K page) */
        uint64_t reposted : 1;  /* bit 52: poller already reposted a fresh page; slot owns the old one */
        uint64_t reserved : 9;  /* bits 53-61: must be 0 */
        uint64_t command : 2;   /* bits 62-63: EpollDispatchCommandType */
    } pool_direct;

    struct {
        uint64_t seq_no : 32;   /* bits 0-31: message sequence number */
        uint64_t reserved : 30; /* bits 32-61: must be 0 */
        uint64_t command : 2;   /* bits 62-63: EpollDispatchCommandType */
    } read_finish;

    uint64_t value; /**< raw uint64_t payload passed through the dispatch queue */

    explicit EpollDispatchCommandUnion(uint64_t val = 0) noexcept : value(val) {}

    static EpollDispatchCommandUnion MakeDataReached(uint64_t write_imm) noexcept
    {
        EpollDispatchCommandUnion cmd;
        cmd.imm_data.data = write_imm;
        cmd.data_reached.command = static_cast<uint64_t>(EpollDispatchCommandType::DATA_REACHED);
        return cmd;
    }

    static EpollDispatchCommandUnion MakeDataReachedPool(ReceiverCRContext recv_ctx, bool reposted = false) noexcept
    {
        EpollDispatchCommandUnion cmd;
        cmd.data_reached.imm = (recv_ctx.value & 0xFFFFFFULL) | (reposted ? DATA_REACHED_POOL_REPOSTED_BIT : 0ULL);
        cmd.data_reached.command = static_cast<uint64_t>(EpollDispatchCommandType::DATA_REACHED_POOL);
        return cmd;
    }

    static EpollDispatchCommandUnion MakeDataReachedPoolDirect(ReceiverCRContext recv_ctx, uint16_t seq, uint16_t len,
                                                               bool reposted = false) noexcept
    {
        EpollDispatchCommandUnion cmd;
        cmd.pool_direct.recv_ctx = recv_ctx.value & 0xFFFFFFULL;
        cmd.pool_direct.seq = seq;
        cmd.pool_direct.len = (len > 0x1FFFU) ? 0x1FFFU : len;
        cmd.pool_direct.reposted = reposted ? 1U : 0U;
        cmd.pool_direct.reserved = 0;
        cmd.pool_direct.command = static_cast<uint64_t>(EpollDispatchCommandType::DATA_REACHED_POOL_DIRECT);
        return cmd;
    }

    static EpollDispatchCommandUnion MakeDataReadFinished(uint32_t seq_no) noexcept
    {
        EpollDispatchCommandUnion cmd;
        cmd.read_finish.seq_no = seq_no;
        cmd.read_finish.reserved = 0;
        cmd.read_finish.command = static_cast<uint64_t>(EpollDispatchCommandType::DATA_READ_FINISHED);
        return cmd;
    }

    EpollDispatchCommandType Type() const noexcept
    {
        return static_cast<EpollDispatchCommandType>(data_reached.command);
    }

    /* Valid when Type() == DATA_REACHED. */
    uint64_t ImmData() const noexcept
    {
        WriteImmData imm{value};
        /* drop the 2 command bits overlaid on ubsocket.reserved [62:63]; note this is NOT
         * urma.reserved, which occupies a different 2-bit slot [20:21] of the same word */
        imm.ubsocket.reserved = 0;
        return imm.data;
    }

    /* Valid when Type() == DATA_REACHED_POOL. */
    ReceiverCRContext RecvCtx() const noexcept
    {
        return ReceiverCRContext{data_reached.imm & 0xFFFFFFULL};
    }
    bool PoolReposted() const noexcept
    {
        return (data_reached.imm & DATA_REACHED_POOL_REPOSTED_BIT) != 0;
    }

    /* Valid when Type() == DATA_REACHED_POOL_DIRECT. */
    ReceiverCRContext PoolDirectRecvCtx() const noexcept
    {
        return ReceiverCRContext{pool_direct.recv_ctx};
    }
    uint16_t PoolDirectSeq() const noexcept
    {
        return static_cast<uint16_t>(pool_direct.seq);
    }
    uint16_t PoolDirectLen() const noexcept
    {
        return static_cast<uint16_t>(pool_direct.len);
    }
    bool PoolDirectReposted() const noexcept
    {
        return pool_direct.reposted != 0;
    }

    /* Valid when Type() == DATA_READ_FINISHED. */
    uint32_t SeqNo() const noexcept
    {
        return static_cast<uint32_t>(read_finish.seq_no);
    }
};

static_assert(sizeof(EpollDispatchCommandUnion) == sizeof(uint64_t),
              "EpollDispatchCommandUnion must stay a single 8-byte payload for the MPSC queue");
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SOCKET_TYPES_H
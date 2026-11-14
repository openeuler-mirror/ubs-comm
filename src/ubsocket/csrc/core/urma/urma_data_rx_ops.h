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
#ifndef UBS_COMM_URMA_DATA_RX_OPS_H
#define UBS_COMM_URMA_DATA_RX_OPS_H

#include <pthread.h>
#include <atomic>
#include <cstdint>
#include <vector>

#include "core/ubsocket_data_rx.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_event_dispatch.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Receive slot state machine for tracking per-message lifecycle:
 *   IDLE      --(WRITE_IN_BAND CQE arrives)--> DATA_READY  (inline data, ready to consume)
 *   IDLE      --(PRE_WRITE CQE arrives)------> READING     (RDMA READ issued)
 *   READING   --(RDMA READ CQE completes)----> DATA_READY  (data in blocks, ready to consume)
 *   READING   --(READ chain exceeds credit)--> PARKED      (批次已提交, 无信用 post 后续批)
 *   PARKED    --(credit released)-----------> READING      (DrainParkedReads 续批)
 *   DATA_READY--(consumer fully reads)-------> IDLE         (slot freed, seq_no advanced)
 *
 * PARKED 保留 slot/blocks/未提交的 WR 链, 因此不改变 seq 顺序; 对端只看到延迟的 POST_WRITE。
 */
enum LargeIoRxState : uint8_t {
    URMA_RX_STS_IDLE = 0,
    URMA_RX_STS_READING,
    URMA_RX_STS_DATA_READY,
    URMA_RX_STS_PARKED,
    URMA_RX_STS_COUNT
};

/* One parsed slice of a PRE_WRITE_COMPOSE message (data slice carries inline_data, ptr slice
 * carries addr/flags). Namespace scope so the file-local chain parser can share it. */
struct ComposeParsedSlice {
    uint8_t type;
    uint32_t size;
    size_t logical_offset;
    const uint8_t *inline_data; /* data slices only */
    uint64_t addr;              /* ptr slices only */
    uint32_t flags;             /* ptr slices only */
};

class UrmaRxOps : public DataRxOps {
public:
    explicit UrmaRxOps(int fd);
    ~UrmaRxOps() override;

    /*
     * Poller/CQE-side "data reached" entry, invoked when a WRITE_IMM CQE arrives.
     * Places the message onto a slot so ReadV can consume it:
     *   - WRITE_IN_BAND: slot transitions to DATA_READY;
     *   - PRE_WRITE: triggers RDMA READ (IssueReadRequest).
     *
     * Delegates to the rx_dispatcher_ strategy selected by the EpollHandleMode at construction:
     *   - Inline mode: the poller thread processes the event immediately and the caller wakes
     *     the read side on UBS_OK (see returns below).
     *   - Dispatcher mode: the event is enqueued and the read side is woken inside the strategy,
     *     returning UBS_DEFERRED — the actual slot progression runs later inside ReadV.
     *
     * Returns: UBS_OK head-of-line is ready, caller may wake the read side;
     *          UBS_LATER_SEQ stored out of order (wake when head-of-line arrives);
     *          UBS_PREFILL_RX slot occupied by an in-flight message;
     *          UBS_ERROR enqueue/processing failure;
     *          UBS_DEFERRED Dispatcher only: already enqueued and woken, caller must not wake again.
     */
    Result DataReached(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm) noexcept
    {
        return rx_dispatcher_->HandleDataReached(*this, sock, seq_no, write_imm);
    }

    /*
     * Poller/CQE-side "RDMA READ finished" entry, invoked when a READ_DATA_REQUEST CQE arrives.
     * Validates the slot is in READING, replies POST_WRITE to the sender, and transitions
     * the slot to DATA_READY. Strategy semantics match DataReached.
     *
     * Returns: UBS_OK consumer may proceed;
     *          UBS_LATER_SEQ out of order;
     *          UBS_ERROR slot state is not READING or enqueue failed;
     *          UBS_DEFERRED Dispatcher only: already enqueued and woken.
     */
    Result DataReadFinished(const SocketPtr &sock, uint64_t seq_no) noexcept
    {
        return rx_dispatcher_->HandleDataReadFinished(*this, sock, seq_no);
    }

    /*
     * Main read entry point (override of DataRxOps::ReadV). Consumes ready data from
     * the ring slots in sequence order. For PRE_WRITE slots with UBS_IO_FLAG_USE_BRPC_BLOCK
     * flag, takes the zero-copy path (ZeroCopyRead); otherwise copies inline data from
     * recv_buf via ConsumeInlineData, or copies RDMA-read Block data via ConsumeBlockData.
     *
     * Returns: number of bytes copied to iov, or -1 with errno set (EINVAL/EAGAIN).
     */
    ssize_t ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) override;

    /*
     * Trigger poll-in event on the socket (override of DataRxOps::TriggerPollIn).
     * Currently a no-op stub returning UBS_OK.
     */
    Result TriggerPollIn(const SocketPtr &sock, uint32_t flags) override;

    /*
     * Obtains the trace time of the current slot.
     * @return trace time of the current slot, 0 for error
     */
    uint64_t CurrentTraceNsTime();

    /* 进程内唯一连接令牌: fd 关闭后会被复用, 等待表以 (fd, identity) 为键区分新旧连接。 */
    uint64_t Identity() const noexcept
    {
        return identity_;
    }

    /*
     * 按 seq 顺序重试 PARKED 槽, 直到信用耗尽或没有 PARKED 槽为止。仅连接执行线程调用;
     * 调用方通过持有的 SocketPtr 钉住整个槽链表。
     */
    void DrainParkedReads(const SocketPtr &sock) noexcept;

    /*
     * READ 批 CQE 返回非 SUCCESS 时不会再有 DataReadFinished: 必须显式拆掉该 seq 的链,
     * 归还本批已占用的进程级信用并回收槽, 否则信用会永久滞留、逐步饿死其他连接。
     * 仅当槽处于 READING/PARKED 时生效 (DATA_READY 的数据不因错误 CQE 丢弃)。
     */
    void AbortRead(uint64_t seq_no) noexcept;

private:
    /*
     * Single read attempt: consumes whatever data is ready. EAGAIN means
     * nothing was consumed, so the blocking loop can retry after a wakeup.
     */
    ssize_t ReadVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags);

    /* 已构建的 READ WR 链, 后缀未 post 完期间由 DataSlot 持有 (定义见下)。 */
    struct BuildReadWrCtx;

    /*
     * Per-message receive state machine node. Nodes are recycled through the shared
     * UrmaDataSlotPool, so the slot footprint follows the in-flight window instead of a
     * fixed 256-entry inline array. Links and the head/tail cursors are guarded by slot_lock_;
     * rx_state stays atomic so the producer/consumer handoff remains lock-free.
     */
    struct DataSlot {
        DataSlot *next{nullptr};                                /* next slot in ascending seq_no order */
        std::atomic<LargeIoRxState> rx_state{URMA_RX_STS_IDLE}; /* current state in the state machine */
        uint64_t seq_no{INVALID_SEQ};                           /* message sequence number */
        uint64_t write_imm{0};                                  /* WRITE_IMM immediate data (opcode + buffer offset) */
        Block *data_block{nullptr};                             /* chain of received data blocks (PRE_WRITE path) */
        uint64_t start_read_time{0};                            /* timestamp when RDMA READ was issued (for timeout) */
        BuildReadWrCtx *wr_ctx{nullptr};                        /* 未 post 完的 READ 链 (后缀非空) */
        uint16_t held{0};     /* 当前已提交到 SQ 的那一批 WR 的信用记账 (由该批 CQE 归还) */
        uint16_t next_post{0}; /* 首个尚未提交的 WR 下标 */
        std::atomic<bool> posting{false}; /* 续批互斥: 同一槽同一时刻只允许一个执行者 post */
    };
    static_assert(sizeof(DataSlot) <= 64, "DataSlot must fit the 64B UrmaDataSlotPool stride");

    /* Cursor tracking scatter-gather read progress across iov entries. */
    struct IovWriter {
        const struct iovec *iov; /* pointer to user iov array */
        int iovcnt;              /* number of iov entries */
        int idx;                 /* current iov entry index */
        size_t offset;           /* byte offset within current iov entry */
        size_t written;          /* total bytes written so far */
    };

    /*
     * Accumulator context for BuildReadWrs. Collects constructed RDMA READ
     * work requests and their SGE arrays. Pre-reserves 256 WR slots.
     */
    struct BuildReadWrCtx {
        UrmaIoBufferPool *allocator;
        UrmaSocket *urma_sock;
        uint64_t user_ctx;
        std::vector<urma_jfs_wr_t> wrs;
        std::vector<urma_sge_t> src_sges;
        std::vector<urma_sge_t> dst_sges;

        BuildReadWrCtx(UrmaIoBufferPool *alloca, UrmaSocket *sock, uint64_t ctx) noexcept
            : allocator(alloca),
              urma_sock(sock),
              user_ctx(ctx)
        {
            wrs.reserve(256U);
            src_sges.reserve(256U);
            dst_sges.reserve(256U);
        }
    };

    /*
     * Sends a control response via RDMA PostWriteImm. Used for:
     *   POST_WRITE       — acknowledge large IO completion to sender
     *   WRITE_IN_BAND_ACK — acknowledge inline write data consumed
     * Writes sizeof(UrmaMessageHead) from local recv_buf to remote send_buf.
     * @param ack_seq 发送侧消息 seq, 盖章到回执 imm 的 urma_reserved 域,
     *                供发送方做回执身份校验 (在途登记表按 seq 查表)。
     */
    Result ResponseCtrlMessage(const SocketPtr &sock, IOOpcode opcode, uint64_t offset, uint64_t ack_seq) noexcept;

    /*
     * Processes a PRE_WRITE notification for large IO. Reads PageBufferInMessage
     * entries from recv_buf, imports remote segments, allocates local Blocks,
     * builds and posts RDMA READ WRs. Slot moves IDLE→READING; DataReadFinished
     * is called when the RDMA READ CQE arrives.
     */
    Result IssueReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm, DataSlot &slot) noexcept;

    /* A ptr slice inside a PRE_WRITE_COMPOSE message (logical_offset = its byte offset in the
     * composed payload stream, used to place the RDMA READ data inside the materialized chain). */
    struct ComposePtrSliceInfo {
        uint64_t addr;
        uint32_t size;
        uint32_t flags;
        size_t logical_offset;
    };

    /*
     * Processes a PRE_WRITE_COMPOSE notification: parses the mixed slice chain, materializes the
     * whole logical payload into slot.data_block (inline data slices copied in place, ptr
     * slices pulled by RDMA READ at their logical offsets). When no ptr slice exists the
     * message is ready immediately and POST_WRITE is returned right away; otherwise the slot moves
     * IDLE→READING and DataReadFinished replies POST_WRITE once every READ completes.
     */
    Result IssueComposeReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm, DataSlot &slot) noexcept;

    /* Parses the compose slice chain from recv_buf (validates geometry, rejects empty chains). */
    Result ParseComposeSlices(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t offset,
                              std::vector<ComposeParsedSlice> &parsed, size_t &total_logical) noexcept;

    /* Allocates slot.data_block and materializes the payload: data slices copied in place, ptr
     * slices collected into `ptr_slices`. Releases the slot block on failure. */
    Result MaterializeComposePayload(const SocketPtr &sock, uint64_t seq_no, DataSlot &slot,
                                     const std::vector<ComposeParsedSlice> &parsed, size_t total_logical,
                                     std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept;

    /* Imports the remote segments, builds/posts the RDMA READ chain and moves the slot to READING. */
    Result PostComposeReads(const SocketPtr &sock, uint64_t seq_no, UrmaSocket *urma_sock, DataSlot &slot,
                            const std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept;

    /* Builds RDMA READ WRs for the ptr slices of a compose message, targeting their logical
     * offsets inside the materialized local block chain. */
    void BuildComposeReadWrs(const SocketPtr &sock, const std::vector<ComposePtrSliceInfo> &ptr_slices,
                             Block *head_block, BuildReadWrCtx &ctx) noexcept;

    /*
     * Allocates a chain of Blocks from the IO buffer pool to hold total_bytes.
     * Blocks are linked via SetNext(). Returns nullptr on allocation failure.
     */
    Block *AllocBlocksForReq(uint32_t total_bytes) noexcept;

    /*
     * Builds RDMA READ WRs from the sender's PageBufferInMessage descriptors.
     * Pairs each remote buffer segment with the corresponding local Block.
     * Results accumulated into ctx.wrs as a linked list.
     */
    void BuildReadWrs(const SocketPtr &sock, uint32_t data_count, uint64_t msg_offset, Block *head_block,
                      BuildReadWrCtx &ctx) noexcept;

    /*
     * Zero-copy read for PRE_WRITE (large IO) with UBS_IO_FLAG_USE_BRPC_BLOCK.
     * Moves slot's data_block chain into block_cache_, then cuts blocks from cache
     * and links them to the output Block (iov[0].iov_base). Advances consume_seq_no_
     * when cache is fully drained.
     *
     * Returns: bytes linked into the output chain.
     */
    ssize_t ZeroCopyRead(const SocketPtr &sock, DataSlot &slot, uint64_t seq, IovWriter &w) noexcept;

    /*
     * Copies data from the slot's Block chain (populated by RDMA READ) into the
     * user iovec. Handles partial reads via consume_offset_. Sends POST_WRITE and
     * advances consume_seq_no_ when fully consumed.
     *
     * Returns: true if all data consumed, false if partially read.
     */
    bool ConsumeBlockData(const SocketPtr &sock, DataSlot &slot, IovWriter &w, uint32_t flags) noexcept;

    /*
     * Copies inline data from recv_buf (sender's WRITE_IN_BAND) into the user
     * iovec. Sends WRITE_IN_BAND_ACK and advances consume_seq_no_ when fully
     * consumed.
     *
     * Returns: true if all inline data consumed, false if partially read.
     */
    bool ConsumeInlineData(const SocketPtr &sock, DataSlot &slot, IovWriter &w, uint32_t flags) noexcept;

    /*
     * Releases all Blocks in a slot's data_block chain via DecRef(). Sets
     * slot.data_block to nullptr. Static — does not depend on instance state.
     */
    static void ReleaseBlockInSlot(DataSlot &slot) noexcept;

    /*
     * Real processing backend: places the message onto a slot
     * (WRITE_IN_BAND -> DATA_READY, PRE_WRITE -> IssueReadRequest).
     * Executed by one of two actors — the poller thread in Inline mode, or the ReadV drain
     * in Dispatcher mode; the rx_dispatcher_ strategy guarantees they never run concurrently.
     */
    Result ProcessDataReached(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm) noexcept;

    /*
     * Real processing backend: validates READING -> sends POST_WRITE response -> sets
     * DATA_READY. Actors same as above.
     */
    Result ProcessDataReadFinished(const SocketPtr &sock, uint64_t seq_no) noexcept;

    /*
     * 提交当前批 READ WR (从 slot.next_post 起的前缀), 按进程信用授予量截断。
     * 每批尾 WR 置 complete_enable + user_ctx, 该批 CQE 归还本批信用并驱动下一批。
     * 返回: UBS_OK 末批已提交; UBS_LATER_SEQ 仍有后缀 (批已提交或信用耗尽进入 PARKED);
     *       UBS_ERROR 提交失败 (已清理 wr_ctx/blocks)。
     */
    Result TryPostReadChain(const SocketPtr &sock, DataSlot &slot) noexcept;

    /* 标记槽为 PARKED 并在进程级等待表登记本连接。 */
    void ParkReadSlot(DataSlot &slot) noexcept;

    /* 归还槽上未完成批的信用并释放未提交的 WR 链 (槽回收/拆链路径统一入口)。 */
    void ReleaseSlotChargeAndCtx(DataSlot &slot) noexcept;

    /* 链表中已无 PARKED 槽时注销等待条目, 避免错误路径移除槽后留下陈旧 waiter。 */
    void UnparkIfNoParked() noexcept;

    /*
     * LT support hook: called at ReadV exit. Clears EPOLLIN reachability and resets readable flag,
     * then re-checks the slot at consume cursor. If still ready, refills via NotifySocketReadable
     * (clear-then-check-then-refill prevents lost wakeup race with notifier).
     */
    void ClearReadableIfDrained(const SocketPtr &sock) noexcept;

    /* ---- slot list management (head_/tail_/next guarded by slot_lock_) ---- */

    /* Allocates a slot node from the shared object pool, initialized for seq_no. nullptr on OOM. */
    DataSlot *AcquireSlot(uint64_t seq_no) noexcept;

    /* Returns a slot node to the shared object pool. */
    void ReleaseSlot(DataSlot *slot) noexcept;

    /* Finds the slot for seq_no, or nullptr. Caller must hold slot_lock_. */
    DataSlot *FindSlotLocked(uint64_t seq_no) noexcept;

    /* Inserts slot in ascending seq_no order. Caller must hold slot_lock_. */
    void InsertSlotLocked(DataSlot *slot) noexcept;

    /* Lock-taking wrappers (tests / read-only consumers). */
    DataSlot *FindSlot(uint64_t seq_no) noexcept;
    DataSlot *InsertSlot(uint64_t seq_no) noexcept;
    DataSlot *HeadSlot() noexcept;

    /* Unlinks and releases the fully-consumed head slot; advances consume_seq_no_. */
    void RetireHead(DataSlot *slot) noexcept;

    /* Unlinks and releases an arbitrary slot without advancing consume_seq_no_ (failure cleanup). */
    void RemoveSlot(DataSlot *slot) noexcept;

    /* Releases every remaining slot (destructor path). */
    void ReleaseAllSlots() noexcept;

    friend class InlineRxDispatcher;
    friend class QueueRxDispatcher;

    /*
     * Reorder window bound (now runtime-configurable via UrmaSetting::UBS_RX_MAX_IN_FLIGHT, env
     * UBS_RX_MAX_IN_FLIGHT): a seq at or beyond consumed + bound is rejected. Keep the configured
     * value above the max ctrl messages per send_buf (cap / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT, default
     * 131072/1024 = 128), otherwise the rejection path drops WRITE_IMM events that no retry
     * path re-delivers and the send ring deadlocks.
     */
    static constexpr uint64_t INVALID_SEQ = UINT64_MAX;

private:
    int fd_ = -1;                             /* socket file descriptor */
    uint64_t identity_{0};                    /* 进程内唯一连接令牌 (等待表键的一部分) */
    std::atomic<uint64_t> consume_seq_no_{0}; /* next sequence number expected by consumer (ReadV) */
    uint64_t consume_offset_{0};              /* bytes already consumed from current slot (partial read) */

    /* In-flight slots ordered by ascending seq_no: head_ is next to consume, tail_ the newest. */
    DataSlot *head_{nullptr};
    DataSlot *tail_{nullptr};
    /*
     * Unlinked-but-not-yet-freed nodes (see RemoveSlot). A reader thread may still hold a raw
     * pointer handed out by HeadSlot()/FindSlot() before the unlink, so the node is quarantined
     * here and only returned to the pool in ReleaseAllSlots(), when the connection is gone.
     */
    std::vector<DataSlot *> zombie_slots_;
    /* Guards head_/tail_/DataSlot::next/zombie_slots_ and pool acquire/release; rx_state stays atomic. */
    pthread_spinlock_t slot_lock_{};

    BlockCache block_cache_;                          /* cache for zero-copy block management */
    std::unique_ptr<UrmaRxDispatcher> rx_dispatcher_; /* mode-selected RX event delivery strategy */
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_RX_OPS_H

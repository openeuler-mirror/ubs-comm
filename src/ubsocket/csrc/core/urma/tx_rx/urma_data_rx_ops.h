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
#include "fc/urma_fc_rx_credit_limiter.h"
#include "iobuf/ubsocket_iobuf.h"
#include "jetty/urma_jetty_pool_shared.h"
#include "urma_event_dispatch.h"
#include "urma_inter_buf_pool.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

class IntermediateBufPool;
class UrmaSharedJettyPool;

/*
 * Receive slot state machine for tracking per-message lifecycle:
 *   IDLE      --(WRITE_IN_BAND CQE arrives)--> DATA_READY  (inline data, ready to consume)
 *   IDLE      --(PRE_WRITE CQE arrives)------> READING     (RDMA READ issued)
 *   READING   --(RDMA READ CQE completes)----> DATA_READY  (data in blocks, ready to consume)
 *   READING   --(READ chain exceeds credit)--> PARKED      (batch committed, no credit to post the rest)
 *   PARKED    --(credit released)-----------> READING      (FcDrainParkedReads resumes the batches)
 *   DATA_READY--(consumer fully reads)-------> IDLE         (slot freed, seq_no advanced)
 *
 * PARKED keeps the slot/blocks/unposted WR chain, so seq order is untouched; the peer only
 * sees a delayed POST_WRITE.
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
};

class UrmaRxOps : public DataRxOps {
public:
    explicit UrmaRxOps(int fd, uint64_t sockGeneration);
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
     * Shared conn-buf "data reached" entry. The receiver context carries the buffered page the
     * payload landed in; the dispatcher defers the slot progression exactly like DataReached().
     */
    Result DataReachedPool(const SocketPtr &sock, ReceiverCRContext recv_ctx, uint64_t write_imm,
                           uint32_t actual_data_size) noexcept
    {
        return rx_dispatcher_->HandlePoolDataReached(*this, sock, recv_ctx, write_imm, actual_data_size);
    }

    Result ProcessDataReachedPool(const SocketPtr &sock, ReceiverCRContext recv_ctx, uint64_t write_imm,
                                  uint32_t actual_data_size, bool page_handoff) noexcept;

    /*
     * Poller-side page handoff for DIRECT / INLINE: acquire a fresh conn-buf page and repost it as
     * the jfr's recv WR, so the received page becomes owned by this connection and can be turned
     * into a Block for the zero-copy read path. Returns false (the received page stays the recv
     * page, copy fallback) when the arena is exhausted or the repost fails.
     */
    bool TryRepostPoolPage(ReceiverCRContext recv_ctx) noexcept;

    void DiscardPendingEvents() noexcept
    {
        rx_dispatcher_->DiscardPending(*this, SocketPtr{});
    }

    /* already_reposted: the poller already installed a fresh recv page, so the received page is
     * ours and must be freed instead of reposted. */
    void DiscardPoolRecv(ReceiverCRContext recv_ctx, bool already_reposted = false) noexcept;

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

    /*
     * Retry PARKED slots in seq order until credits run out or no PARKED slot remains.
     * Called on the connection's own execution thread only; the caller's SocketPtr pins
     * the whole slot list.
     */
    void FcDrainParkedReads(const SocketPtr &sock) noexcept;

    /*
     * A failed READ batch CQE never produces DataReadFinished: the chain for this seq must
     * be torn down explicitly to return its process-level batch credits and recycle the
     * slot, otherwise the credits leak for good and starve the other connections step by
     * step. Effective only when the slot is READING/PARKED (DATA_READY data is not dropped
     * for an error CQE).
     */
    void FcAbortRead(uint64_t seq_no) noexcept;

    /* Shared conn-buf wiring: mode and arena owner, set once when the socket is assembled. */
    void SetConnBuf(ConnBufMode mode, IntermediateBufPool *pool, UrmaSharedJettyPool *shared_pool) noexcept
    {
        conn_buf_mode_ = mode;
        conn_buf_pool_ = pool;
        shared_jetty_pool_ = shared_pool;
    }

private:
    friend class RingRxDataHandler;
    friend class SharedConnBufRxDataHandler;

    /*
     * Single read attempt: consumes whatever data is ready. EAGAIN means
     * nothing was consumed, so the blocking loop can retry after a wakeup.
     */
    ssize_t ReadVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags);

    void ReleaseSharedInlinePage(uint64_t write_imm) noexcept;
    void ReleaseSharedPage(uint64_t write_imm) noexcept;
    /* Return a conn-buf page (identified by its address) to the IntermediateBufPool. */
    void FreePoolPageByAddr(const void *page) noexcept;
    bool ResolveRecvCtrl(UrmaSocket *urma_sock, uint64_t buf_offset, const uint8_t *&base, size_t &capacity) noexcept;

    /* A built READ WR chain, held by DataSlot while a suffix is not posted yet (defined below). */
    struct BuildReadWrCtx;

    /*
     * Per-message receive state machine node. Nodes are recycled through the shared
     * UrmaDataSlotPool, so the slot footprint follows the in-flight window instead of a
     * fixed 256-entry inline array. Links and the head/tail cursors are guarded by slot_lock_;
     * rx_state stays atomic so the producer/consumer handoff remains lock-free.
     */
    struct DataSlot {
        DataSlot *next{nullptr};                                /* next slot in ascending seq_no order */
        uint64_t seq_no{INVALID_SEQ};                           /* message sequence number */
        uint64_t write_imm{0};                                  /* WRITE_IMM immediate data (opcode + buffer offset) */
        Block *data_block{nullptr};                             /* chain of received data blocks (PRE_WRITE path) */
        uint64_t start_read_time{0};                            /* timestamp when RDMA READ was issued (for timeout) */
        BuildReadWrCtx *wr_ctx{nullptr};                        /* READ chain not fully posted yet */
        std::atomic<LargeIoRxState> rx_state{URMA_RX_STS_IDLE}; /* current state in the state machine */
        std::atomic<bool> posting{false}; /* batch-resume mutual exclusion: one poster per slot at a time */
        /* Credits booked for the batch currently on the SQ (returned by that batch's CQE).
         * Atomic and claimed with exchange(0): the batch-tail CQE and the teardown/split path
         * may race, and only one of them may return a given batch's charge. */
        std::atomic<uint16_t> held{0};
        uint16_t next_post{0};               /* index of the first WR not yet posted */
        std::atomic<uint32_t> held_bytes{0}; /* exact SGE bytes charged for the held batch */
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
        /* Prefix sums of the per-WR SGE bytes (cum_bytes[k] = bytes of the first k WRs) so the
         * credit limiter charges a batch exactly. Only built when flow control is enabled. */
        std::vector<uint64_t> cum_bytes;
        /* Park KPI: last stall timestamp + total stalls of this chain. */
        uint64_t park_start_ns{0};
        uint32_t park_episodes{0};

        BuildReadWrCtx(UrmaIoBufferPool *alloca, UrmaSocket *sock, uint64_t ctx) noexcept
            : allocator(alloca),
              urma_sock(sock),
              user_ctx(ctx)
        {
            wrs.reserve(256U);
            src_sges.reserve(256U);
            dst_sges.reserve(256U);
            if (UrmaFcRxCreditLimiter::Instance().Enabled()) {
                cum_bytes.reserve(257U);
                cum_bytes.push_back(0);
            }
        }
    };

    /*
     * Sends a control response via URMA SEND_WITH_IMM (PostSendImm). Used for:
     *   POST_WRITE       — acknowledge large IO completion to sender
     *   WRITE_IN_BAND_ACK — acknowledge inline write data consumed
     * The ack is carried entirely by imm_data, no payload is written to the peer.
     * @param ack_seq sender-side message seq, stamped into the ack imm seq field for the
     *                sender to dedup against the slot in-flight flag + head.sequence_no.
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
    Result ParseComposeSlices(const SocketPtr &sock, const uint8_t *ctrl_base, size_t ctrl_capacity, uint64_t seq_no,
                              std::vector<ComposeParsedSlice> &parsed, size_t &total_logical) noexcept;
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
                      BuildReadWrCtx &ctx, const uint8_t *ctrl_base = nullptr) noexcept;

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
    Result ProcessDataReached(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm,
                              Block *prebuilt_block = nullptr) noexcept;

    /*
     * Maps a 23-bit on-wire sequence number into the 64-bit logical space anchored at
     * `consumed` (the next seq the consumer expects). Valid in-flight seqs are in
     * [consumed, consumed + UBS_RX_MAX_IN_FLIGHT) and the window is kept well below 2^22,
     * so the only wrap case is a wire value that falls just before `consumed` in the
     * current epoch but is actually an early message of the next epoch. A value that is
     * genuinely behind (stale/duplicate) or too far ahead is returned as-is and then
     * rejected by the existing stale/window checks. Defined inline below.
     */
    static uint64_t RecoverSeqNo(uint64_t wireSeq, uint64_t consumed) noexcept;

    /*
     * Real processing backend: validates READING -> sends POST_WRITE response -> sets
     * DATA_READY. Actors same as above.
     */
    Result ProcessDataReadFinished(const SocketPtr &sock, uint64_t seq_no) noexcept;

    /* Post the next READ WR batch (prefix from slot.next_post), truncated to the granted credits;
     * a sub-floor sliver is refused and the chain re-parks. Returns UBS_OK / UBS_LATER_SEQ /
     * UBS_ERROR; grantedOut reports the granted WR count (0 when parked). */
    Result FcTryPostReadChain(const SocketPtr &sock, DataSlot &slot, uint32_t *grantedOut = nullptr) noexcept;

    /* Marks the slot PARKED and registers its remaining credit demand (creditBudget WRs and
     * creditByteBudget SGE bytes) in the process-level wait table, so a wake reservation never
     * over-commits either dimension of the pool. */
    void FcParkReadSlot(DataSlot &slot, uint32_t creditBudget, uint64_t creditByteBudget = 0) noexcept
    {
        slot.rx_state.store(URMA_RX_STS_PARKED, std::memory_order_release);
        UrmaFcRxCreditLimiter::Instance().ParkSocket(fd_, sockGeneration_, creditBudget, creditByteBudget);
    }

    /* Returns the uncompleted batch's credits and frees the unposted WR chain (the single
     * entry point shared by slot recycle and teardown paths). */
    void FcReleaseSlotChargeAndCtx(DataSlot &slot) noexcept;

    /* Unregisters the wait entry once the slot list has no PARKED slot, so a failed-path
     * slot removal does not leave a stale waiter behind. */
    void FcUnparkIfNoParked() noexcept;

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
     * path re-delivers and the send ring deadlocks. It is also kept well below 2^22 so the
     * 23-bit on-wire sequence number expands unambiguously into the 64-bit logical sequence.
     */
    static constexpr uint64_t INVALID_SEQ = UINT64_MAX;

private:
    int fd_ = -1;                             /* socket file descriptor */
    uint64_t sockGeneration_{0};              /* fd generation token from UrmaSocket (wait-table key) */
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
    ConnBufMode conn_buf_mode_ = ConnBufMode::DEDICATED_CONN_BUF;
    IntermediateBufPool *conn_buf_pool_ = nullptr;
    UrmaSharedJettyPool *shared_jetty_pool_ = nullptr;
};

ALWAYS_INLINE void UrmaRxOps::DiscardPoolRecv(ReceiverCRContext recv_ctx, bool already_reposted) noexcept
{
    if (conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF || conn_buf_pool_ == nullptr || recv_ctx.with_buf.use_buf == 0) {
        return;
    }
    const auto buf_index = static_cast<uint32_t>(recv_ctx.with_buf.buf_index);
    if (already_reposted) {
        /* The poller installed a fresh recv page; this one is owned by us and must be released. */
        conn_buf_pool_->FreeBuf(buf_index);
        return;
    }
    const auto jfr_index = static_cast<uint32_t>(recv_ctx.with_buf.jfr_index);
    if (shared_jetty_pool_ == nullptr || !shared_jetty_pool_->RepostRecvPage(jfr_index, buf_index)) {
        conn_buf_pool_->FreeBuf(buf_index);
    }
}

ALWAYS_INLINE void UrmaRxOps::FreePoolPageByAddr(const void *page) noexcept
{
    if (UNLIKELY(conn_buf_pool_ == nullptr)) {
        return;
    }
    (void)conn_buf_pool_->FreeBufByAddr(page);
}

ALWAYS_INLINE uint64_t UrmaRxOps::RecoverSeqNo(uint64_t wireSeq, uint64_t consumed) noexcept
{
    uint64_t candidate = (consumed & ~(URMA_SEQ_WIRE_MOD - 1)) | (wireSeq & (URMA_SEQ_WIRE_MOD - 1));
    if (candidate < consumed && (consumed - candidate) > URMA_SEQ_WIRE_HALF) {
        candidate += URMA_SEQ_WIRE_MOD;
    }
    return candidate;
}

/* DIRECT carries its seq in the 15-bit imm.ubsocket.seq field (no UrmaMessageHead), so it is
 * expanded modulo 2^15 instead of the 23-bit wire width. Unambiguous only while the in-flight
 * window stays below 2^14; UBS_RX_MAX_IN_FLIGHT (default 1024) satisfies this by default. */
ALWAYS_INLINE uint64_t RecoverDirectSeqNo(uint64_t wireSeq, uint64_t consumed) noexcept
{
    constexpr uint64_t DIRECT_SEQ_MOD = (1ULL << 15);
    constexpr uint64_t DIRECT_SEQ_HALF = DIRECT_SEQ_MOD / 2;
    uint64_t candidate = (consumed & ~(DIRECT_SEQ_MOD - 1)) | (wireSeq & (DIRECT_SEQ_MOD - 1));
    if (candidate < consumed && (consumed - candidate) > DIRECT_SEQ_HALF) {
        candidate += DIRECT_SEQ_MOD;
    }
    return candidate;
}

ALWAYS_INLINE Result UrmaRxOps::ParseComposeSlices(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no,
                                                   uint64_t offset, std::vector<ComposeParsedSlice> &parsed,
                                                   size_t &total_logical) noexcept
{
    if (UNLIKELY(urma_sock == nullptr || offset > urma_sock->conn_buf_size_)) {
        return UBS_ERROR;
    }
    const auto *base = reinterpret_cast<const uint8_t *>(urma_sock->recv_buf_addr_) + offset;
    return ParseComposeSlices(sock, base, urma_sock->conn_buf_size_ - offset, seq_no, parsed, total_logical);
}

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_RX_OPS_H

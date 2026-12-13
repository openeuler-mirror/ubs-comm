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
#include "urma_data_rx_ops.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "jetty/urma_jetty_pool_shared.h"
#include "urma_inter_buf_pool.h"

#include "fc/urma_fc_rx_credit_limiter.h"
#include "tx_rx/urma_data_rx_inflight.h"
#include "urma_backend.h"
#include "urma_setting.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

/* ERR/WARN helper when the call site only has fd_ (no SocketPtr): look up Socket for LogInfo. */
const char *RxLogInfoByFd(int fd) noexcept
{
    SocketPtr sock = ArraySet<Socket>::GetInstance().GetItem(fd);
    if (sock != nullptr) {
        return sock->LogInfo();
    }
    static thread_local char fallback[48];
    (void)snprintf(fallback, sizeof(fallback), "local_fd=%d", fd);
    return fallback;
}

/* RAII guard for the per-connection slot-list spinlock. */
class SpinGuard {
public:
    explicit SpinGuard(pthread_spinlock_t *lock) : lock_(lock)
    {
        (void)pthread_spin_lock(lock_);
    }
    ~SpinGuard()
    {
        (void)pthread_spin_unlock(lock_);
    }
    SpinGuard(const SpinGuard &) = delete;
    SpinGuard &operator=(const SpinGuard &) = delete;

private:
    pthread_spinlock_t *lock_;
};

/* ---- PRE_WRITE_COMPOSE parsing / materialization helpers ---- */

/* Walks the slice chain (first type in head.first_slice_type, then each slice's next).
 * msg_size is the control message size carried by the head; parsing is bounded by it (not by the
 * whole recv ring) and the accumulated logical payload is capped by the protocol maximum. */
bool ParseComposeChain(const uint8_t *base, uint32_t buf_size, uint64_t recv_offset, uint32_t msg_size,
                       uint32_t slice_count, std::vector<ComposeParsedSlice> &slices, size_t &total_logical) noexcept
{
    if (UNLIKELY(slice_count == 0 || slice_count > 1024 || msg_size < sizeof(UrmaMessageHead) ||
                 recv_offset + msg_size > buf_size)) {
        return false;
    }
    const auto *end = base + recv_offset + msg_size;
    const auto *head = reinterpret_cast<const UrmaMessageHead *>(base + recv_offset);
    const uint8_t *p = base + recv_offset + sizeof(UrmaMessageHead);
    uint8_t type = static_cast<uint8_t>(head->first_slice_type);

    total_logical = 0;
    slices.clear();
    slices.reserve(slice_count);
    for (uint32_t i = 0; i < slice_count; ++i) {
        ComposeParsedSlice slice{};
        if (type == COMPOSE_SLICE_DATA) {
            if (UNLIKELY(p + sizeof(ComposeDataSlice) > end)) {
                return false;
            }
            ComposeDataSlice hdr{};
            std::memcpy(&hdr, p, sizeof(ComposeDataSlice));
            const uint32_t size = hdr.size;
            if (UNLIKELY(p + sizeof(ComposeDataSlice) + size > end)) {
                return false;
            }
            if (UNLIKELY(static_cast<size_t>(size) > URMA_COMPOSE_MAX_LOGICAL_BYTES - total_logical)) {
                return false;
            }
            slice.type = type;
            slice.size = size;
            slice.logical_offset = total_logical;
            slice.inline_data = p + sizeof(ComposeDataSlice);
            p += sizeof(ComposeDataSlice) + size;
            total_logical += size;
            type = static_cast<uint8_t>(hdr.next_slice_type);
        } else if (type == COMPOSE_SLICE_PTR) {
            if (UNLIKELY(p + sizeof(ComposePtrSlice) > end)) {
                return false;
            }
            ComposePtrSlice desc{};
            std::memcpy(&desc, p, sizeof(desc));
            if (UNLIKELY(static_cast<size_t>(desc.size) > URMA_COMPOSE_MAX_LOGICAL_BYTES - total_logical)) {
                return false;
            }
            slice.type = type;
            slice.size = desc.size;
            slice.logical_offset = total_logical;
            slice.addr = desc.addr;
            p += sizeof(desc);
            total_logical += desc.size;
            type = static_cast<uint8_t>(desc.next_slice_type);
        } else {
            return false;
        }
        slices.push_back(slice);
    }
    return true;
}

/* Copies src into the block chain at an absolute logical offset (used for inline small data). */
bool CopyIntoBlockChain(Block *head, size_t offset, const void *src, size_t len) noexcept
{
    if (len == 0) {
        return true;
    }
    auto *block = head;
    size_t skip = offset;
    while (block != nullptr && skip >= block->cap) {
        skip -= block->cap;
        block = block->GetNext();
    }
    const auto *s = static_cast<const uint8_t *>(src);
    size_t copied = 0;
    while (block != nullptr && copied < len) {
        const size_t n = std::min(static_cast<size_t>(block->cap) - skip, len - copied);
        std::memcpy(block->data + skip, s + copied, n);
        copied += n;
        skip = 0;
        if (copied < len) {
            block = block->GetNext();
        }
    }
    return copied == len;
}

/* Overlay a valid Block on a received conn-buf page. INLINE pads the 24-byte UrmaMessageHead by
 * 8 bytes, so the wire payload starts at sizeof(Block) and the whole page becomes a zero-copy
 * Block without moving the payload. */
Block *BuildPoolBlock(uint8_t *page, uint32_t length, uint32_t pageSize) noexcept
{
    const uint32_t cap = std::min(length, pageSize - static_cast<uint32_t>(sizeof(Block)));
    return new (page) Block(reinterpret_cast<char *>(page) + sizeof(Block), cap);
}

static_assert(URMA_INLINE_MESSAGE_CTRL_COST == sizeof(Block), "inline payload offset must equal sizeof(Block)");
} // namespace

UrmaRxOps::UrmaRxOps(int fd, uint64_t sockGeneration)
    : fd_(fd),
      sockGeneration_(sockGeneration),
      rx_dispatcher_(CreateUrmaRxDispatcher())
{
    (void)pthread_spin_init(&slot_lock_, PTHREAD_PROCESS_PRIVATE);
}

UrmaRxOps::~UrmaRxOps()
{
    ReleaseAllSlots();
    block_cache_.Flush();
    (void)pthread_spin_destroy(&slot_lock_);
}

UrmaRxOps::DataSlot *UrmaRxOps::AcquireSlot(uint64_t seq_no) noexcept
{
    auto *mem = UrmaDataSlotPool::Instance().Allocate();
    if (UNLIKELY(mem == nullptr)) {
        UBS_SLOG_ERR("Rx slot allocation failed for this sequence so the message is dropped without ack and receive "
                     "stalls on this connection; check memory pressure and slot pool sizing. ( "
                     << "seq=" << seq_no << ", " << RxLogInfoByFd(fd_) << " )");
        return nullptr;
    }

    auto *slot = new (mem) DataSlot();
    slot->seq_no = seq_no;
    return slot;
}

void UrmaRxOps::FcReleaseSlotChargeAndCtx(DataSlot &slot) noexcept
{
    /* Fast path: no charge booked (small in-band message) skips both RMWs. Plain loads suffice
     * because only retired slots get here and a racing batch-tail CQE claims with exchange(0). */
    if (slot.held.load(std::memory_order_relaxed) != 0 || slot.held_bytes.load(std::memory_order_relaxed) != 0) {
        const uint32_t held = slot.held.exchange(0, std::memory_order_acq_rel);
        const uint32_t heldBytes = slot.held_bytes.exchange(0, std::memory_order_acq_rel);
        /* COMPOSE chains carry a held marker but no charge (gated off at post time), so teardown
         * must not return RX credit for them. */
        if ((held > 0 || heldBytes > 0) && WriteImmData{slot.write_imm}.ubsocket.opcode != PRE_WRITE_COMPOSE) {
            UrmaFcRxCreditLimiter::Instance().ReleaseCredit(held, heldBytes);
        }
    }
    delete slot.wr_ctx;
    slot.wr_ctx = nullptr;
}

void UrmaRxOps::ReleaseSlot(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
    FcReleaseSlotChargeAndCtx(*slot);
    slot->~DataSlot();
    UrmaDataSlotPool::Instance().Free(slot);
}

UrmaRxOps::DataSlot *UrmaRxOps::FindSlotLocked(uint64_t seq_no) noexcept
{
    for (auto *slot = head_; slot != nullptr && slot->seq_no <= seq_no; slot = slot->next) {
        if (slot->seq_no == seq_no) {
            return slot;
        }
    }
    return nullptr;
}

void UrmaRxOps::InsertSlotLocked(DataSlot *slot) noexcept
{
    if (head_ == nullptr) {
        head_ = tail_ = slot;
        return;
    }
    if (slot->seq_no > tail_->seq_no) {
        tail_->next = slot;
        tail_ = slot;
        return;
    }

    DataSlot *prev = nullptr;
    DataSlot *curr = head_;
    while (curr != nullptr && curr->seq_no < slot->seq_no) {
        prev = curr;
        curr = curr->next;
    }
    slot->next = curr;
    if (prev == nullptr) {
        head_ = slot;
    } else {
        prev->next = slot;
    }
}

UrmaRxOps::DataSlot *UrmaRxOps::FindSlot(uint64_t seq_no) noexcept
{
    SpinGuard guard(&slot_lock_);
    return FindSlotLocked(seq_no);
}

UrmaRxOps::DataSlot *UrmaRxOps::InsertSlot(uint64_t seq_no) noexcept
{
    auto *slot = AcquireSlot(seq_no);
    if (UNLIKELY(slot == nullptr)) {
        return nullptr;
    }

    SpinGuard guard(&slot_lock_);
    auto *existing = FindSlotLocked(seq_no);
    if (existing != nullptr) {
        ReleaseSlot(slot);
        return existing;
    }
    InsertSlotLocked(slot);
    return slot;
}

UrmaRxOps::DataSlot *UrmaRxOps::HeadSlot() noexcept
{
    SpinGuard guard(&slot_lock_);
    return head_;
}

bool UrmaRxOps::ResolveRecvCtrl(UrmaSocket *urma_sock, uint64_t buf_offset, const uint8_t *&base,
                                size_t &capacity) noexcept
{
    if (conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF) {
        if (UNLIKELY(conn_buf_pool_ == nullptr)) {
            return false;
        }
        base = static_cast<const uint8_t *>(conn_buf_pool_->ResolveBuf(static_cast<uint32_t>(buf_offset)));
        capacity = conn_buf_pool_->GetPageSize();
        return base != nullptr;
    }
    if (UNLIKELY(urma_sock == nullptr)) {
        return false;
    }
    const uint64_t offset = buf_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (UNLIKELY(offset + sizeof(UrmaMessageHead) > urma_sock->conn_buf_size_)) {
        return false;
    }
    base = reinterpret_cast<const uint8_t *>(urma_sock->recv_buf_addr_) + offset;
    capacity = urma_sock->conn_buf_size_ - offset;
    return true;
}

Result UrmaRxOps::ProcessDataReachedPool(const SocketPtr &sock, ReceiverCRContext recv_ctx, uint64_t write_imm,
                                         bool page_handoff) noexcept
{
    if (UNLIKELY(conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF || conn_buf_pool_ == nullptr ||
                 recv_ctx.with_buf.use_buf == 0)) {
        return UBS_ERROR;
    }
    const uint32_t buf_index = static_cast<uint32_t>(recv_ctx.with_buf.buf_index);
    auto *page = static_cast<uint8_t *>(conn_buf_pool_->ResolveBuf(buf_index));
    if (UNLIKELY(page == nullptr)) {
        UBS_VLOG_ERR("socket(%d) shared recv page(%u) is not allocated", sock->Fd(), static_cast<unsigned>(buf_index));
        if (page_handoff) {
            /* The poller already reposted a fresh page, so this one must be returned instead of reposted. */
            conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
        }
        return UBS_ERROR;
    }
    const uint32_t jfr_index = static_cast<uint32_t>(recv_ctx.with_buf.jfr_index);
    const uint32_t page_size = conn_buf_pool_->GetPageSize();

    const auto *head = reinterpret_cast<const UrmaMessageHead *>(page);
    /* Capture every wire field BEFORE overlaying the Block: BuildPoolBlock overwrites [0, sizeof(Block)),
     * which covers the 24-byte UrmaMessageHead. */
    const uint32_t opcode = static_cast<uint32_t>(head->opcode);
    const uint64_t wire_seq = head->sequence_no;
    const uint32_t data_offset = static_cast<uint32_t>(head->data_offset);
    const uint32_t data_count = static_cast<uint32_t>(head->data_count);
    Block *prebuilt = nullptr;
    if (UNLIKELY(page_handoff)) {
        if (opcode != WRITE_IN_BAND) {
            /* Defensive: the poller only hands off INLINE pages. Return the page rather than
             * leaking it and let the message fail (the control page was not processed). */
            UBS_VLOG_ERR("socket(%d) unexpected pool handoff for opcode(%u)", sock->Fd(), opcode);
            conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
            return UBS_ERROR;
        }
        prebuilt = BuildPoolBlock(page, data_count, page_size);
    }
    /*
     * Keep the sender's wire buffer id in buffer_offset: it is what the POST_WRITE/WRITE_IN_BAND_ACK
     * must echo. The receive page/jfr are local-only bookkeeping, stored in the unused fd/seq
     * fields of this slot's copy (the ACK uses buffer_offset + the explicit seq argument).
     */
    WriteImmData imm{opcode, data_offset};
    imm.ubsocket.fd = buf_index;
    imm.ubsocket.seq = jfr_index;
    return ProcessDataReached(sock, wire_seq, imm.data, prebuilt);
}

bool UrmaRxOps::TryRepostPoolPage(ReceiverCRContext recv_ctx) noexcept
{
    if (UNLIKELY(conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF || conn_buf_pool_ == nullptr ||
                 shared_jetty_pool_ == nullptr || recv_ctx.with_buf.use_buf == 0)) {
        return false;
    }
    uint32_t new_index = 0;
    void *new_page = nullptr;
    if (UNLIKELY(!conn_buf_pool_->AllocateBuf(BufDirection::RECV, new_index, new_page))) {
        return false;
    }
    if (UNLIKELY(!shared_jetty_pool_->RepostRecvPage(static_cast<uint32_t>(recv_ctx.with_buf.jfr_index), new_index))) {
        conn_buf_pool_->FreeBuf(BufDirection::RECV, new_index);
        return false;
    }
    return true;
}

void UrmaRxOps::DiscardPoolRecv(ReceiverCRContext recv_ctx, bool already_reposted) noexcept
{
    if (conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF || conn_buf_pool_ == nullptr || recv_ctx.with_buf.use_buf == 0) {
        return;
    }
    const auto buf_index = static_cast<uint32_t>(recv_ctx.with_buf.buf_index);
    if (already_reposted) {
        /* The poller installed a fresh recv page; this one is owned by us and must be released. */
        conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
        return;
    }
    const auto jfr_index = static_cast<uint32_t>(recv_ctx.with_buf.jfr_index);
    if (shared_jetty_pool_ == nullptr || !shared_jetty_pool_->RepostRecvPage(jfr_index, buf_index)) {
        conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
    }
}

void UrmaRxOps::FreePoolPageByAddr(const void *page) noexcept
{
    if (UNLIKELY(conn_buf_pool_ == nullptr || page == nullptr)) {
        return;
    }
    (void)conn_buf_pool_->FreeBufByAddr(BufDirection::RECV, page);
}

void UrmaRxOps::ReleaseSharedPage(uint64_t write_imm) noexcept
{
    if (conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF || conn_buf_pool_ == nullptr) {
        return;
    }
    WriteImmData imm{write_imm};
    /* fd/seq hold the receive page/jfr bookkeeping; buffer_offset is the sender's wire id. */
    const auto buf_index = static_cast<uint32_t>(imm.ubsocket.fd);
    const auto jfr_index = static_cast<uint32_t>(imm.ubsocket.seq);
    if (shared_jetty_pool_ == nullptr || !shared_jetty_pool_->RepostRecvPage(jfr_index, buf_index)) {
        conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
    }
}

void UrmaRxOps::ReleaseSharedInlinePage(uint64_t write_imm) noexcept
{
    if (conn_buf_mode_ != ConnBufMode::SHARED_CONN_BUF) {
        return;
    }
    WriteImmData imm{write_imm};
    /* PRE_WRITE pages are released by the READ path; POOL_DATA_BLOCK pages were handed to the
     * upper layer as a Block (released via ubsocket_iobuf_deallocate), so never repost them. */
    if (imm.ubsocket.opcode == PRE_WRITE || imm.ubsocket.opcode == PRE_WRITE_COMPOSE ||
        imm.ubsocket.opcode == POOL_DATA_BLOCK) {
        return;
    }
    ReleaseSharedPage(write_imm);
}

void UrmaRxOps::RetireHead(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
    ReleaseBlockInSlot(*slot);

    uint64_t retired_seq = slot->seq_no;
    uint64_t retired_imm = slot->write_imm;
    {
        SpinGuard guard(&slot_lock_);
        if (UNLIKELY(head_ != slot)) {
            UBS_SLOG_ERR("RetireHead was invoked on a non-head slot so the consume chain is left inconsistent and this "
                         "slot is not released; check for concurrent retire or slot list corruption. ( "
                         << "retired_seq=" << retired_seq << ", " << RxLogInfoByFd(fd_) << " )");
            return;
        }
        head_ = slot->next;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        consume_seq_no_.store(retired_seq + 1, std::memory_order_release);
        consume_offset_ = 0;
    }
    ReleaseSharedInlinePage(retired_imm);
    ReleaseSlot(slot);
}

void UrmaRxOps::RemoveSlot(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
    ReleaseBlockInSlot(*slot);

    bool unlinked = false;
    {
        SpinGuard guard(&slot_lock_);
        DataSlot *prev = nullptr;
        for (auto *curr = head_; curr != nullptr; prev = curr, curr = curr->next) {
            if (curr != slot) {
                continue;
            }
            if (prev == nullptr) {
                head_ = curr->next;
            } else {
                prev->next = curr->next;
            }
            if (tail_ == curr) {
                tail_ = prev;
            }
            curr->next = nullptr;
            unlinked = true;
            break;
        }
        /*
         * Quarantine rather than free: a reader thread may still hold the raw pointer it got
         * from HeadSlot()/FindSlot() just before this unlink. The node is only returned to the
         * pool in ReleaseAllSlots(), once the connection (and every reader) is done.
         * Only truly unlinked nodes join the zombie queue, so a node is never handed back to the pool twice.
         */
        if (unlinked) {
            zombie_slots_.push_back(slot);
        }
    }

    /* Failure-path teardown fallback: the slot may still hold SQ batch credits and an unposted WR chain. */
    if (unlinked) {
        FcReleaseSlotChargeAndCtx(*slot);
        /* The removed slot may have been the only PARKED one: unregister the wait entry on the way,
         * avoiding a pointless notify on every release. */
        FcUnparkIfNoParked();
    }
}

void UrmaRxOps::ReleaseAllSlots() noexcept
{
    /*
     * A connection parked at teardown has been waiting too: unregister the wait entry first -
     * the returned credits may unlock other connections. Skipped when flow control is off:
     * there is never a wait entry, and UnparkSocket would take the process-level limiter mutex
     * on every teardown for nothing.
     */
    if (UrmaFcRxCreditLimiter::Instance().Enabled()) {
        UrmaFcRxCreditLimiter::Instance().UnparkSocket(fd_, sockGeneration_);
    }

    DataSlot *slot = nullptr;
    std::vector<DataSlot *> zombies;
    {
        SpinGuard guard(&slot_lock_);
        slot = head_;
        head_ = nullptr;
        tail_ = nullptr;
        zombies.swap(zombie_slots_);
    }

    while (slot != nullptr) {
        DataSlot *next = slot->next;
        ReleaseSharedInlinePage(slot->write_imm);
        ReleaseBlockInSlot(*slot);
        /* Teardown fallback: return the in-flight batch credits and free the unposted WR chain. */
        ReleaseSlot(slot);
        slot = next;
    }

    for (auto *zombie : zombies) {
        ReleaseSharedInlinePage(zombie->write_imm);
        ReleaseSlot(zombie);
    }
}

Result UrmaRxOps::FcTryPostReadChain(const SocketPtr &sock, DataSlot &slot, uint32_t *grantedOut,
                                     bool chargeCredit) noexcept
{
    if (grantedOut != nullptr) {
        *grantedOut = 0;
    }
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    BuildReadWrCtx *ctx = slot.wr_ctx;
    if (UNLIKELY(ctx == nullptr)) {
        UBS_SLOG_ERR("Resuming the read chain found no work-request context so posting cannot continue and the call "
                     "returns UBS_ERROR; check whether a prior batch failure already tore down wr_ctx. ( "
                     << "seq=" << slot.seq_no << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }

    const uint32_t total = static_cast<uint32_t>(ctx->wrs.size());
    if (UNLIKELY(total == 0 || total > UINT16_MAX || slot.next_post > total)) {
        UBS_SLOG_ERR("The read-chain metadata is invalid so the slot is reset to idle, buffers are released, and the "
                     "call returns UBS_ERROR; check wr_ctx sizing and next_post bookkeeping. ( "
                     << "seq=" << slot.seq_no << ", total=" << total << ", next_post=" << slot.next_post << ", "
                     << urma_sock->LogInfo() << " )");
        slot.rx_state.store(URMA_RX_STS_IDLE, std::memory_order_release);
        ReleaseBlockInSlot(slot);
        delete slot.wr_ctx;
        slot.wr_ctx = nullptr;
        return UBS_ERROR;
    }
    if (slot.next_post == total) {
        /* The whole chain is committed, only waiting for the final batch CQE. */
        return UBS_LATER_SEQ;
    }

    /* Only one executor may resume the batch at a time per slot (poller batch tail vs read-thread drain). */
    bool expected = false;
    if (!slot.posting.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return UBS_LATER_SEQ;
    }

    const uint32_t remaining = total - slot.next_post;
    /* cum_bytes is only materialized when flow control is enabled. */
    const uint64_t *cumBytes = ctx->cum_bytes.empty() ? nullptr : ctx->cum_bytes.data();
    const uint64_t sliceBytes = (cumBytes != nullptr) ? (cumBytes[total] - cumBytes[slot.next_post]) : 0ULL;
    UrmaFcRxCreditLimiter::Grant grant{};
    if (chargeCredit) {
        /* Smallest grant worth posting: anything less is returned and the chain re-parks, so a nearly
         * spent budget cannot fragment it into one-CQE-per-WR batches. */
        const uint32_t floor = UrmaFcRxCreditLimiter::Instance().BatchFloor(remaining, sliceBytes);
        /* A parked chain also resumes on a partial grant: a quarter of what is left (at least one WR).
         * That keeps a nearly spent pool from stranding the chain, while the bound keeps the per-wake
         * progress from degenerating into one WR at a time. */
        const bool resumingParkedSlot = slot.rx_state.load(std::memory_order_acquire) == URMA_RX_STS_PARKED;
        uint32_t wantMin = std::min(remaining, floor);
        if (resumingParkedSlot) {
            wantMin = std::max(1U, remaining / 4U);
        }
        /* Shard cache first (whole chain only, always >= wantMin); a decline flushes it. */
        grant = UrmaFcRxCreditLimiter::Instance().ShardAdmit(remaining, sliceBytes);
        if (grant.wrs == 0) {
            grant = UrmaFcRxCreditLimiter::Instance().AcquireCreditForWaiter(fd_, sockGeneration_, slot.next_post,
                                                                             remaining, remaining, cumBytes);
        }
        if (grant.wrs == 0 || grant.wrs < wantMin) {
            if (grant.wrs != 0) {
                UrmaFcRxCreditLimiter::Instance().ReleaseCredit(grant.wrs, grant.bytes);
            }
            /*
             * Register the wait entry before retrying: a release may happen between AcquireCredit and
             * ParkSocket, so parking first guarantees no missed wake-up. If the retry still yields 0
             * the slot stays PARKED, driven by this thread's next HandleCqe batch-tail
             * DrainOwnThread. On success the entry is not unregistered here either: the wait
             * table is a connection-level hint and other slots may still be PARKED; it is
             * unregistered uniformly by FcDrainParkedReads once its scan finds no PARKED slot.
             */
            /* Park stat: count fresh stalls only; the WR context brackets the park window. Runs
             * only while UBS_FC_STAT_ENABLE is on (zero cost otherwise). */
            if (UrmaFcRxCreditLimiter::Instance().StatEnabled() && !resumingParkedSlot && slot.wr_ctx != nullptr) {
                auto &limiter = UrmaFcRxCreditLimiter::Instance();
                limiter.ReportSlotParked(slot.wr_ctx->park_episodes++ != 0);
                slot.wr_ctx->park_start_ns = ubsocket_get_timeNs();
            }
            FcParkReadSlot(slot, remaining, sliceBytes);
            grant = UrmaFcRxCreditLimiter::Instance().AcquireCreditForWaiter(fd_, sockGeneration_, slot.next_post,
                                                                             remaining, remaining, cumBytes);
            if (grant.wrs == 0 || (!grant.fromReservation && grant.wrs < wantMin)) {
                if (grant.wrs != 0) {
                    UrmaFcRxCreditLimiter::Instance().ReleaseCredit(grant.wrs, grant.bytes);
                }
                slot.posting.store(false, std::memory_order_release);
                return UBS_LATER_SEQ;
            }
        }
    } else {
        /* Ungated chain (COMPOSE): charge nothing and submit the whole remaining suffix as one batch.
         * The batch-tail CQE completes it; release paths keyed on PRE_WRITE_COMPOSE return no credit. */
        grant.wrs = remaining;
    }

    if (grantedOut != nullptr) {
        *grantedOut = grant.wrs;
    }
    const uint32_t batch_end = static_cast<uint32_t>(slot.next_post) + grant.wrs;
    auto &batch_tail = ctx->wrs[batch_end - 1];
    /* The batch tail WR completes itself: its CQE returns the batch credits and drives the following batches. */
    batch_tail.user_ctx = ctx->user_ctx;
    batch_tail.flag.bs.complete_enable = 1;
    urma_jfs_wr_t *cut = batch_tail.next;
    batch_tail.next = nullptr;

    if (ubsocket_prof_enabled != 0 && slot.next_post == 0) {
        slot.start_read_time = ubsocket_get_timeNs();
    }

    for (const auto *wr = &ctx->wrs[slot.next_post]; wr != nullptr; wr = wr->next) {
        const auto &src = *wr->rw.src.sge;
        if (UNLIKELY(src.user_tseg->token_id == 0)) {
            UBS_SLOG_ERR("A READ work request uses remote source token_id 0 so the segment may be unregistered and the "
                         "post may fail at the URMA layer; verify remote user token registration and addressing. ( "
                         << "token_id=0, seq=" << slot.seq_no << ", addr=0x" << std::hex << src.addr << std::dec
                         << ", len=" << src.len << ", user_ctx=0x" << std::hex << wr->user_ctx
                         << ", batch_tail_user_ctx=0x" << batch_tail.user_ctx << std::dec << ", "
                         << urma_sock->LogInfo() << " )");
        }
    }

    urma_jfs_wr_t *bad_wr = nullptr;
    auto ret = urma_sock->jetty_->PostSendWr(&ctx->wrs[slot.next_post], &bad_wr);
    batch_tail.next = cut;
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        UBS_SLOG_ERR("Posting a read batch to the jetty failed so flow-control credits are released, the slot is torn "
                     "down, and the call returns UBS_ERROR; check jetty depth, link health, and URMA return codes. ( "
                     << "seq=" << slot.seq_no << ", ret=" << ret << ", " << urma_sock->LogInfo() << " )");
        if (chargeCredit) {
            UrmaFcRxCreditLimiter::Instance().ReleaseCredit(grant.wrs, grant.bytes);
        }
        slot.rx_state.store(URMA_RX_STS_IDLE, std::memory_order_release);
        ReleaseBlockInSlot(slot);
        delete slot.wr_ctx;
        slot.wr_ctx = nullptr;
        slot.posting.store(false, std::memory_order_release);
        return UBS_ERROR;
    }
    UrmaRxReadingInflight::Increase();

    const bool wasParked = slot.rx_state.load(std::memory_order_relaxed) == URMA_RX_STS_PARKED;
    {
        /* Publish held/held_bytes/next_post only after a successful post: the CQE returns the
         * batch charge based on (READING, held>0). */
        SpinGuard guard(&slot_lock_);
        slot.held.store(static_cast<uint16_t>(grant.wrs), std::memory_order_relaxed);
        slot.held_bytes.store(static_cast<uint32_t>(grant.bytes), std::memory_order_relaxed);
        slot.next_post = static_cast<uint16_t>(batch_end);
        slot.rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    }
    /* Park window closed: fold the stall length into the KPI before releasing `posting`
     * (keeps the read of park_start_ns inside the window where the context cannot be freed
     * by a racing error CQE) and before the final-batch path frees the context. A zero
     * timestamp means the stall was stamped while the stat switch was off - nothing to fold. */
    if (UrmaFcRxCreditLimiter::Instance().StatEnabled() && wasParked && slot.wr_ctx != nullptr &&
        slot.wr_ctx->park_start_ns != 0) {
        UrmaFcRxCreditLimiter::Instance().ReportSlotResumed(ubsocket_get_timeNs() - slot.wr_ctx->park_start_ns);
    }
    slot.posting.store(false, std::memory_order_release);

    if (batch_end == total) {
        /* Final batch committed, the WR context is no longer needed (the driver consumed the WR/SGE after the post). */
        delete slot.wr_ctx;
        slot.wr_ctx = nullptr;
        return UBS_OK;
    }
    return UBS_LATER_SEQ;
}

void UrmaRxOps::FcDrainParkedReads(const SocketPtr &sock) noexcept
{
    /* Return immediately when disabled or nobody waits process-wide: there can be no PARKED
     * slot on this connection to resume and no wait mark to clear (the unregister and the
     * ClearWakePending below are both no-ops), so skip the lock and the slot scan entirely. */
    if (!UrmaFcRxCreditLimiter::Instance().Enabled() || !UrmaFcRxCreditLimiter::Instance().HasWaiters()) {
        return;
    }
    UrmaFcRxCreditLimiter::Instance().ClearWakePending(fd_, sockGeneration_);

    for (;;) {
        DataSlot *slot = nullptr;
        {
            SpinGuard guard(&slot_lock_);
            for (auto *curr = head_; curr != nullptr; curr = curr->next) {
                if (curr->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_PARKED) {
                    slot = curr;
                    break;
                }
            }
        }
        if (slot == nullptr) {
            /* No PARKED slot: unregister the wait entry, avoiding pointless wake-ups. */
            UrmaFcRxCreditLimiter::Instance().UnparkSocket(fd_, sockGeneration_);
            return;
        }

        const bool chargeRxCredit = WriteImmData{slot->write_imm}.ubsocket.opcode != PRE_WRITE_COMPOSE;
        auto res = FcTryPostReadChain(sock, *slot, nullptr, chargeRxCredit);
        if (UNLIKELY(res == UBS_ERROR)) {
            auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
            UBS_SLOG_ERR("Draining a parked read slot failed so the slot is removed and the drain loop continues with "
                         "the next parked entry; check read-chain state and prior post failures. ( "
                         << "seq=" << slot->seq_no << ", " << urma_sock->LogInfo() << " )");
            RemoveSlot(slot);
            continue;
        }
        if (res != UBS_OK) {
            /* Still no credits (PARKED) or one batch posted with a suffix left (READING): stay
             * parked / wait for the next wake-up. */
            return;
        }
    }
}

void UrmaRxOps::FcUnparkIfNoParked() noexcept
{
    if (!UrmaFcRxCreditLimiter::Instance().Enabled() || !UrmaFcRxCreditLimiter::Instance().HasWaiters()) {
        return;
    }
    {
        SpinGuard guard(&slot_lock_);
        for (auto *curr = head_; curr != nullptr; curr = curr->next) {
            if (curr->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_PARKED) {
                return;
            }
        }
    }
    UrmaFcRxCreditLimiter::Instance().UnparkSocket(fd_, sockGeneration_);
}

void UrmaRxOps::FcAbortRead(uint64_t seq_no) noexcept
{
    const uint64_t expand_anchor = consume_seq_no_.load(std::memory_order_acquire);
    seq_no = RecoverSeqNo(seq_no, expand_anchor);

    DataSlot *slot = nullptr;
    {
        SpinGuard guard(&slot_lock_);
        for (auto *curr = head_; curr != nullptr; curr = curr->next) {
            if (curr->seq_no != seq_no) {
                continue;
            }
            const auto state = curr->rx_state.load(std::memory_order_acquire);
            if (state == URMA_RX_STS_READING || state == URMA_RX_STS_PARKED) {
                slot = curr;
            }
            break;
        }
    }
    if (slot == nullptr) {
        return;
    }
    UBS_SLOG_WARN("An error completion aborted the in-flight read chain for this sequence so the slot is removed and "
                  "no further batches run; check the URMA error CQE that triggered the abort. ( "
                  << "seq=" << seq_no << ", " << RxLogInfoByFd(fd_) << " )");
    RemoveSlot(slot);
}

Result UrmaRxOps::ProcessDataReached(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm,
                                     Block *prebuilt_block) noexcept
{
    const auto dropReceivedPage = [&]() noexcept {
        if (prebuilt_block != nullptr) {
            /* The poller already reposted a fresh page, so this page is ours to release. */
            FreePoolPageByAddr(prebuilt_block);
            prebuilt_block = nullptr;
        } else {
            /* No handoff: the page was consumed from the jfr, repost it so the prefill depth holds. */
            ReleaseSharedPage(write_imm);
        }
    };

    uint64_t consumed = consume_seq_no_.load(std::memory_order_acquire);
    seq_no = RecoverSeqNo(seq_no, consumed);
    if (seq_no < consumed) {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        UBS_SLOG_WARN("Data arrived for a sequence already past the consume cursor so this delivery is treated as stale "
                      "and ignored with UBS_LATER_SEQ; check for duplicate imm notifications or reordering. ( "
                      << "seq=" << seq_no << ", consumed=" << consumed << ", " << urma_sock->LogInfo() << " )");
        /* Already consumed: stale/duplicate delivery, ignore (mirrors the old slot-reuse path).
         * Shared conn-buf: the page was consumed from the jfr, repost it so the prefill depth holds. */
        dropReceivedPage();
        return UBS_LATER_SEQ;
    }
    const uint64_t maxInFlight = static_cast<uint64_t>(UrmaSetting::UBS_RX_MAX_IN_FLIGHT);
    if (UNLIKELY(seq_no >= consumed + maxInFlight)) {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        UBS_SLOG_ERR("Data arrived beyond the in-flight receive window so the message is dropped without ack and "
                     "receive stalls with UBS_PREFILL_RX; check send pacing or raise UBS_RX_MAX_IN_FLIGHT. ( "
                     << "seq=" << seq_no << ", consumed=" << consumed << ", max_in_flight=" << maxInFlight << ", "
                     << urma_sock->LogInfo() << " )");
        dropReceivedPage();
        return UBS_PREFILL_RX;
    }

    auto *slot = AcquireSlot(seq_no);
    if (UNLIKELY(slot == nullptr)) {
        dropReceivedPage();
        return UBS_ERROR;
    }

    const WriteImmData imm_data{write_imm};
    /* INLINE keeps the sender's page alive until the receiver acks; legacy peers (no inline CQE
     * release) need WRITE_IN_BAND_ACK. */
    const bool inline_handoff = prebuilt_block != nullptr && imm_data.ubsocket.opcode == WRITE_IN_BAND;
    {
        SpinGuard guard(&slot_lock_);
        if (UNLIKELY(FindSlotLocked(seq_no) != nullptr)) {
            auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
            UBS_SLOG_ERR("Data arrived for a sequence that already has an in-flight slot so the duplicate slot is "
                         "released and the call returns UBS_PREFILL_RX; check for duplicate imm delivery. ( "
                         << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
            ReleaseSlot(slot);
            dropReceivedPage();
            return UBS_PREFILL_RX;
        }
        if (prebuilt_block != nullptr) {
            /* The received pool page is now a Block owned by the slot; mark it so the read/retire
             * paths treat it as a block chain and never repost the page. */
            WriteImmData slot_imm{write_imm};
            slot_imm.ubsocket.opcode = static_cast<uint64_t>(POOL_DATA_BLOCK);
            slot->write_imm = slot_imm.data;
            slot->data_block = prebuilt_block;
            prebuilt_block = nullptr;
        } else {
            slot->write_imm = write_imm;
        }
        InsertSlotLocked(slot);
    }

    if (imm_data.ubsocket.opcode == PRE_WRITE) {
        auto res = IssueReadRequest(sock, seq_no, write_imm, *slot);
        if (UNLIKELY(res == UBS_ERROR)) {
            /* Recycle the slot only on failure; UBS_LATER_SEQ means batches were committed or the
             * slot parked on credits - it must be kept. */
            RemoveSlot(slot);
        }
        return res;
    }
    if (imm_data.ubsocket.opcode == PRE_WRITE_COMPOSE) {
        auto res = IssueComposeReadRequest(sock, seq_no, write_imm, *slot);
        if (UNLIKELY(res == UBS_ERROR)) {
            RemoveSlot(slot);
        }
#ifdef NOT_NOTIFY_FOR_COMPOSE_CTRL_DATA
        /* Macro defined: defer the readable notification for compose data (no readv wakeup). */
        return res == UBS_OK ? UBS_DEFERRED : res;
#else
        /* Default: notify readable as soon as compose data is ready. */
        return res;
#endif
    }

    {
        /* publish the fully-initialized slot to the reader under the same lock that guards head_ */
        SpinGuard guard(&slot_lock_);
        if (ubsocket_prof_enabled != 0) {
            slot->start_read_time = ubsocket_get_timeNs();
        }
        slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
        static_cast<SocketBase *>(sock.Get())->GetStatistics().UpdateStats(StatCounters::RX_PACKET_COUNT, 1);
    }
    if (inline_handoff && UNLIKELY(!static_cast<UrmaSocket *>(sock.Get())->InlineCqeReleaseEnabled())) {
        /* The data now lives in the receiver's Block page; release the sender's inline send page. */
        (void)ResponseCtrlMessage(sock, WRITE_IN_BAND_ACK, imm_data.ubsocket.buffer_offset, seq_no);
    }
    auto res = seq_no == consume_seq_no_.load(std::memory_order_acquire) ? UBS_OK : UBS_LATER_SEQ;
    UBS_VLOG_TRACE("socket(%d) data reached seq_no(%lu) consumed(%lu) res(%d)", sock->Fd(), seq_no,
                   consume_seq_no_.load(std::memory_order_acquire), res);
    return res;
}

Result UrmaRxOps::ProcessDataReadFinished(const SocketPtr &sock, uint64_t seq_no) noexcept
{
    const uint64_t expand_anchor = consume_seq_no_.load(std::memory_order_acquire);
    seq_no = RecoverSeqNo(seq_no, expand_anchor);

    uint64_t write_imm = 0;
    uint64_t prev_start_read_time = 0;
    uint32_t held = 0;
    uint32_t heldBytes = 0;
    bool suffix_pending = false;
    DataSlot *slot = nullptr;
    {
        SpinGuard guard(&slot_lock_);
        slot = FindSlotLocked(seq_no);
        if (UNLIKELY(slot == nullptr || slot->rx_state.load(std::memory_order_acquire) != URMA_RX_STS_READING ||
                     slot->held.load(std::memory_order_acquire) == 0)) {
            auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
            UBS_SLOG_ERR("Read-finished handling found the slot state inconsistent with an in-flight batch so the "
                         "completion is ignored and the call returns UBS_ERROR; check for raced retire or stale CQE. ( "
                         << "seq=" << seq_no << ", expected_state=" << URMA_RX_STS_READING << ", "
                         << urma_sock->LogInfo() << " )");
            return UBS_ERROR;
        }

        /*
         * Keep every field access under slot_lock_: once the state flips to DATA_READY a reader
         * may RetireHead() and free this node, so nothing may be dereferenced after the unlock.
         * Over-credit long chains are committed in batches, so this CQE returns only the credits of
         * the batch that just completed (never the whole chain).
         */
        prev_start_read_time = slot->start_read_time;
        write_imm = slot->write_imm;
        held = slot->held.exchange(0, std::memory_order_acq_rel);
        heldBytes = slot->held_bytes.exchange(0, std::memory_order_acq_rel);
        suffix_pending = slot->wr_ctx != nullptr;
        if (!suffix_pending) {
            auto &stats = static_cast<SocketBase *>(sock.Get())->GetStatistics();
            stats.UpdateStats(StatCounters::RX_PACKET_COUNT, 1);
            stats.UpdateStats(StatCounters::LARGE_RX_COUNT, 1);
            if (ubsocket_prof_enabled != 0) {
                slot->start_read_time = ubsocket_get_timeNs();
            }
            slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
        }
    }

    /* COMPOSE chains are ungated: their CQE must not return RX credit (nothing was charged). */
    const bool chargeRxCredit = WriteImmData{write_imm}.ubsocket.opcode != PRE_WRITE_COMPOSE;
    if (suffix_pending) {
        /* Intermediate batch: release without waking (the continuation re-consumes it). */
        if (chargeRxCredit && !UrmaFcRxCreditLimiter::Instance().ShardGiveBack(held, heldBytes)) {
            UrmaFcRxCreditLimiter::Instance().ReleaseCreditNoNotify(held, heldBytes);
        }
        uint32_t grantedCredit = 0;
        auto res = FcTryPostReadChain(sock, *slot, &grantedCredit, chargeRxCredit);
        if (UNLIKELY(res == UBS_ERROR)) {
            auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
            UBS_SLOG_ERR("Continuing the multi-batch read chain after an intermediate completion failed so the slot "
                         "is removed and progress on this sequence stops; check wr_ctx and credit grants. ( "
                         << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
            RemoveSlot(slot);
        }
        if (grantedCredit < held) {
            /* Capacity is left over after the continuation: wake foreign owners and drain this
             * thread's own parked chains inline (the batch-tail drain runs only after the whole
             * HandleCqe burst). */
            UrmaFcRxCreditLimiter::Instance().NotifyIfAvailable();
            UrmaFcRxCreditLimiter::Instance().DrainOwnThread();
        }
        return UBS_LATER_SEQ;
    }

    /* Final batch: return this batch's charge (outside the lock) for parked chains to use.
     * COMPOSE returns nothing because it was never charged. */
    if (chargeRxCredit && !UrmaFcRxCreditLimiter::Instance().ShardGiveBack(held, heldBytes)) {
        UrmaFcRxCreditLimiter::Instance().ReleaseCredit(held, heldBytes);
    }

    if (ubsocket_prof_enabled != 0) {
        auto used = ubsocket_get_timeNs() - prev_start_read_time;
        PROF_RECORD(_URMA_LARGE_DATA_PULL, used, true);
    }

    WriteImmData imm_data{write_imm};
    /* Compose acks use a distinct opcode so the sender skips TX-credit return (compose is ungated);
     * large IO keeps POST_WRITE, which does return credit. */
    const IOOpcode ack_opcode = imm_data.ubsocket.opcode == PRE_WRITE_COMPOSE ? POST_WRITE_COMPOSE : POST_WRITE;
    ResponseCtrlMessage(sock, ack_opcode, imm_data.ubsocket.buffer_offset, seq_no);

    uint64_t consumed = consume_seq_no_.load(std::memory_order_acquire);
    bool head_ready = false;
    if (seq_no != consumed) {
        SpinGuard guard(&slot_lock_);
        head_ready = head_ != nullptr && head_->seq_no == consumed &&
                     head_->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_DATA_READY;
    }
    auto res = (seq_no == consume_seq_no_.load(std::memory_order_acquire) || head_ready) ? UBS_OK : UBS_LATER_SEQ;
    UBS_VLOG_TRACE("socket(%d) data reached seq_no(%lu) consumed(%lu) res(%d)", sock->Fd(), seq_no,
                   consume_seq_no_.load(std::memory_order_acquire), res);
    return res;
}

ssize_t UrmaRxOps::ZeroCopyRead(const SocketPtr &sock, DataSlot &slot, uint64_t seq, IovWriter &w) noexcept
{
    size_t iov_total = 0;
    if (GlobalSetting::UBS_READV_UNLIMITED) {
        iov_total = UINT32_MAX;
    } else {
        for (auto i = 0; i < w.iovcnt; i++) {
            iov_total += w.iov[i].iov_len;
        }
    }

    UBS_VLOG_TRACE("socket(%d)zcopy_read seq(%lu) read total(%zu)", sock->Fd(), seq, iov_total);
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto block = allocator->get_mini_block_head(reinterpret_cast<uintptr_t>(w.iov[0].iov_base));
    if (block == 0) {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        UBS_SLOG_ERR("Zero-copy read could not resolve the first iov address to a mini block so the read fails with "
                     "EINVAL; check that the caller iov points into allocator-backed memory. ( "
                     << "iov_base=" << w.iov[0].iov_base << ", " << urma_sock->LogInfo() << " )");
        errno = EINVAL;
        return -1;
    }

    auto out_first_block = reinterpret_cast<Block *>(block);
    auto curr_block = slot.data_block;
    while (curr_block != nullptr) {
        auto next_block = curr_block->GetNext();
        block_cache_.Insert(curr_block->data, curr_block->cap);
        curr_block = next_block;
    }
    slot.data_block = nullptr;

    ssize_t rx_total_len = block_cache_.CutAndInsertAfter(iov_total, out_first_block);
    if (rx_total_len == 0) {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        UBS_SLOG_ERR("Zero-copy read cut produced no bytes into the caller buffer so the read fails with EAGAIN; check "
                     "iov sizes, cache state, and whether more data is pending on the slot. ( "
                     << "iov_base=" << w.iov[0].iov_base << ", " << urma_sock->LogInfo() << " )");
        errno = EAGAIN;
        return -1;
    }

    out_first_block->size = out_first_block->cap;
    if (block_cache_.GetCacheLen() == 0) {
        RetireHead(&slot);
    }
    UBS_VLOG_TRACE("socket(%d)zcopy_read seq(%lu) read total(%zu) real(%zd)", sock->Fd(), seq, iov_total, rx_total_len);
    return rx_total_len;
}

ssize_t UrmaRxOps::ReadV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags)
{
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = EBADF;
        return -1;
    }

    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        errno = EINVAL;
        UBS_VLOG_TRACE("readv fd=%d invalid args iov=%p iovcnt=%d, return EINVAL", sock->Fd(), iov, iovcnt);
        return -1;
    }

    if (UNLIKELY(urma_sock->State() == SOCK_STAT_CLOSE)) {
        errno = EBADF;
        return -1;
    }

    const ssize_t result = ReadVOnce(sock, iov, iovcnt, flags);
    if (result > 0) {
        urma_sock->GetStatistics().UpdateStats(StatCounters::RX_BYTE_COUNT, result);
    }
    return result;
}

ssize_t UrmaRxOps::ReadVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags)
{
    /* Drain deferred events first (dispatcher strategy); a no-op in inline mode. */
    rx_dispatcher_->DrainEvents(*this, sock);

    if (UNLIKELY(!iov || iovcnt <= 0)) {
        errno = EINVAL;
        UBS_VLOG_TRACE("readv fd=%d invalid args iov=%p iovcnt=%d, return EINVAL", sock->Fd(), iov, iovcnt);
        return -1;
    }

    /* 本端 SHUT_RD 后 — readv 立即返回 0/EOF, 不再消费数据 */
    if (UNLIKELY(RefStaticCastToRaw<UrmaSocket>(sock)->IsReadShutdown())) {
        UBS_VLOG_TRACE("readv fd=%d read-shutdown, return 0 (EOF)", sock->Fd());
        return 0;
    }
    PROF_START(CORE_READ);
    (void)flags;
    UBS_VLOG_TRACE("readv fd=%d iovcnt=%d enter", sock->Fd(), iovcnt);

    IovWriter w{};
    w.iov = iov;
    w.iovcnt = iovcnt;

    /* PRE_WRITE 大 IO: 从 block_cache_ 直接取数据 */
    auto seq = consume_seq_no_.load(std::memory_order_relaxed);
    auto *slot = HeadSlot();
    auto rx_state = slot != nullptr ? slot->rx_state.load(std::memory_order_acquire) : URMA_RX_STS_IDLE;
    if (slot == nullptr || rx_state != URMA_RX_STS_DATA_READY || slot->seq_no != seq) {
        ClearReadableIfDrained(sock);
        /*
         * Peer closed semantics (PeerCloseState):
         *  - RESET          → connection error → -1/ECONNRESET (abnormal disconnect)
         *  - CLOSED         + no data left → 0/EOF (orderly close, same as TCP FIN)
         *  - IsClosed()     local close → 0/EOF (backward compatibility)
         * Peer half-close semantics:
         *  - SHUT_WR        + no data left → 0/EOF (peer SHUT_WR, drained;
         *    RDMA queue ordering guarantees the SHUTDOWN imm sorts after all data)
         */
        auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
        if (urma_sock->IsPeerReset()) {
            PROF_END(CORE_READ, false);
            errno = ECONNRESET;
            return -1;
        }
        if (urma_sock->IsPeerClosed() || urma_sock->IsClosed() || urma_sock->IsPeerWriteShutdown()) {
            PROF_END(CORE_READ, true);
            UBS_VLOG_TRACE("readv fd=%d peer closed no data, return 0 (EOF)", sock->Fd());
            return 0;
        }
        errno = EAGAIN;
        return -1;
    }

    if (ubsocket_prof_enabled != 0) {
        auto used = ubsocket_get_timeNs() - slot->start_read_time;
        PROF_RECORD(_URMA_DEAL_SLOT_DATA, used, true);
        if (WriteImmData{slot->write_imm}.ubsocket.opcode == PRE_WRITE) {
            PROF_RECORD(_URMA_DEAL_SLOT_DATA_LARGE, used, true);
        } else {
            PROF_RECORD(_URMA_DEAL_SLOT_DATA_INLINE, used, true);
        }
    }

    WriteImmData imm_data{slot->write_imm};
    /* PRE_WRITE large IO and POOL_DATA_BLOCK (INLINE pool handoff) both carry a received
     * Block chain, so they take the same zero-copy read path. */
    const bool block_ready = imm_data.ubsocket.opcode == PRE_WRITE || imm_data.ubsocket.opcode == POOL_DATA_BLOCK;
    bool zero_copy = block_ready && (flags & UBS_IO_FLAG_USE_BRPC_BLOCK) == UBS_IO_FLAG_USE_BRPC_BLOCK;
    /* ZeroCopyRead 只按 iov[0] 定位目标块，多 iov 时越界/丢数据，退回拷贝路径。 */
    if (zero_copy && iovcnt != 1) {
        zero_copy = false;
    }
    /* A slot partially consumed by the copy path (consume_offset_ > 0) must finish on the copy
     * path: ZeroCopyRead re-splices the whole block chain from its start and ignores
     * consume_offset_, which would redeliver the already-consumed prefix and desync brpc's
     * stream (observed as "body as message header" under load when a readv boundary fell inside
     * a DIRECT/INLINE message following compose messages). RetireHead resets the offset once the
     * slot is fully drained, after which a later slot may use the zero-copy path again. */
    if (zero_copy && consume_offset_ != 0) {
        zero_copy = false;
    }
    /*
     * 零拷贝读把 iov[0].iov_base 按 mini block 掩码成 Block* 后直接解引用；dst 不在 ubsocket 池内时
     * （如 brpc IOBuf 走 escape malloc 的块）掩码结果是野指针，不能当 Block 用，退回下面的拷贝路径。
     */
    if (zero_copy && w.iov[0].iov_base != nullptr && w.iov[0].iov_len != 0) {
        auto allocator = UrmaBackend::Instance().GetAllocator();
        const uintptr_t dst = reinterpret_cast<uintptr_t>(w.iov[0].iov_base);
        if (UNLIKELY(allocator == nullptr || !allocator->InRange(dst, w.iov[0].iov_len))) {
            UBS_VLOG_WARN_EVERY_SECOND("readv fd=%d zcopy dst %p len=%zu not pool mini block, fallback to copy",
                                       sock->Fd(), w.iov[0].iov_base, w.iov[0].iov_len);
            zero_copy = false;
        }
    }
    if (zero_copy) {
        ssize_t size = ZeroCopyRead(sock, *slot, seq, w);
        PROF_END(CORE_READ, size >= 0);
        ClearReadableIfDrained(sock);
        return size;
    }

    /* WRITE_IN_BAND 小 IO: 按 slot 顺序消费 */
    bool has_data = false;
    w.idx = 0;
    w.offset = 0;
    w.written = 0;
    while (w.idx < w.iovcnt) {
        has_data = true;
        bool fully_consumed;
        if (imm_data.ubsocket.opcode == PRE_WRITE) {
            fully_consumed = ConsumeBlockData(sock, *slot, w, flags);
        } else if (imm_data.ubsocket.opcode == PRE_WRITE_COMPOSE) {
            /* 组合消息在 RECEIVED 时已物化为本地 block 链（小段拷贝 + 大段 READ），按块链顺序消费 */
            fully_consumed = ConsumeBlockData(sock, *slot, w, flags);
        } else if (imm_data.ubsocket.opcode == POOL_DATA_BLOCK) {
            /* INLINE pool handoff: the received page is a Block chain. */
            fully_consumed = ConsumeBlockData(sock, *slot, w, flags);
        } else {
            fully_consumed = ConsumeInlineData(sock, *slot, w, flags);
        }
        if (!fully_consumed) {
            break;
        }

        /* 上一消息已整体消费并推进 consume_seq_no_, 需按新 seq 重新定位槽位 */
        RetireHead(slot);
        seq = consume_seq_no_.load(std::memory_order_relaxed);
        slot = HeadSlot();
        if (slot == nullptr) {
            break;
        }
        rx_state = slot->rx_state.load(std::memory_order_acquire);
        imm_data.data = slot->write_imm;
        if (rx_state != URMA_RX_STS_DATA_READY || slot->seq_no != seq ||
            (imm_data.ubsocket.opcode == PRE_WRITE &&
             (flags & UBS_IO_FLAG_USE_BRPC_BLOCK) == UBS_IO_FLAG_USE_BRPC_BLOCK)) {
            break;
        }
    }

    if (!has_data) {
        UBS_VLOG_TRACE("readv fd=%d no data iov fill=%zu return EAGAIN", sock->Fd(), w.written);
        ClearReadableIfDrained(sock);
        errno = EAGAIN;
        return -1;
    }

    PROF_END(CORE_READ, true);
    ClearReadableIfDrained(sock);
    UBS_VLOG_TRACE("readv fd=%d done total=%zu return", sock->Fd(), w.written);
    return static_cast<ssize_t>(w.written);
}

void UrmaRxOps::ClearReadableIfDrained(const SocketPtr &sock) noexcept
{
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (urma_sock == nullptr) {
        return;
    }
    /* Clear bit first, then re-check and refill: prevents lost wakeup race with NotifySocketReadable */
    urma_sock->FetchAndReachEpollEvents(EPOLLIN);
    urma_sock->SetSocketReadableReady(false);
    auto seq = consume_seq_no_.load(std::memory_order_relaxed);
    bool head_ready = false;
    {
        /* inspect the head under slot_lock_: it may be unlinked/freed by a poller after the unlock */
        SpinGuard guard(&slot_lock_);
        head_ready = head_ != nullptr && head_->seq_no == seq &&
                     head_->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_DATA_READY;
    }
    if (head_ready) {
        (void)urma_sock->NotifySocketReadable();
    }
}

Result UrmaRxOps::TriggerPollIn(const SocketPtr &sock, uint32_t flags)
{
    (void)sock;
    (void)flags;
    return UBS_OK;
}

Result UrmaRxOps::ResponseCtrlMessage(const SocketPtr &sock, IOOpcode opcode, uint64_t offset,
                                      uint64_t ack_seq) noexcept
{
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    WriteImmData imm_data{opcode, offset, ack_seq, static_cast<uint64_t>(sock->raw_socket_)};

    urma_sg_t src_sg;
    src_sg.num_sge = 0;
    urma_send_wr_t send_wr = {};
    send_wr.src = src_sg;
    send_wr.imm_data = imm_data.data;
    auto urma_ret = urma_sock->jetty_->PostSendImm(send_wr, 0);
    if (urma_ret != URMA_SUCCESS) {
        UBS_SLOG_ERR("Posting a control immediate ack to the peer failed so the sender may not release ring space and "
                     "the call returns UBS_ERROR; check jetty health and URMA return codes. ( "
                     << "ack_seq=" << ack_seq << ", urma_ret=" << urma_ret << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }

    return UBS_OK;
}

Result UrmaRxOps::IssueReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm, DataSlot &slot) noexcept
{
    WriteImmData imm_data{write_imm};
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const uint64_t recv_index = conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF ? imm_data.ubsocket.fd :
                                                                                 imm_data.ubsocket.buffer_offset;
    const uint8_t *ctrl_base = nullptr;
    size_t ctrl_capacity = 0;
    if (UNLIKELY(!ResolveRecvCtrl(urma_sock, recv_index, ctrl_base, ctrl_capacity) || ctrl_base == nullptr)) {
        UBS_VLOG_ERR("socket(%d) seq(%lu) invalid read control buffer index(%lu)", sock->Fd(), seq_no,
                     static_cast<unsigned long>(recv_index));
        ReleaseSharedPage(write_imm);
        return UBS_ERROR;
    }
    /*
     * The control page is peer-written memory, so head->data_count and every PageBufferInMessage in
     * it are untrusted. Two independent bounds apply to the descriptor array: the message length the
     * sender actually wrote (head->message_size) and the window ResolveRecvCtrl could resolve. Both
     * must hold, so the array is checked against the tighter one. The dedicated conn-buf window is
     * the whole receive ring, so there the sender's own length is what narrows the array - a
     * window-sized counter would let the parse walk into other messages' slots.
     */
    const auto *req = reinterpret_cast<const UrmaCtrlMessage *>(ctrl_base);
    /* Capture the wire head before any ReleaseSharedPage: in shared mode the page is reposted and
     * another message may overwrite it as soon as it is released. */
    const auto wire_seq = req->head.sequence_no;
    const auto data_count = req->head.data_count;
    const uint64_t ctrl_msg_bytes = sizeof(UrmaMessageHead) + data_count * sizeof(PageBufferInMessage);
    const uint64_t msg_size = req->head.message_size;
    /* The most this control message may occupy: the sender's own length, capped by the readable window. */
    const uint64_t max_ctrl_msg_bytes = std::min(msg_size, static_cast<uint64_t>(ctrl_capacity));
    /* The array must fit the slot, and a PRE_WRITE without descriptors cannot describe any payload. */
    if (UNLIKELY(data_count == 0U || ctrl_msg_bytes > max_ctrl_msg_bytes)) {
        UBS_SLOG_ERR("The read control message reports a descriptor array that does not fit its control slot so the "
                     "PRE_WRITE is dropped without posting any read; check sender data_count/message_size. ( "
                     << "seq=" << seq_no << ", wire_seq=" << wire_seq << ", data_count=" << data_count
                     << ", ctrl_msg_bytes=" << ctrl_msg_bytes << ", msg_size=" << msg_size
                     << ", ctrl_capacity=" << ctrl_capacity << ", " << urma_sock->LogInfo() << " )");
        ReleaseSharedPage(write_imm);
        return UBS_ERROR;
    }

    uint32_t total_bytes = 0;
    for (auto i = 0U; i < data_count; i++) {
        const uint64_t entry_offset = sizeof(UrmaMessageHead) + i * sizeof(PageBufferInMessage);
        auto *buf = reinterpret_cast<const PageBufferInMessage *>(ctrl_base + entry_offset);
        total_bytes += buf->size;
    }

    UBS_VLOG_TRACE("read data to block for socket(%d) seq(%lu) imm(%hhu, %lu) total size=%u", sock->Fd(), seq_no,
                   imm_data.ubsocket.opcode, imm_data.ubsocket.buffer_offset, total_bytes);

    PROF_START(__URMA_ALLOC_READ_BLOCKS);
    auto *head_block = AllocBlocksForReq(total_bytes);
    PROF_END(__URMA_ALLOC_READ_BLOCKS, head_block != nullptr);
    if (UNLIKELY(head_block == nullptr)) {
        UBS_SLOG_ERR("Block allocation for an incoming PRE_WRITE read failed so the read request returns UBS_ERROR "
                     "without posting RDMA reads; check allocator memory and message size. ( "
                     << "seq=" << seq_no << ", total_bytes=" << total_bytes << ", " << urma_sock->LogInfo() << " )");
        ReleaseSharedPage(write_imm);
        return UBS_ERROR;
    }
    slot.data_block = head_block;

    const auto user_ctx = SenderCRContext{READ_DATA_REQUEST, seq_no, urma_sock->Fd(), urma_sock->CqeGeneration()}.value;
    auto allocator = UrmaBackend::Instance().GetAllocator();
    slot.wr_ctx = new (std::nothrow) BuildReadWrCtx(allocator, urma_sock, user_ctx);
    if (UNLIKELY(slot.wr_ctx == nullptr)) {
        UBS_SLOG_ERR("Allocating the read work-request context failed so posted buffers are released and the read "
                     "returns UBS_ERROR; check process memory and allocator state. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        ReleaseBlockInSlot(slot);
        ReleaseSharedPage(write_imm);
        return UBS_ERROR;
    }
    BuildReadWrs(sock, data_count, 0, head_block, *slot.wr_ctx, ctrl_base);
    if (conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF) {
        /* The control page has been copied into the READ WR descriptors; the arena page can return. */
        ReleaseSharedPage(write_imm);
    }

    if (UNLIKELY(slot.wr_ctx->wrs.empty())) {
        UBS_SLOG_ERR("Building the PRE_WRITE read produced no work requests so buffers are released and the call "
                     "returns UBS_ERROR; check page-buffer descriptors in the control message. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        delete slot.wr_ctx;
        slot.wr_ctx = nullptr;
        ReleaseBlockInSlot(slot);
        return UBS_ERROR;
    }

    auto res = FcTryPostReadChain(sock, slot);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) one-side-re write_imm(%u:%u) seq(%lu) res(%d)", sock->Fd(),
                   static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset), static_cast<unsigned long>(wire_seq), res);
    if (res == UBS_OK) {
        UBS_VLOG_TRACE("socket(%d) send read data to blocks request for seq(%lu) success.", sock->Fd(), seq_no);
    }
    return res;
}

Block *UrmaRxOps::AllocBlocksForReq(uint32_t total_bytes) noexcept
{
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto block_size = allocator->get_mini_block_size();
    auto block_capacity = static_cast<uint32_t>(block_size - sizeof(Block));
    /* 64-bit division before narrowing: a message needing more than UINT16_MAX blocks cannot be
     * represented by multi_allocate()'s uint16 count, so fail instead of truncating the count. */
    const uint64_t block_count64 = (static_cast<uint64_t>(total_bytes) + block_capacity - 1) / block_capacity;
    if (UNLIKELY(block_count64 > UINT16_MAX)) {
        UBS_SLOG_ERR("The receive size requires more mini blocks than multi_allocate can represent so allocation "
                     "fails and the read cannot proceed; check message size limits and UINT16_MAX block cap. ( "
                     << "total_bytes=" << total_bytes << ", block_count=" << static_cast<unsigned long>(block_count64)
                     << ", uint16_max=" << static_cast<unsigned>(UINT16_MAX) << ", " << RxLogInfoByFd(fd_) << " )");
        return nullptr;
    }
    auto block_count = static_cast<uint16_t>(block_count64);

    allocator::FixedLinkedBlock *mini_block_head = nullptr;
    if (UNLIKELY(!allocator->multi_allocate(block_count, mini_block_head) || mini_block_head == nullptr)) {
        UBS_SLOG_ERR("multi_allocate failed for the computed block count so receive buffers cannot be built; check "
                     "allocator free memory and fragmentation. ( "
                     << "total_bytes=" << total_bytes << ", block_count=" << block_count << ", "
                     << RxLogInfoByFd(fd_) << " )");
        return nullptr;
    }

    Block *head_block = nullptr;
    Block *tail_block = nullptr;
    auto data_left = total_bytes;
    while (mini_block_head != nullptr) {
        auto curr_capacity = std::min(block_capacity, data_left);
        auto mini_block_next = mini_block_head->next;
        auto curr_block = new (mini_block_head)
            Block(reinterpret_cast<char *>(mini_block_head) + sizeof(Block), curr_capacity);
        if (tail_block == nullptr) {
            head_block = tail_block = curr_block;
        } else {
            tail_block = tail_block->SetNext(curr_block);
        }
        mini_block_head = mini_block_next;
        data_left -= curr_capacity;
    }
    return head_block;
}

void UrmaRxOps::BuildReadWrs(const SocketPtr &sock, uint32_t data_count, uint64_t msg_offset, Block *head_block,
                             BuildReadWrCtx &ctx, const uint8_t *ctrl_base) noexcept
{
    size_t remote_idx = 0;
    uint32_t remote_offset = 0;
    Block *local_block = head_block;
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    uint32_t local_offset = 0;
    const uint8_t *base = ctrl_base != nullptr ?
                              ctrl_base :
                              reinterpret_cast<const uint8_t *>(ctx.urma_sock->recv_buf_addr_ + msg_offset);

    uint32_t common_complete_enable = 0;
    const bool fcOn = UrmaFcRxCreditLimiter::Instance().Enabled();
    while (remote_idx < data_count && local_block != nullptr) {
        const uint64_t entry_offset = sizeof(UrmaMessageHead) + remote_idx * sizeof(PageBufferInMessage);
        const auto *buf = reinterpret_cast<const PageBufferInMessage *>(base + entry_offset);
        uint32_t remote_remain = buf->size - remote_offset;
        uint32_t local_remain = local_block->cap - local_offset;
        uint32_t seg_size = std::min(remote_remain, local_remain);

        ctx.src_sges.emplace_back();
        ctx.dst_sges.emplace_back();
        auto &src_sge = ctx.src_sges.back();
        auto &dst_sge = ctx.dst_sges.back();

        src_sge.addr = buf->addr + remote_offset;
        src_sge.len = seg_size;
        src_sge.tseg = nullptr;
        src_sge.user_tseg = &urma_sock->remote_user_tseg;

        dst_sge.addr = reinterpret_cast<uintptr_t>(local_block->data) + local_offset;
        dst_sge.len = seg_size;
        dst_sge.tseg = ctx.allocator->get_local_target_seg(ctx.urma_sock->GetContext(),
                                                           reinterpret_cast<uintptr_t>(local_block->data));

        urma_jfs_wr_t wr = {};
        wr.opcode = URMA_OPC_READ;
        wr.user_ctx = 0;
        wr.flag.bs.complete_enable = common_complete_enable;
        ctx.wrs.push_back(wr);
        if (fcOn) {
            ctx.cum_bytes.push_back(ctx.cum_bytes.back() + seg_size);
        }

        remote_offset += seg_size;
        if (remote_offset >= buf->size) {
            remote_idx++;
            remote_offset = 0;
        }

        local_offset += seg_size;
        if (local_offset >= local_block->cap) {
            local_block = local_block->GetNext();
            local_offset = 0;
        }
    }

    // During the loop, src_sges and dst_sges may be realloc. As a result, the sge pointer embedded in the WR becomes invalid.
    for (size_t i = 0; i < ctx.wrs.size(); i++) {
        ctx.wrs[i].rw.src = {.sge = &ctx.src_sges[i], .num_sge = 1};
        ctx.wrs[i].rw.dst = {.sge = &ctx.dst_sges[i], .num_sge = 1};
        if (i + 1 < ctx.wrs.size()) {
            ctx.wrs[i].next = &ctx.wrs[i + 1];
        } else {
            ctx.wrs[i].user_ctx = ctx.user_ctx;
            ctx.wrs[i].flag.bs.complete_enable = 1;
        }
    }
}

Result UrmaRxOps::IssueComposeReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm,
                                          DataSlot &slot) noexcept
{
    WriteImmData imm_data{write_imm};
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const uint8_t *ctrl_base = nullptr;
    size_t ctrl_capacity = 0;
    const uint64_t recv_index = conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF ? imm_data.ubsocket.fd :
                                                                                 imm_data.ubsocket.buffer_offset;
    if (UNLIKELY(!ResolveRecvCtrl(urma_sock, recv_index, ctrl_base, ctrl_capacity))) {
        UBS_SLOG_ERR("The compose control buffer index could not be resolved so compose handling returns "
                     "UBS_ERROR without reading payload; check buffer_offset/fd index and conn-buf mode. ( "
                     << "seq=" << seq_no << ", recv_index=" << static_cast<unsigned long>(recv_index) << ", "
                     << urma_sock->LogInfo() << " )");
        ReleaseSharedPage(write_imm);
        return UBS_ERROR;
    }
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    auto res = ParseComposeSlices(sock, ctrl_base, ctrl_capacity, seq_no, parsed, total_logical);
    if (UNLIKELY(res != UBS_OK)) {
        ReleaseSharedPage(write_imm);
        return res;
    }

    std::vector<ComposePtrSliceInfo> ptr_slices;
    res = MaterializeComposePayload(sock, seq_no, slot, parsed, total_logical, ptr_slices);
    if (UNLIKELY(res != UBS_OK)) {
        ReleaseSharedPage(write_imm);
        return res;
    }

    if (ptr_slices.empty()) {
        /* 全部是内联小段：已物化到本地 block，直接回 POST_WRITE_COMPOSE 并置为可读。compose 不计 TX
         * credit，故 ack 用独立 opcode，sender 据此跳过 ReleaseCredit*。
         * ack_seq must carry the seq of this compose message: the sender dedups acks by
         * comparing the slot in-flight flag with the seq; 0 would be treated as a
         * misplaced ack and dropped, leaving send-ring slots never released (hang). */
        ResponseCtrlMessage(sock, POST_WRITE_COMPOSE, imm_data.ubsocket.buffer_offset, seq_no);
        SpinGuard guard(&slot_lock_);
        slot.rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
        urma_sock->GetStatistics().UpdateStats(StatCounters::RX_PACKET_COUNT, 1);
        ReleaseSharedPage(write_imm);
        return UBS_OK;
    }
    auto post_res = PostComposeReads(sock, seq_no, urma_sock, slot, ptr_slices);
    ReleaseSharedPage(write_imm);
    return post_res;
}

Result UrmaRxOps::ParseComposeSlices(const SocketPtr &sock, const uint8_t *ctrl_base, size_t ctrl_capacity,
                                     uint64_t seq_no, std::vector<ComposeParsedSlice> &parsed,
                                     size_t &total_logical) noexcept
{
    const auto *head = reinterpret_cast<const UrmaMessageHead *>(ctrl_base);
    const uint32_t msg_size = head->message_size;
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(msg_size < sizeof(UrmaMessageHead) || msg_size > ctrl_capacity)) {
        UBS_SLOG_ERR("The compose message header reports an invalid size for this control buffer so parsing returns "
                     "UBS_ERROR; check sender message_size and slot capacity. ( "
                     << "seq=" << seq_no << ", msg_size=" << msg_size << ", ctrl_capacity="
                     << static_cast<unsigned long>(ctrl_capacity) << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }
    if (UNLIKELY(!ParseComposeChain(ctrl_base, ctrl_capacity, 0, msg_size, head->data_count, parsed, total_logical))) {
        UBS_SLOG_ERR("Parsing the compose slice chain from the control buffer failed so compose returns UBS_ERROR; "
                     "check message layout, data_count, and cross-chunk boundaries. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }
    if (UNLIKELY(parsed.empty())) {
        UBS_SLOG_ERR("The compose message contained no slices after parsing so compose returns UBS_ERROR; check "
                     "sender compose encoding and data_count. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }
    return UBS_OK;
}

Result UrmaRxOps::MaterializeComposePayload(const SocketPtr &sock, uint64_t seq_no, DataSlot &slot,
                                            const std::vector<ComposeParsedSlice> &parsed, size_t total_logical,
                                            std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept
{
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(total_logical == 0 || total_logical > URMA_COMPOSE_MAX_LOGICAL_BYTES)) {
        UBS_SLOG_ERR("The compose logical payload size is zero or above the configured cap so materialization returns "
                     "UBS_ERROR; check slice sizes and URMA_COMPOSE_MAX_LOGICAL_BYTES. ( "
                     << "seq=" << seq_no << ", total_logical=" << total_logical << ", " << urma_sock->LogInfo()
                     << " )");
        return UBS_ERROR;
    }
    /* 把整条逻辑载荷物化到本地 block 链：小段立即从 recv_buf 拷入，大段稍后由 RDMA READ 写入
     * 对应的逻辑偏移。这样 POST_WRITE 可以在 READ 完成时立即回，不必等应用消费掉内联小段。 */
    auto *head_block = AllocBlocksForReq(static_cast<uint32_t>(total_logical));
    if (UNLIKELY(head_block == nullptr)) {
        UBS_SLOG_ERR("Allocator could not reserve blocks for the compose logical payload so compose returns "
                     "UBS_ERROR; check allocator memory and total_logical size. ( "
                     << "seq=" << seq_no << ", total_logical=" << total_logical << ", " << urma_sock->LogInfo()
                     << " )");
        return UBS_ERROR;
    }
    slot.data_block = head_block;

    for (const auto &slice : parsed) {
        if (slice.type == COMPOSE_SLICE_DATA) {
            if (UNLIKELY(!CopyIntoBlockChain(head_block, slice.logical_offset, slice.inline_data, slice.size))) {
                ReleaseBlockInSlot(slot);
                UBS_SLOG_ERR("Copying an inline compose slice into the local block chain failed so buffers are released "
                             "and compose returns UBS_ERROR; check logical_offset and slice size. ( "
                             << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
                return UBS_ERROR;
            }
        } else {
            ptr_slices.push_back({slice.addr, slice.size, slice.logical_offset});
        }
    }
    return UBS_OK;
}

Result UrmaRxOps::PostComposeReads(const SocketPtr &sock, uint64_t seq_no, UrmaSocket *urma_sock, DataSlot &slot,
                                   const std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept
{
    auto allocator = UrmaBackend::Instance().GetAllocator();
    const auto user_ctx = SenderCRContext{READ_DATA_REQUEST, seq_no, urma_sock->Fd(), urma_sock->CqeGeneration()}.value;
    slot.wr_ctx = new (std::nothrow) BuildReadWrCtx(allocator, urma_sock, user_ctx);
    if (UNLIKELY(slot.wr_ctx == nullptr)) {
        ReleaseBlockInSlot(slot);
        UBS_SLOG_ERR("Allocating the compose read work-request context failed so buffers are released and compose "
                     "returns UBS_ERROR; check process memory. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }
    BuildComposeReadWrs(sock, ptr_slices, slot.data_block, *slot.wr_ctx);
    if (UNLIKELY(slot.wr_ctx->wrs.empty())) {
        delete slot.wr_ctx;
        slot.wr_ctx = nullptr;
        ReleaseBlockInSlot(slot);
        UBS_SLOG_ERR("Building compose RDMA read work requests produced an empty chain so buffers are released and "
                     "compose returns UBS_ERROR; check pointer slice addresses and target segments. ( "
                     << "seq=" << seq_no << ", " << urma_sock->LogInfo() << " )");
        return UBS_ERROR;
    }

    /* COMPOSE is ungated on the receive side: no RX credit is charged for its READ chain. */
    return FcTryPostReadChain(sock, slot, nullptr, false);
}

void UrmaRxOps::BuildComposeReadWrs(const SocketPtr &sock, const std::vector<ComposePtrSliceInfo> &ptr_slices,
                                    Block *head_block, BuildReadWrCtx &ctx) noexcept
{
    Block *local_block = head_block;
    size_t block_start = 0; /* logical offset of local_block's first byte */
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const bool fcOn = UrmaFcRxCreditLimiter::Instance().Enabled();
    for (const auto &slice : ptr_slices) {
        size_t dest = slice.logical_offset;
        while (local_block != nullptr && block_start + local_block->cap <= dest) {
            block_start += local_block->cap;
            local_block = local_block->GetNext();
        }
        size_t done = 0;
        while (local_block != nullptr && done < slice.size) {
            const size_t in_block = dest + done - block_start;
            const size_t n =
                std::min(static_cast<size_t>(slice.size) - done, static_cast<size_t>(local_block->cap) - in_block);
            ctx.src_sges.emplace_back();
            ctx.dst_sges.emplace_back();
            auto &src = ctx.src_sges.back();
            auto &dst = ctx.dst_sges.back();
            src.addr = slice.addr + done;
            src.len = static_cast<uint32_t>(n);
            src.tseg = nullptr;
            src.user_tseg = &urma_sock->remote_user_tseg;
            dst.addr = reinterpret_cast<uintptr_t>(local_block->data) + in_block;
            dst.len = static_cast<uint32_t>(n);
            dst.tseg = ctx.allocator->get_local_target_seg(ctx.urma_sock->GetContext(),
                                                           reinterpret_cast<uintptr_t>(local_block->data));
            urma_jfs_wr_t wr = {};
            wr.opcode = URMA_OPC_READ;
            wr.user_ctx = 0;
            wr.flag.bs.complete_enable = 0;
            ctx.wrs.push_back(wr);
            if (fcOn) {
                ctx.cum_bytes.push_back(ctx.cum_bytes.back() + n);
            }
            done += n;
            if (in_block + n >= local_block->cap) {
                block_start += local_block->cap;
                local_block = local_block->GetNext();
            }
        }
    }

    for (size_t i = 0; i < ctx.wrs.size(); ++i) {
        ctx.wrs[i].rw.src = {.sge = &ctx.src_sges[i], .num_sge = 1};
        ctx.wrs[i].rw.dst = {.sge = &ctx.dst_sges[i], .num_sge = 1};
        if (i + 1 < ctx.wrs.size()) {
            ctx.wrs[i].next = &ctx.wrs[i + 1];
        } else {
            ctx.wrs[i].user_ctx = ctx.user_ctx;
            ctx.wrs[i].flag.bs.complete_enable = 1;
        }
    }
}

bool UrmaRxOps::ConsumeBlockData(const SocketPtr &sock, DataSlot &slot, IovWriter &w, uint32_t flags) noexcept
{
    WriteImmData imm_data{slot.write_imm};
    auto seq = slot.seq_no;

    Block *block = slot.data_block;
    if (UNLIKELY(block == nullptr)) {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        UBS_SLOG_ERR("readv on a PRE_WRITE slot found no data_block so ConsumeBlockData returns false and the caller "
                     "gets no payload; check whether the read chain failed or the slot was torn down early. ( "
                     << "seq=" << seq << ", " << urma_sock->LogInfo() << " )");
        return false;
    }

    size_t total_block_bytes = 0;
    for (auto *b = block; b != nullptr; b = b->GetNext()) {
        total_block_bytes += b->cap;
    }
    auto available = total_block_bytes - consume_offset_;

    uint64_t skip = consume_offset_;
    while (block != nullptr && skip >= block->cap) {
        skip -= block->cap;
        block = block->GetNext();
    }

    size_t copied = 0;
    while (w.idx < w.iovcnt && copied < available) {
        auto iov_remain = static_cast<size_t>(w.iov[w.idx].iov_len) - w.offset;
        auto copy_len = std::min(iov_remain, available - copied);
        auto copy_len_from_block = std::min(copy_len, static_cast<size_t>(block->cap - skip));

        auto *iov_dst = static_cast<uint8_t *>(w.iov[w.idx].iov_base) + w.offset;
        std::memcpy(iov_dst, block->data + skip, copy_len_from_block);

        UBS_VLOG_TRACE("readv fd=%d pre_write seq=%lu copy iov[%d]+%zu block=%p+%lu len=%zu", sock->Fd(), seq, w.idx,
                       w.offset, block, skip, copy_len_from_block);

        copied += copy_len_from_block;
        w.written += copy_len_from_block;
        w.offset += copy_len_from_block;
        skip += copy_len_from_block;

        if (w.offset >= static_cast<size_t>(w.iov[w.idx].iov_len)) {
            w.idx++;
            w.offset = 0;
        }
        if (skip >= block->cap) {
            block = block->GetNext();
            skip = 0;
        }
    }

    if (copied == available) {
        UBS_VLOG_TRACE("readv fd=%d pre_write seq=%lu fully consumed, send POST_WRITE", sock->Fd(), seq);
        return true;
    }

    consume_offset_ += copied;
    UBS_VLOG_TRACE("readv fd=%d pre_write seq=%lu partial consume_offset=%zu copied=%zu", sock->Fd(), seq,
                   consume_offset_, copied);
    return false;
}

bool UrmaRxOps::ConsumeInlineData(const SocketPtr &sock, DataSlot &slot, IovWriter &w, uint32_t flags) noexcept
{
    (void)flags;
    WriteImmData imm_data{slot.write_imm};
    auto seq = slot.seq_no;

    const uint8_t *src_base = nullptr;
    size_t capacity = 0;
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const uint64_t recv_index = conn_buf_mode_ == ConnBufMode::SHARED_CONN_BUF ? imm_data.ubsocket.fd :
                                                                                 imm_data.ubsocket.buffer_offset;
    if (UNLIKELY(!ResolveRecvCtrl(urma_sock, recv_index, src_base, capacity))) {
        UBS_VLOG_ERR("socket(%d) inline seq(%lu) invalid buffer index(%lu)", sock->Fd(), seq,
                     static_cast<unsigned long>(recv_index));
        return false;
    }
    const auto *req = reinterpret_cast<const UrmaCtrlMessage *>(src_base);
    /* INLINE pads the 24-byte UrmaMessageHead by 8 bytes: payload starts at sizeof(Block). */
    const auto available = static_cast<size_t>(req->head.data_count) - consume_offset_;

    size_t copied = 0;
    while (w.idx < w.iovcnt && copied < available) {
        auto iov_remain = static_cast<size_t>(w.iov[w.idx].iov_len) - w.offset;
        auto copy_len = std::min(iov_remain, available - copied);
        auto *iov_dst = static_cast<uint8_t *>(w.iov[w.idx].iov_base) + w.offset;
        auto read_offset = static_cast<size_t>(sizeof(Block)) + consume_offset_ + copied;
        std::memcpy(iov_dst, src_base + read_offset, copy_len);

        copied += copy_len;
        w.written += copy_len;
        w.offset += copy_len;
        if (w.offset >= static_cast<size_t>(w.iov[w.idx].iov_len)) {
            w.idx++;
            w.offset = 0;
        }
    }

    if (copied == available) {
        /* Capable shared peers release their 4K send page from the sender SEND completion CQE.
         * Legacy peers still require the in-band ACK to release their ring/shared page. */
        if (UNLIKELY(!urma_sock->InlineCqeReleaseEnabled())) {
            ResponseCtrlMessage(sock, WRITE_IN_BAND_ACK, imm_data.ubsocket.buffer_offset, seq);
        }
        return true;
    }

    consume_offset_ += copied;
    return false;
}

void UrmaRxOps::ReleaseBlockInSlot(DataSlot &slot) noexcept
{
    auto block = slot.data_block;
    slot.data_block = nullptr;

    while (block != nullptr) {
        auto next = block->GetNext();
        block->DecRef();
        block = next;
    }
}

uint64_t UrmaRxOps::CurrentTraceNsTime()
{
    if (ubsocket_prof_enabled == 0) {
        return 0;
    }
    uint64_t consumed = consume_seq_no_.load(std::memory_order_acquire);
    /* read the head and its fields under slot_lock_ to avoid racing with a poller unlink/free */
    SpinGuard guard(&slot_lock_);
    auto *slot = head_;
    if (slot != nullptr && slot->seq_no == consumed &&
        slot->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_DATA_READY) {
        return slot->start_read_time;
    }
    return 0;
}
} // namespace urma
} // namespace ubs
} // namespace ock

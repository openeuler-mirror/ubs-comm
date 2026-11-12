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

#include <sys/socket.h>

#include "core/ubsocket_socket_helper.h"
#include "urma_backend.h"
#include "urma_setting.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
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

/* Walks the slice chain (first type in head.reserved low 2 bits, then each slice's next).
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
    uint8_t type = static_cast<uint8_t>(head->reserved & 0x3U);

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
            slice.flags = desc.flags;
            p += sizeof(desc);
            total_logical += desc.size;
            type = static_cast<uint8_t>(desc.next);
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
} // namespace

UrmaRxOps::UrmaRxOps(int fd) : fd_(fd), rx_dispatcher_(CreateUrmaRxDispatcher())
{
    (void)pthread_spin_init(&slot_lock_, PTHREAD_PROCESS_PRIVATE);
}

UrmaRxOps::~UrmaRxOps()
{
    ReleaseAllSlots();
    (void)pthread_spin_destroy(&slot_lock_);
}

UrmaRxOps::DataSlot *UrmaRxOps::AcquireSlot(uint64_t seq_no) noexcept
{
    auto *mem = UrmaDataSlotPool::Instance().Allocate();
    if (UNLIKELY(mem == nullptr)) {
        UBS_VLOG_ERR("socket(%d) allocate rx slot for seq(%lu) failed", fd_, seq_no);
        return nullptr;
    }

    auto *slot = new (mem) DataSlot();
    slot->seq_no = seq_no;
    return slot;
}

void UrmaRxOps::ReleaseSlot(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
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

void UrmaRxOps::RetireHead(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
    ReleaseBlockInSlot(*slot);

    uint64_t retired_seq = slot->seq_no;
    {
        SpinGuard guard(&slot_lock_);
        if (UNLIKELY(head_ != slot)) {
            UBS_VLOG_ERR("socket(%d) retire non-head slot seq(%lu)", fd_, retired_seq);
            return;
        }
        head_ = slot->next;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        consume_seq_no_.store(retired_seq + 1, std::memory_order_release);
        consume_offset_ = 0;
    }
    ReleaseSlot(slot);
}

void UrmaRxOps::RemoveSlot(DataSlot *slot) noexcept
{
    if (slot == nullptr) {
        return;
    }
    ReleaseBlockInSlot(*slot);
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
            break;
        }
        /*
         * Quarantine rather than free: a reader thread may still hold the raw pointer it got
         * from HeadSlot()/FindSlot() just before this unlink. The node is only returned to the
         * pool in ReleaseAllSlots(), once the connection (and every reader) is done.
         */
        zombie_slots_.push_back(slot);
    }
}

void UrmaRxOps::ReleaseAllSlots() noexcept
{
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
        ReleaseBlockInSlot(*slot);
        ReleaseSlot(slot);
        slot = next;
    }

    for (auto *zombie : zombies) {
        ReleaseSlot(zombie);
    }
}

Result UrmaRxOps::ProcessDataReached(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm) noexcept
{
    uint64_t consumed = consume_seq_no_.load(std::memory_order_acquire);
    if (seq_no < consumed) {
        UBS_VLOG_WARN("socket(%d) data reached seq(%lu) below consumed consumed(%lu) max(%lu)", sock->Fd(), seq_no,
                      consumed);
        /* Already consumed: stale/duplicate delivery, ignore (mirrors the old slot-reuse path). */
        return UBS_LATER_SEQ;
    }
    const uint64_t maxInFlight = static_cast<uint64_t>(UrmaSetting::UBS_RX_MAX_IN_FLIGHT);
    if (UNLIKELY(seq_no >= consumed + maxInFlight)) {
        UBS_VLOG_ERR("socket(%d) data reached seq(%lu) beyond window consumed(%lu) max(%lu)", sock->Fd(), seq_no,
                     consumed, maxInFlight);
        return UBS_PREFILL_RX;
    }

    auto *slot = AcquireSlot(seq_no);
    if (UNLIKELY(slot == nullptr)) {
        return UBS_ERROR;
    }

    {
        SpinGuard guard(&slot_lock_);
        if (UNLIKELY(FindSlotLocked(seq_no) != nullptr)) {
            UBS_VLOG_ERR("socket(%d) data reached seq(%lu) already in flight", sock->Fd(), seq_no);
            ReleaseSlot(slot);
            return UBS_PREFILL_RX;
        }
        slot->write_imm = write_imm;
        InsertSlotLocked(slot);
    }

    WriteImmData imm_data{write_imm};
    if (imm_data.ubsocket.opcode == PRE_WRITE) {
        auto res = IssueReadRequest(sock, seq_no, write_imm, *slot);
        if (UNLIKELY(res != UBS_OK)) {
            /* Keep the slot reusable by a retransmit, matching the old IDLE-slot reuse behavior. */
            RemoveSlot(slot);
        }
        return res;
    }
    if (imm_data.ubsocket.opcode == PRE_WRITE_COMPOSE) {
        auto res = IssueComposeReadRequest(sock, seq_no, write_imm, *slot);
        if (UNLIKELY(res != UBS_OK)) {
            RemoveSlot(slot);
        }
        return res;
    }

    {
        /* publish the fully-initialized slot to the reader under the same lock that guards head_ */
        SpinGuard guard(&slot_lock_);
        if (ubsocket_prof_enabled != 0) {
            slot->start_read_time = ubsocket_get_timeNs();
        }
        slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    }
    auto res = seq_no == consume_seq_no_.load(std::memory_order_acquire) ? UBS_OK : UBS_LATER_SEQ;
    UBS_VLOG_TRACE("socket(%d) data reached seq_no(%lu) consumed(%lu) res(%d)", sock->Fd(), seq_no,
                   consume_seq_no_.load(std::memory_order_acquire), res);
    return res;
}

Result UrmaRxOps::ProcessDataReadFinished(const SocketPtr &sock, uint64_t seq_no) noexcept
{
    uint64_t write_imm = 0;
    uint64_t prev_start_read_time = 0;
    {
        SpinGuard guard(&slot_lock_);
        auto *slot = FindSlotLocked(seq_no);
        if (UNLIKELY(slot == nullptr || slot->rx_state.load(std::memory_order_acquire) != URMA_RX_STS_READING)) {
            UBS_VLOG_ERR("urma socket fd(%d) data state seq(%lu) should be(%hhu) but missing or mismatched", sock->Fd(),
                         seq_no, URMA_RX_STS_READING);
            return UBS_ERROR;
        }

        /*
         * Keep every field access under slot_lock_: once the state flips to DATA_READY a reader
         * may RetireHead() and free this node, so nothing may be dereferenced after the unlock.
         */
        prev_start_read_time = slot->start_read_time;
        write_imm = slot->write_imm;
        if (ubsocket_prof_enabled != 0) {
            slot->start_read_time = ubsocket_get_timeNs();
        }
        slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    }

    if (ubsocket_prof_enabled != 0) {
        auto used = ubsocket_get_timeNs() - prev_start_read_time;
        PROF_RECORD(_URMA_LARGE_DATA_PULL, used, true);
    }

    WriteImmData imm_data{write_imm};
    ResponseCtrlMessage(sock, POST_WRITE, imm_data.ubsocket.buffer_offset, 0);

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
        UBS_VLOG_ERR("zcopy read fd(%d) first addr: %p invalid", fd_, w.iov[0].iov_base);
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
        UBS_VLOG_ERR("zcopy read fd(%d) first addr: %p invalid, return 0", fd_, w.iov[0].iov_base);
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
    auto urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = EBADF;
        return -1;
    }

    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        errno = EINVAL;
        UBS_VLOG_TRACE("readv fd=%d invalid args iov=%p iovcnt=%d, return EINVAL", sock->Fd(), iov, iovcnt);
        return -1;
    }

    /* A non-blocking fd (or MSG_DONTWAIT) reports EAGAIN to the caller instead of waiting for data,
     * so the blocking loop below only runs for a blocking fd without MSG_DONTWAIT. */
    const bool shortReadAllowed = (flags & UBS_IO_FLAG_DONT_WAIT) != 0 || !SocketConnHelper::IsBlocking(fd_);

    BlockingWaiter waiter(urma_sock, BLOCKING_FLAG_READABLE, SO_RCVTIMEO);

    ssize_t result = -1;
    for (;;) {
        if (UNLIKELY(urma_sock->State() == SOCK_STAT_CLOSE)) {
            errno = EBADF;
            break;
        }

        const ssize_t ret = ReadVOnce(sock, iov, iovcnt, flags);
        if (shortReadAllowed) {
            result = ret;
            break;
        }
        if (ret >= 0) {
            result = ret;
            break;
        }
        if (errno != EAGAIN) {
            result = ret;
            break;
        }

        switch (waiter.Wait()) {
            case WaitOutcome::RETRY:
                continue;
            case WaitOutcome::LOCAL_CLOSED:
                errno = EBADF;
                break;
            case WaitOutcome::PEER_CLOSED:
                /* EOF/异常语义由 ReadVOnce 根据对端状态 (CLOSED/RESET) 判定 */
                continue;
            case WaitOutcome::TIMEOUT:
                break;
        }
        break;
    }

    /* timeout retry path (outside the for-loop to avoid re-entering the wait switch) */
    if (result < 0 && errno == EAGAIN && !shortReadAllowed) {
        const ssize_t last = ReadVOnce(sock, iov, iovcnt, flags);
        if (last >= 0 || errno != EAGAIN) {
            result = last;
        } else {
            UBS_VLOG_INFO("UrmaRxOps::ReadV fd=%d: SO_RCVTIMEO expired, final retry still EAGAIN", sock->Fd());
            errno = EAGAIN;
        }
    }

    if (result > 0 && GlobalSetting::UBS_TRACE_ENABLED) {
        SocketBasePtr sockptr = RefConvert<Socket, SocketBase>(sock);
        sockptr->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::RX_PACKET_COUNT, 1);
        sockptr->GetStatsMgr()->UpdateTraceStats(Statistics::StatsMgr::RX_BYTE_COUNT, result);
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
    if (imm_data.ubsocket.opcode == PRE_WRITE && (flags & UBS_IO_FLAG_USE_BRPC_BLOCK) == UBS_IO_FLAG_USE_BRPC_BLOCK) {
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
    auto urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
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

Result UrmaRxOps::ResponseCtrlMessage(const SocketPtr &sock, IOOpcode opcode, uint64_t offset, uint32_t flags) noexcept
{
    (void)flags;
    WriteImmData imm_data{opcode, offset};
    UrmaSocket *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    auto recv_offset = imm_data.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto resp = reinterpret_cast<UrmaCtrlMessage *>(urma_sock->recv_buf_addr_ + recv_offset);

    urma_sge_t src_sge;
    urma_sge_t dst_sge;
    uint32_t len = static_cast<uint32_t>(sizeof(UrmaMessageHead));
    len = URMA_ROUND_UP_TO_UNIT(len, UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    src_sge.addr = urma_sock->recv_buf_addr_ + recv_offset;
    src_sge.len = len;
    src_sge.tseg = urma_sock->local_ctrl_target_seg_;
    dst_sge.addr = urma_sock->rmt_send_buf_addr_ + recv_offset;
    dst_sge.len = len;
    dst_sge.tseg = urma_sock->remote_ctrl_target_seg_;

    urma_sg_t src_sg = {.sge = &src_sge, .num_sge = 1};
    urma_sg_t dst_sg = {.sge = &dst_sge, .num_sge = 1};

    urma_rw_wr_t rw = {.src = src_sg, .dst = dst_sg, .target_hint = 0, .notify_data = imm_data.data};
    UBS_VLOG_TRACE("urma sock(%d) resp(opcode:%hhu, offset:%lu, src_addr=%p, dst_addr=%p, len=%u)", urma_sock->Fd(),
                   opcode, recv_offset, src_sge.addr, dst_sge.addr, len);
    auto urma_ret = urma_sock->jetty_->PostWriteImm(rw, 0);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send resp write_imm(%u:%u) req_id(%lu) seq(%lu) return(%d)",
                   sock->Fd(), static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset), resp->head.request_id,
                   resp->head.sequence_no, urma_ret);
    if (urma_ret != URMA_SUCCESS) {
        UBS_SLOG_ERR("[URMA_API] Urma post write_imm for response: " << resp->head.request_id << " return "
                                                                     << urma_ret);
        return UBS_ERROR;
    }

    return UBS_OK;
}

Result UrmaRxOps::IssueReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm, DataSlot &slot) noexcept
{
    WriteImmData imm_data{write_imm};
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    auto offset = imm_data.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto req = reinterpret_cast<UrmaCtrlMessage *>(urma_sock->recv_buf_addr_ + offset);
    auto data_count = req->head.data_count;

    auto need_size = sizeof(UrmaMessageHead) + data_count * sizeof(PageBufferInMessage);
    need_size = URMA_ROUND_UP_TO_UNIT(need_size, UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);

    uint32_t total_bytes = 0;
    for (auto i = 0U; i < data_count; i++) {
        uint64_t entry_offset = offset + sizeof(UrmaMessageHead) + i * sizeof(PageBufferInMessage);
        auto *buf = reinterpret_cast<const PageBufferInMessage *>(urma_sock->recv_buf_addr_ + entry_offset);
        total_bytes += buf->size;
    }

    UBS_VLOG_TRACE("read data to block for socket(%d) seq(%lu) imm(%hhu, %lu) total size=%u", sock->Fd(), seq_no,
                   imm_data.ubsocket.opcode, imm_data.ubsocket.buffer_offset, total_bytes);
    PROF_START(__URMA_IMPORT_REMOTE_SEG);
    ImportRemoteSegments(sock, data_count, offset);
    PROF_END(__URMA_IMPORT_REMOTE_SEG, true);

    PROF_START(__URMA_ALLOC_READ_BLOCKS);
    auto *head_block = AllocBlocksForReq(total_bytes);
    PROF_END(__URMA_ALLOC_READ_BLOCKS, head_block != nullptr);
    if (UNLIKELY(head_block == nullptr)) {
        UBS_VLOG_ERR("socket(fd) allocate for seq(%lu) bytes(%u) allocate failed.", sock->Fd(), seq_no, total_bytes);
        return UBS_ERROR;
    }
    slot.data_block = head_block;

    const auto user_ctx = SenderCRContext{READ_DATA_REQUEST, seq_no, urma_sock->Fd(), urma_sock->CqeGeneration()}.value;
    auto allocator = UrmaBackend::Instance().GetAllocator();
    BuildReadWrCtx build_ctx{allocator, urma_sock, user_ctx};
    BuildReadWrs(data_count, offset, head_block, build_ctx);

    if (UNLIKELY(build_ctx.wrs.empty())) {
        UBS_VLOG_ERR("send request READ for socket(%d) seq_no(%lu) wrs is empty", sock->Fd(), seq_no);
        return UBS_ERROR;
    }

    urma_jfs_wr_t *bad_wr = nullptr;
    slot.start_read_time = ubsocket_get_timeNs();
    auto ret = urma_sock->jetty_->PostSendWr(&build_ctx.wrs[0], &bad_wr);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) one-side-re write_imm(%u:%u) req_id(%lu) seq(%lu) return(%d)",
                   sock->Fd(), static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset), req->head.request_id, req->head.sequence_no,
                   ret);
    if (ret != URMA_SUCCESS) {
        UBS_VLOG_ERR("send request READ for socket(%d) seq_no(%lu) failed: %d", sock->Fd(), seq_no, ret);
        ReleaseBlockInSlot(slot);
        return UBS_ERROR;
    }

    slot.rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    UBS_VLOG_TRACE("socket(%d) send read data to blocks request for seq(%lu) success.", sock->Fd(), seq_no);
    return UBS_OK;
}

Block *UrmaRxOps::AllocBlocksForReq(uint32_t total_bytes) noexcept
{
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto block_size = allocator->get_mini_block_size();
    auto block_capacity = static_cast<uint32_t>(block_size - sizeof(Block));
    auto block_count = static_cast<uint16_t>((total_bytes + block_capacity - 1) / block_capacity);

    allocator::FixedLinkedBlock *mini_block_head = nullptr;
    if (UNLIKELY(!allocator->multi_allocate(block_count, mini_block_head) || mini_block_head == nullptr)) {
        UBS_VLOG_ERR("allocate for bytes(%u) block_count(%hu) failed.", total_bytes, block_count);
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

void UrmaRxOps::BuildReadWrs(uint32_t data_count, uint64_t msg_offset, Block *head_block, BuildReadWrCtx &ctx) noexcept
{
    size_t remote_idx = 0;
    uint32_t remote_offset = 0;
    Block *local_block = head_block;
    uint32_t local_offset = 0;

    uint32_t common_complete_enable = 0;
    while (remote_idx < data_count && local_block != nullptr) {
        uint64_t entry_offset = msg_offset + sizeof(UrmaMessageHead) + remote_idx * sizeof(PageBufferInMessage);
        const auto *buf = reinterpret_cast<const PageBufferInMessage *>(ctx.urma_sock->recv_buf_addr_ + entry_offset);
        uint32_t remote_remain = buf->size - remote_offset;
        uint32_t local_remain = local_block->cap - local_offset;
        uint32_t seg_size = std::min(remote_remain, local_remain);

        ctx.src_sges.emplace_back();
        ctx.dst_sges.emplace_back();
        auto &src_sge = ctx.src_sges.back();
        auto &dst_sge = ctx.dst_sges.back();

        src_sge.addr = buf->addr + remote_offset;
        src_sge.len = seg_size;
        src_sge.tseg = ctx.allocator->get_remote_target_seg(ctx.urma_sock->remote_target_segs_, buf->addr);
        if (UNLIKELY(src_sge.tseg == nullptr)) {
            auto *remote_segs = ctx.urma_sock->remote_target_segs_.Get();
            UBS_SLOG_ERR("BuildReadWrs: remote target seg is null, remote_offset="
                         << remote_offset << " segs_size=" << std::dec
                         << (remote_segs != nullptr ? remote_segs->remote_target_segs_.size() : 0U));
            ctx.wrs.clear();
            return;
        }

        dst_sge.addr = reinterpret_cast<uintptr_t>(local_block->data) + local_offset;
        dst_sge.len = seg_size;
        dst_sge.tseg = ctx.allocator->get_local_target_seg(ctx.urma_sock->GetContext(),
                                                           reinterpret_cast<uintptr_t>(local_block->data));

        urma_jfs_wr_t wr = {};
        wr.opcode = URMA_OPC_READ;
        wr.user_ctx = 0;
        wr.flag.bs.complete_enable = common_complete_enable;
        ctx.wrs.push_back(wr);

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

void UrmaRxOps::ImportRemoteSegments(const SocketPtr &sock, uint32_t data_count, uint64_t offset) noexcept
{
    auto urma_socket = static_cast<UrmaSocket *>(sock.Get());
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto remote_segs = urma_socket->remote_target_segs_;
    for (auto i = 0U; i < data_count; i++) {
        uint64_t entry_offset = offset + sizeof(UrmaMessageHead) + i * sizeof(PageBufferInMessage);
        const auto *buf = reinterpret_cast<const PageBufferInMessage *>(urma_socket->recv_buf_addr_ + entry_offset);
        auto ret = allocator->store_remote_target_seg(urma_socket->context_, remote_segs, urma_socket->peer_node_.eid,
                                                      urma_socket->remote_uasid_, buf->addr, buf->flags);
        if (UNLIKELY(ret != UBS_OK)) {
            UBS_SLOG_ERR("ImportRemoteSegments: store remote target seg failed, flags=" << std::dec << buf->flags);
            return;
        }
    }
}

Result UrmaRxOps::IssueComposeReadRequest(const SocketPtr &sock, uint64_t seq_no, uint64_t write_imm,
                                          DataSlot &slot) noexcept
{
    WriteImmData imm_data{write_imm};
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const auto offset = imm_data.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    if (UNLIKELY(offset + sizeof(UrmaMessageHead) > urma_sock->recv_buf_size_)) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) invalid ctrl offset(%lu)", sock->Fd(), seq_no,
                     static_cast<unsigned long>(offset));
        return UBS_ERROR;
    }
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    auto res = ParseComposeSlices(sock, urma_sock, seq_no, offset, parsed, total_logical);
    if (UNLIKELY(res != UBS_OK)) {
        return res;
    }

    std::vector<ComposePtrSliceInfo> ptr_slices;
    res = MaterializeComposePayload(sock, seq_no, slot, parsed, total_logical, ptr_slices);
    if (UNLIKELY(res != UBS_OK)) {
        return res;
    }

    if (ptr_slices.empty()) {
        /* 全部是内联小段：已物化到本地 block，直接回 POST_WRITE 并置为可读 */
        ResponseCtrlMessage(sock, POST_WRITE, imm_data.ubsocket.buffer_offset, 0);
        SpinGuard guard(&slot_lock_);
        slot.rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
        return UBS_OK;
    }
    return PostComposeReads(sock, seq_no, urma_sock, slot, ptr_slices);
}

Result UrmaRxOps::ParseComposeSlices(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t offset,
                                     std::vector<ComposeParsedSlice> &parsed, size_t &total_logical) noexcept
{
    const auto *recv_base = reinterpret_cast<const uint8_t *>(urma_sock->recv_buf_addr_);
    const auto *head = reinterpret_cast<const UrmaMessageHead *>(recv_base + offset);
    const uint32_t msg_size = head->message_size;
    if (UNLIKELY(msg_size < sizeof(UrmaMessageHead) || offset + msg_size > urma_sock->recv_buf_size_)) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) invalid message size(%u) at offset(%lu), recv buf size(%lu)",
                     sock->Fd(), seq_no, msg_size, static_cast<unsigned long>(offset),
                     static_cast<unsigned long>(urma_sock->recv_buf_size_));
        return UBS_ERROR;
    }
    if (UNLIKELY(!ParseComposeChain(recv_base, urma_sock->recv_buf_size_, offset, msg_size, head->data_count, parsed,
                                    total_logical))) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) parse slice chain failed", sock->Fd(), seq_no);
        return UBS_ERROR;
    }
    if (UNLIKELY(parsed.empty())) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) has no slice", sock->Fd(), seq_no);
        return UBS_ERROR;
    }
    return UBS_OK;
}

Result UrmaRxOps::MaterializeComposePayload(const SocketPtr &sock, uint64_t seq_no, DataSlot &slot,
                                            const std::vector<ComposeParsedSlice> &parsed, size_t total_logical,
                                            std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept
{
    if (UNLIKELY(total_logical == 0 || total_logical > URMA_COMPOSE_MAX_LOGICAL_BYTES)) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) invalid logical payload(%zu)", sock->Fd(), seq_no, total_logical);
        return UBS_ERROR;
    }
    /* 把整条逻辑载荷物化到本地 block 链：小段立即从 recv_buf 拷入，大段稍后由 RDMA READ 写入
     * 对应的逻辑偏移。这样 POST_WRITE 可以在 READ 完成时立即回，不必等应用消费掉内联小段。 */
    auto *head_block = AllocBlocksForReq(static_cast<uint32_t>(total_logical));
    if (UNLIKELY(head_block == nullptr)) {
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) allocate(%zu) failed", sock->Fd(), seq_no, total_logical);
        return UBS_ERROR;
    }
    slot.data_block = head_block;

    for (const auto &slice : parsed) {
        if (slice.type == COMPOSE_SLICE_DATA) {
            if (UNLIKELY(!CopyIntoBlockChain(head_block, slice.logical_offset, slice.inline_data, slice.size))) {
                ReleaseBlockInSlot(slot);
                UBS_VLOG_ERR("socket(%d) compose seq(%lu) copy inline slice failed", sock->Fd(), seq_no);
                return UBS_ERROR;
            }
        } else {
            ptr_slices.push_back({slice.addr, slice.size, slice.flags, slice.logical_offset});
        }
    }
    return UBS_OK;
}

Result UrmaRxOps::PostComposeReads(const SocketPtr &sock, uint64_t seq_no, UrmaSocket *urma_sock, DataSlot &slot,
                                   const std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept
{
    ImportComposeRemoteSegments(sock, ptr_slices);
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto *remote_segs = urma_sock->remote_target_segs_.Get();
    if (UNLIKELY(remote_segs == nullptr)) {
        ReleaseBlockInSlot(slot);
        return UBS_ERROR;
    }
    const auto user_ctx = SenderCRContext{READ_DATA_REQUEST, seq_no, urma_sock->Fd(), urma_sock->CqeGeneration()}.value;
    BuildReadWrCtx build_ctx{allocator, urma_sock, user_ctx};
    BuildComposeReadWrs(ptr_slices, slot.data_block, build_ctx);
    if (UNLIKELY(build_ctx.wrs.empty())) {
        ReleaseBlockInSlot(slot);
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) build read wrs failed", sock->Fd(), seq_no);
        return UBS_ERROR;
    }

    urma_jfs_wr_t *bad_wr = nullptr;
    slot.start_read_time = ubsocket_get_timeNs();
    auto ret = urma_sock->jetty_->PostSendWr(&build_ctx.wrs[0], &bad_wr);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        ReleaseBlockInSlot(slot);
        UBS_VLOG_ERR("socket(%d) compose seq(%lu) post read failed: %d", sock->Fd(), seq_no, ret);
        return UBS_ERROR;
    }
    SpinGuard guard(&slot_lock_);
    slot.rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    return UBS_OK;
}

void UrmaRxOps::BuildComposeReadWrs(const std::vector<ComposePtrSliceInfo> &ptr_slices, Block *head_block,
                                    BuildReadWrCtx &ctx) noexcept
{
    Block *local_block = head_block;
    size_t block_start = 0; /* logical offset of local_block's first byte */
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
            src.tseg = ctx.allocator->get_remote_target_seg(ctx.urma_sock->remote_target_segs_, slice.addr);
            if (UNLIKELY(src.tseg == nullptr)) {
                ctx.wrs.clear();
                return;
            }
            dst.addr = reinterpret_cast<uintptr_t>(local_block->data) + in_block;
            dst.len = static_cast<uint32_t>(n);
            dst.tseg = ctx.allocator->get_local_target_seg(ctx.urma_sock->GetContext(),
                                                           reinterpret_cast<uintptr_t>(local_block->data));
            urma_jfs_wr_t wr = {};
            wr.opcode = URMA_OPC_READ;
            wr.user_ctx = 0;
            wr.flag.bs.complete_enable = 0;
            ctx.wrs.push_back(wr);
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

void UrmaRxOps::ImportComposeRemoteSegments(const SocketPtr &sock,
                                            const std::vector<ComposePtrSliceInfo> &ptr_slices) noexcept
{
    auto urma_socket = static_cast<UrmaSocket *>(sock.Get());
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto remote_segs = urma_socket->remote_target_segs_;
    for (const auto &slice : ptr_slices) {
        auto ret = allocator->store_remote_target_seg(urma_socket->context_, remote_segs, urma_socket->peer_node_.eid,
                                                      urma_socket->remote_uasid_, slice.addr, slice.flags);
        if (UNLIKELY(ret != UBS_OK)) {
            UBS_SLOG_ERR("ImportComposeRemoteSegments: store remote target seg failed, flags=" << std::dec
                                                                                               << slice.flags);
            return;
        }
    }
}

bool UrmaRxOps::ConsumeBlockData(const SocketPtr &sock, DataSlot &slot, IovWriter &w, uint32_t flags) noexcept
{
    WriteImmData imm_data{slot.write_imm};
    auto seq = slot.seq_no;

    Block *block = slot.data_block;
    if (UNLIKELY(block == nullptr)) {
        UBS_VLOG_ERR("readv fd=%d pre_write seq=%lu data_block is null", sock->Fd(), seq);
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
    WriteImmData imm_data{slot.write_imm};
    auto seq = slot.seq_no;
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());

    auto recv_offset = imm_data.ubsocket.buffer_offset * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto req = reinterpret_cast<UrmaCtrlMessage *>(urma_sock->recv_buf_addr_ + recv_offset);
    auto body_start = recv_offset + URMA_INLINE_MESSAGE_CTRL_COST;
    auto available = static_cast<size_t>(req->head.data_count) - consume_offset_;

    size_t copied = 0;
    while (w.idx < w.iovcnt && copied < available) {
        auto iov_remain = static_cast<size_t>(w.iov[w.idx].iov_len) - w.offset;
        auto copy_len = std::min(iov_remain, available - copied);
        auto *iov_dst = static_cast<uint8_t *>(w.iov[w.idx].iov_base) + w.offset;
        auto read_offset = body_start + consume_offset_ + copied;
        auto *src_base = reinterpret_cast<uint8_t *>(urma_sock->recv_buf_addr_);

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
        ResponseCtrlMessage(sock, WRITE_IN_BAND_ACK, imm_data.ubsocket.buffer_offset, flags);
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

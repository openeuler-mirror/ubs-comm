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
#include "urma_data_tx_ops.h"

#include <algorithm>
#include <cstring>

#include "fc/urma_fc_tx_credit_limiter.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_data_tx_preprocess.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* POSIX: once bytes are committed, report them instead of the failure. */
ssize_t BytesWrittenOrError(size_t done) noexcept
{
    return done > 0 ? static_cast<ssize_t>(done) : -1;
}

/* Payload bytes the peer will RDMA READ for one batch; the same amount its block_ref lengths
 * return to the gate on ack. LARGE carries every byte, COMPOSE only its pointer slices (tiny
 * slices are copied inline), INLINE nothing. */
uint64_t CreditBytesOf(const TxBatch &batch, const struct iovec *iov, int count) noexcept
{
    if (batch.type == TxBatchType::LARGE) {
        return batch.bytes;
    }
    if (batch.type != TxBatchType::COMPOSE) {
        return 0;
    }
    uint64_t bytes = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len > URMA_COMPOSE_TINY_IO_MAX) {
            bytes += iov[i].iov_len;
        }
    }
    return bytes;
}

/* ---- COMPOSE send-side encoding helpers ---- */

struct ComposePrevSlice {
    bool valid;
    bool small;
    uint32_t offset;
    uint32_t size;
    uint64_t addr;
};

struct ComposeEncodeCtx {
    char *dst;
    char *p;
    UrmaMessageHead *head;
    UrmaIoBufferPool *allocator;
    UrmaContextPtr socket_ctx;
    std::vector<BlockRef> *block_refs;
    uint32_t large_idx = 0;
    bool first = true;
    ComposePrevSlice prev{false, false, 0, 0, 0};
};

void PatchPrevComposeSlice(ComposeEncodeCtx &c, uint8_t next_type) noexcept
{
    if (!c.prev.valid) {
        return;
    }
    char *const at = c.dst + c.prev.offset;
    if (c.prev.small) {
        ComposeDataSlice slice{};
        slice.size = static_cast<uint16_t>(c.prev.size);
        slice.next_slice_type = next_type;
        memcpy(at, &slice, sizeof(ComposeDataSlice));
    } else {
        ComposePtrSlice slice{};
        slice.addr = c.prev.addr;
        slice.size = c.prev.size;
        slice.next_slice_type = next_type;
        memcpy(at, &slice, sizeof(slice));
    }
    c.prev.valid = false;
}

void EncodeComposeDataSlice(ComposeEncodeCtx &c, const struct iovec &v) noexcept
{
    const size_t len = v.iov_len;
    const uint32_t offset = static_cast<uint32_t>(c.p - c.dst);
    PatchPrevComposeSlice(c, COMPOSE_SLICE_DATA);
    if (c.first) {
        c.head->first_slice_type = COMPOSE_SLICE_DATA;
        c.first = false;
    }
    ComposeDataSlice slice{};
    slice.size = static_cast<uint16_t>(len);
    slice.next_slice_type = COMPOSE_SLICE_END;
    memcpy(c.p, &slice, sizeof(ComposeDataSlice));
    memcpy(c.p + sizeof(ComposeDataSlice), v.iov_base, len);
    c.p += sizeof(ComposeDataSlice) + len;
    c.prev = ComposePrevSlice{true, true, offset, static_cast<uint32_t>(len), 0};
}

bool EncodeComposePtrSlice(ComposeEncodeCtx &c, const struct iovec &v) noexcept
{
    const size_t len = v.iov_len;
    const uint32_t offset = static_cast<uint32_t>(c.p - c.dst);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(v.iov_base);
    const uintptr_t block_head = c.allocator->get_mini_block_head(addr);
    auto *local_seg = c.allocator->get_local_target_seg(c.socket_ctx, addr);
    if (UNLIKELY(block_head == 0 || local_seg == nullptr)) {
        return false;
    }
    PatchPrevComposeSlice(c, COMPOSE_SLICE_PTR);
    if (c.first) {
        c.head->first_slice_type = COMPOSE_SLICE_PTR;
        c.first = false;
    }
    ComposePtrSlice slice{};
    slice.addr = addr;
    slice.size = static_cast<uint32_t>(len);
    slice.next_slice_type = COMPOSE_SLICE_END;
    memcpy(c.p, &slice, sizeof(slice));
    c.p += sizeof(slice);
    BlockRef &ref = (*c.block_refs)[c.large_idx];
    ref.block = reinterpret_cast<Block *>(block_head);
    ref.offset = static_cast<uint32_t>(addr - (block_head + sizeof(Block)));
    ref.length = static_cast<uint32_t>(len);
    ++c.large_idx;
    c.prev = ComposePrevSlice{true, false, offset, static_cast<uint32_t>(len), addr};
    return true;
}

bool EncodeComposeSlices(ComposeEncodeCtx &c, const struct iovec *iov, int iovcnt) noexcept
{
    for (int i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len <= URMA_COMPOSE_TINY_IO_MAX) {
            EncodeComposeDataSlice(c, iov[i]);
        } else if (UNLIKELY(!EncodeComposePtrSlice(c, iov[i]))) {
            return false;
        }
    }
    return true;
}

void SetupComposeHead(UrmaMessageHead *head, uint64_t seq_no, size_t alloc_size, int slice_count) noexcept
{
    head->sequence_no = static_cast<uint32_t>(seq_no);
    head->data_offset = 0;
    head->opcode = static_cast<uint32_t>(PRE_WRITE_COMPOSE);
    head->ms_ctx = PackMessageSizeUserCtx(static_cast<uint32_t>(alloc_size), 0);
    head->data_count = static_cast<uint32_t>(slice_count);
    head->first_slice_type = COMPOSE_SLICE_DATA;
}

void FinalizeComposeBlockRefs(std::vector<BlockRef> *&refs_ptr, std::vector<BlockRef> &refs, uint32_t large_idx,
                              UrmaMessageHead *head) noexcept
{
    if (large_idx == 0) {
        delete refs_ptr;
        refs_ptr = nullptr;
        /* All-inline compose carries no refs: stamp the in-flight sentinel or
         * ValidateAckSlot would treat the 0 slot head as idle and drop the ack */
        head->user_ctx = URMA_INLINE_USER_CTX_SENTINEL;
        return;
    }
    refs.resize(large_idx);
    /* compose data message: release-write the whole message_size+user_ctx word (real pointer);
     * once the poller acquire-reads a non-empty value it must also see the matching seq */
    __atomic_store_n(&head->ms_ctx, PackMessageSizeUserCtx(head->message_size, reinterpret_cast<uintptr_t>(refs_ptr)),
                     __ATOMIC_RELEASE);
    for (auto &ref : refs) {
        ref.block->IncRef();
    }
}

} // namespace

int UrmaTxOps::MakeIovRange(const struct iovec *iov, int iovcnt, size_t skip, size_t len, struct iovec *out,
                            int max_out) noexcept
{
    if (UNLIKELY(iov == nullptr || iovcnt <= 0 || len == 0 || out == nullptr || max_out <= 0)) {
        return 0;
    }

    const size_t range_end = skip + len;
    size_t valid_offset = 0;
    int count = 0;
    for (int i = 0; i < iovcnt && valid_offset < range_end && count < max_out; ++i) {
        const size_t segEnd = valid_offset + iov[i].iov_len;
        const size_t begin = std::max(valid_offset, skip);
        const size_t end = std::min(segEnd, range_end);
        if (begin < end) {
            out[count].iov_base = static_cast<char *>(iov[i].iov_base) + (begin - valid_offset);
            out[count].iov_len = end - begin;
            ++count;
        }
        valid_offset = segEnd;
    }
    return count;
}

ssize_t UrmaTxOps::WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept
{
    auto urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }

    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        return 0; /* POSIX: writev() without data returns 0 */
    }

    auto &pre_proc = DataTxPreprocess::GetInstance();
    const bool need_block_refs = (flags & UBS_IO_FLAG_USE_BRPC_BLOCK) == UBS_IO_FLAG_USE_BRPC_BLOCK;
    if (UNLIKELY(!pre_proc.Prepare(iov, iovcnt, need_block_refs))) {
        errno = EINVAL;
        return -1;
    }
    if (!pre_proc.all_in_range) {
        flags &= ~UBS_IO_FLAG_USE_BRPC_BLOCK;
    }

    return WriteVOnce(sock, pre_proc.real_iov, pre_proc.real_iov_cnt, flags);
}

ssize_t UrmaTxOps::WriteVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept
{
    /* DataTxPreprocess already produced the valid-byte total and size mix; here we only build the
     * batch plan (one traversal). The plan container is ThreadLocal, zero heap allocation. */
    TxPlan &plan = TxPlan::Local();
    auto &pre = DataTxPreprocess::GetInstance();
    TxPlanBuilder *builder = plan_builder_;
    if (UNLIKELY(UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::AUTO)) {
        builder = SelectTxPlanBuilder(pre.tiny_iov_cnt, pre.small_iov_cnt, pre.medium_iov_cnt,
                                      static_cast<size_t>(pre.real_iov_cnt));
    }
    if (UNLIKELY(!builder->Build(iov, iovcnt, plan))) {
        /* A builder that cannot handle this input falls back to the threshold strategy. */
        if (UNLIKELY(builder == &ThresholdTxPlanBuilder::Instance() ||
                     !ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan))) {
            UBS_VLOG_ERR("writev on urma socket(%d) iovcnt(%d) failed to build tx plan", sock->Fd(), iovcnt);
            errno = EINVAL; /* plan build rejected the input */
            return -1;
        }
    }

    /* Builders that rewrite the caller's list (Merge) put the coalesced entries into
     * plan.merged_iovs (merged_count > 0) and their batches index that view; the threshold builder
     * plans the caller's array as-is (merged_count == 0). */
#if UBS_ENABLE_MERGE_TX_PLAN
    const struct iovec *plan_iov = (plan.merged_count > 0) ? plan.merged_iovs : iov;
    UBS_VLOG_TRACE("writev on urma socket(%d) iovcnt=%d, merged=%d, bytes=%zu, batches=%d, flag=%x", sock->Fd(), iovcnt,
                   plan.merged_count, plan.total_bytes, plan.count, flags);
#else
    const struct iovec *plan_iov = iov;
    UBS_VLOG_TRACE("writev on urma socket(%d) iovcnt=%d, bytes=%zu, batches=%d, flag=%x", sock->Fd(), iovcnt,
                   plan.total_bytes, plan.count, flags);
#endif
    if (UNLIKELY(plan.total_bytes == 0)) {
        return 0;
    }

    /* 对端已终结 (收到 CLOSE / 连接级错误) — 对端传输资源随后销毁, 写不可达, 立即 EPIPE。
     * 不单独依赖 IsClosed()(HUP 位) 间接判断, 避免 HUP 注入源变化时此处静默失效; IsClosed() 作为兜底保留。 */
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (UNLIKELY(urma_sock->State() == SOCK_STAT_CLOSE || urma_sock->IsPeerClosed() || urma_sock->IsPeerReset() ||
                 urma_sock->IsClosed())) {
        if (UNLIKELY(urma_sock->IsPeerReset())) {
            /* 连接级错误 CQE：异常断开，保留 ERR */
            UBS_VLOG_ERR("writev on reset urma socket(%d), return EPIPE", sock->Fd());
        } else {
            /* 对端 CLOSE / HUP：正常收尾，降级避免刷屏 */
            UBS_VLOG_TRACE("writev on closed urma socket(%d), return EPIPE", sock->Fd());
        }
        errno = EPIPE;
        return -1;
    }

    /* 本端 SHUT_WR — 后续 writev 返回 -1/EPIPE */
    if (UNLIKELY(urma_sock->IsWriteShutdown())) {
        UBS_VLOG_ERR("writev on write-shutdown urma socket(%d), return EPIPE", sock->Fd());
        errno = EPIPE;
        return -1;
    }

    /* Execute batch by batch per the plan: an all-small-packet send naturally degenerates into a
     * single INLINE batch, sharing the same executor with split cases; the receiver gets data
     * per batch and send_buf slots are freed by per-batch acks, avoiding first-message latency
     * dragged by a whole-list pull and long occupation of the send ring */
    bool credit_denied = false;
    const ssize_t ret = ExecuteTxPlan(sock, plan_iov, plan, flags, credit_denied);

    if (ret > 0) {
        urma_sock->GetStatistics().UpdateStats(StatCounters::TX_BYTE_COUNT, ret);
    } else if (ret == 0 && credit_denied) {
        /* Nothing committed: the plan opens with a credit-requiring batch. The socket is parked
         * in the gate's wait table with this batch's demand, so the matched wake is the wakeup
         * source: clear the EPOLLOUT reach bit but do NOT refill it through Writable() -
         * CanAcquire(1) reports "writable" while the pool holds fewer bytes than this batch
         * needs, and the refill makes level-triggered epoll spin on the deny loop (review
         * B3-01/S2). Concurrent send-buf releases re-arm the bit on their own. */
        auto *blocked_sock = static_cast<UrmaSocket *>(sock.Get());
        (void)blocked_sock->FetchAndReachEpollEvents(EPOLLOUT);
        errno = EAGAIN;
        return -1;
    }
    return ret;
}

Result UrmaTxOps::Flush(const SocketPtr &sock, uint32_t flags) noexcept
{
    (void)sock;
    (void)flags;
    return UBS_OK;
}

Result UrmaTxOps::TriggerPollOut(const SocketPtr &sock, uint32_t flags) noexcept
{
    (void)sock;
    (void)flags;
    return UBS_OK;
}

bool UrmaTxOps::Writable(const SocketPtr &sock) noexcept
{
    /* here we already hold the reference by input param, use raw pointer directly,
     * to avoid increase and def ref */
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    /* A send_buf slot is not enough: the TX gate must also admit READ payload, otherwise the
     * writer would be woken, allocate, and fail admission again (busy EPOLLOUT loop). */
    if (!UrmaFcTxCreditLimiter::Instance().CanAcquire(1)) {
        return false;
    }
    auto *send_ctx = urma_sock->SendCtx();
    if (UNLIKELY(send_ctx == nullptr || send_ctx->buf == nullptr)) {
        /* First write lazily allocates the send ring; a reclaimed ring is likewise writable. */
        return true;
    }
    return send_ctx->buf->Available() >= UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
}

void UrmaTxOps::CopyFromIovToSendBuf(const struct iovec *iov, int iovcnt, const std::vector<urma_sge_t> &dest) noexcept
{
    size_t iov_idx = 0;
    size_t iov_offset = 0;
    const size_t count = static_cast<size_t>(iovcnt);

    for (size_t d = 0; d < dest.size() && iov_idx < count; d++) {
        char *dst = reinterpret_cast<char *>(dest[d].addr);
        auto seg_capacity = dest[d].len;
        size_t seg_copied = 0;

        while (iov_idx < count && seg_copied < seg_capacity) {
            size_t remaining = iov[iov_idx].iov_len - iov_offset;
            size_t n = std::min(remaining, seg_capacity - seg_copied);
            memcpy(dst + seg_copied, static_cast<const char *>(iov[iov_idx].iov_base) + iov_offset, n);
            seg_copied += n;
            iov_offset += n;
            if (iov_offset >= iov[iov_idx].iov_len) {
                iov_idx++;
                iov_offset = 0;
            }
        }
    }
}

void UrmaTxOps::SetupSgeContext(const UrmaSocketPtr &sock, uint64_t buf_offset, uint64_t alloc_size,
                                SgeContext &ctx) noexcept
{
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    auto *send_ctx = urma_sock->SendCtx();
    ctx.src_sges.resize(1);
    ctx.dst_sges.resize(1);
    ctx.src_sges[0].addr = send_ctx->addr + buf_offset;
    ctx.src_sges[0].len = static_cast<uint32_t>(alloc_size);
    ctx.src_sges[0].tseg = (send_ctx->seg != nullptr) ? send_ctx->seg : sock->SendSeg();
    ctx.dst_sges[0].addr = sock->rmt_recv_buf_addr_ + buf_offset;
    ctx.dst_sges[0].len = static_cast<uint32_t>(alloc_size);
    ctx.dst_sges[0].tseg = nullptr;
    ctx.dst_sges[0].user_tseg = &urma_sock->remote_user_tseg;

    ctx.src_sg = {.sge = ctx.src_sges.data(), .num_sge = 1};
    ctx.dst_sg = {.sge = ctx.dst_sges.data(), .num_sge = 1};
}

ssize_t UrmaTxOps::WriteInline(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total,
                               uint32_t flags) noexcept
{
    /* here we already hold the reference by input param, use raw pointer directly,
     * to avoid increase and def ref */
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    SendBufCtx *send_ctx;
    if (UNLIKELY(!urma_sock->EnsureSendBuf(send_ctx))) {
        errno = ENOTCONN;
        return -1;
    }

    const uint32_t unit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto min_bytes = URMA_ROUND_UP_TO_UNIT(URMA_INLINE_MESSAGE_CTRL_COST + 1UL, unit);
    auto max_bytes = URMA_ROUND_UP_TO_UNIT(URMA_INLINE_MESSAGE_CTRL_COST + total, unit);
    uint64_t buf_offset = 0;
    auto real_size = send_ctx->buf->Allocate(min_bytes, max_bytes, buf_offset);
    if (real_size < min_bytes) {
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    /* The best-effort block may be too small for header + payload: send the prefix that fits and
     * keep head.data_count equal to it, otherwise the peer reads bytes that were never written. */
    const size_t payload_capacity = static_cast<size_t>(real_size) - URMA_INLINE_MESSAGE_CTRL_COST;
    const size_t payload_len = (total < payload_capacity) ? total : payload_capacity;
    if (UNLIKELY(payload_len == 0)) {
        /* no message is written to this slot: stamp an idle head over whatever the
         * slot holds (a previous message's head, incl. a deleted block_refs pointer
         * that must never survive as user_ctx) before parking the deferred node */
        auto *head = reinterpret_cast<UrmaMessageHead *>(send_ctx->addr + buf_offset);
        head->ms_ctx = PackMessageSizeUserCtx(static_cast<uint16_t>(real_size), 0);
        send_ctx->buf->DeferRelease(buf_offset, real_size);
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    UrmaCtrlMessage ctrl_message;
    auto seq_no = __atomic_fetch_add(&seq_gen_, 1U, __ATOMIC_RELAXED);
    ctrl_message.head.sequence_no = static_cast<uint32_t>(seq_no);
    ctrl_message.head.opcode = static_cast<uint32_t>(WRITE_IN_BAND);
    ctrl_message.head.data_count = static_cast<uint32_t>(payload_len);
    /* message_size + user_ctx packed in one word; inline/ctrl carry no block_refs, so the
     * in-flight flag is the sentinel value (only null-checked, never dereferenced) */
    ctrl_message.head.ms_ctx = PackMessageSizeUserCtx(real_size, URMA_INLINE_USER_CTX_SENTINEL);
    UBS_VLOG_TRACE("ctl_msg(seq_no=%lx, msg_size=%hu, body_size=%u",
                   static_cast<unsigned long>(ctrl_message.head.sequence_no), ctrl_message.head.message_size,
                   static_cast<unsigned>(ctrl_message.head.data_count));

    /* Fixed-capacity stack buffer: avoid a per-send heap allocation on the small-IO hot path. */
    struct iovec data_iov[UrmaSetting::MAX_TX_IOV_CNT + 1U];
    int data_cnt = 0;
    data_iov[data_cnt].iov_base = reinterpret_cast<char *>(&ctrl_message);
    data_iov[data_cnt].iov_len = URMA_INLINE_MESSAGE_CTRL_COST;
    ++data_cnt;
    if (LIKELY(payload_len == total)) {
        /* Whole batch fits: the preprocessed list has no null/empty entries, so use it directly. */
        for (int i = 0; i < iovcnt; ++i) {
            data_iov[data_cnt++] = iov[i];
        }
    } else {
        data_cnt += MakeIovRange(iov, iovcnt, 0, payload_len, data_iov + data_cnt,
                                 static_cast<int>(UrmaSetting::MAX_TX_IOV_CNT + 1U) - data_cnt);
    }

    SgeContext ctx;
    SetupSgeContext(urma_sock, buf_offset, real_size, ctx);
    PROF_START(URMA_INLINE_MEM_CPY);
    CopyFromIovToSendBuf(data_iov, data_cnt, ctx.src_sges);
    PROF_END(URMA_INLINE_MEM_CPY, true);

    WriteImmData imm_data{WRITE_IN_BAND, buf_offset / unit};
    urma_rw_wr_t rw = {.src = ctx.src_sg, .dst = ctx.dst_sg, .target_hint = 0, .notify_data = imm_data.data};

    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, fd_, urma_sock->CqeGeneration()}.value;
    auto req = (UrmaCtrlMessage *)(ctx.src_sges[0].addr);
    req->head.trace_time = ubsocket_get_timeNs();

    if (UNLIKELY(rw.dst.sge->user_tseg->token_id == 0)) {
        UBS_VLOG_ERR("PostWriteImm WRITE_IN_BAND remote dst token_id=0 fd=%d seq=%lu addr=0x%lx len=%u user_ctx=0x%lx",
                     fd_, seq_no, rw.dst.sge->addr, rw.dst.sge->len, user_ctx);
    }
    auto urma_ret =
        urma_sock->jetty_->PostWriteImm(rw, user_ctx, seq_no % (urma_sock->CalcJfsDepth() / 4) == 0 ? 1 : 0);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send req write_imm(%u:%u) seq(%lu) return(%d)", sock->Fd(),
                   static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset),
                   static_cast<unsigned long>(req->head.sequence_no), urma_ret);
    if (urma_ret != URMA_SUCCESS) {
        /* Clear the in-flight flag before Release: a stale sentinel value left behind
         * after slot reuse would fool the ack's null-check */
        req->head.user_ctx = 0;
        send_ctx->buf->DeferRelease(buf_offset, real_size);
        UBS_SLOG_ERR("[URMA_API] Urma post write_imm for seq_no: " << seq_no << " return " << urma_ret);
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    /* POSIX: report the payload bytes committed, not the padded block. */
    urma_sock->GetStatistics().UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    return static_cast<ssize_t>(payload_len);
}

void UrmaTxOps::ClearWritableIfBlocked(const SocketPtr &sock) noexcept
{
    auto urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (urma_sock == nullptr) {
        return;
    }
    /* Clear bit first, then re-check and refill: prevents lost wakeup race with NotifyWritabl */
    urma_sock->FetchAndReachEpollEvents(EPOLLOUT);
    if (Writable(sock)) {
        (void)urma_sock->NotifyWritable();
    }
}

void UrmaTxOps::FillBlockRefs(const struct iovec *iov, int iovcnt, std::vector<BlockRef> &block_refs) noexcept
{
    auto &pre = DataTxPreprocess::GetInstance();
    if (pre.block_refs_valid && iov != nullptr) {
        /* Fast path: `iov` is a contiguous slice of the preprocessed real_iov whose BlockRefs were
         * cached by Prepare; no per-iov get_mini_block_head traversal is needed. */
        const uintptr_t base = reinterpret_cast<uintptr_t>(pre.real_iov);
        const uintptr_t end = reinterpret_cast<uintptr_t>(pre.real_iov + pre.real_iov_cnt);
        const uintptr_t p = reinterpret_cast<uintptr_t>(iov);
        const uintptr_t p_end = p + static_cast<uintptr_t>(iovcnt) * sizeof(struct iovec);
        if (p >= base && p < end && p_end <= end) {
            const size_t idx = (p - base) / sizeof(struct iovec);
            block_refs.assign(pre.block_refs + idx, pre.block_refs + idx + static_cast<size_t>(iovcnt));
            return;
        }
    }
    /* Fallback (rare: a sliced remainder view): derive the refs from the addresses. */
    auto *allocator = pre.pool;
    if (UNLIKELY(allocator == nullptr)) {
        allocator = UrmaBackend::Instance().GetAllocator();
    }
    block_refs.resize(static_cast<size_t>(iovcnt));
    for (int i = 0; i < iovcnt; i++) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[i].iov_base);
        const uintptr_t block_head = allocator->get_mini_block_head(addr);
        block_refs[i].block = reinterpret_cast<Block *>(block_head);
        block_refs[i].offset = static_cast<uint32_t>(addr - (block_head + sizeof(Block)));
        block_refs[i].length = static_cast<uint32_t>(iov[i].iov_len);
    }
}

ssize_t UrmaTxOps::WriteZeroCopy(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags,
                                 std::vector<BlockRef> *owned_refs) noexcept
{
    UrmaSocketPtr urma_sock = RefStaticCast<UrmaSocket>(sock);
    SendBufCtx *send_ctx;
    if (UNLIKELY(!urma_sock->EnsureSendBuf(send_ctx))) {
        delete owned_refs;
        errno = ENOTCONN;
        return -1;
    }

    /* owned_refs: the caller (WriteLargeIO) pre-built the refs and transferred ownership; on success
     * this vector becomes head->user_ctx and is freed by the POST_WRITE path. */
    std::vector<BlockRef> *block_refs_ptr = owned_refs;
    if (block_refs_ptr == nullptr) {
        block_refs_ptr = new (std::nothrow) std::vector<BlockRef>(static_cast<size_t>(iovcnt));
        if (UNLIKELY(block_refs_ptr == nullptr)) {
            UBS_VLOG_ERR("socket(%d) write bytes(%zu) allocate BlockRef with count(%d) failed!", sock->Fd(), total,
                         iovcnt);
            errno = ENOMEM;
            return -1;
        }
        FillBlockRefs(iov, iovcnt, *block_refs_ptr);
    }
    auto &block_refs = *block_refs_ptr;
    auto valid_count = static_cast<uint32_t>(block_refs.size());

    const uint32_t unit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto need_size = sizeof(UrmaCtrlMessage) + valid_count * sizeof(PageBufferInMessage);
    need_size = URMA_ROUND_UP_TO_UNIT(need_size, unit);

    uint64_t buf_offset = 0;
    PROF_START(URMA_ALLOC_SEND_BUF);
    if (!send_ctx->buf->Allocate(need_size, buf_offset)) {
        PROF_END(URMA_ALLOC_SEND_BUF, false);
        /* Transient backpressure: the ring refills as acks return, so this is not fatal.
         * Permanent forms always have a root cause logged at ERR (beyond window / HandleErrorCqe). */
        UBS_VLOG_TRACE("socket(%d) allocate send buf with size(%lu) failed, cap(%lu) used(%lu) ava(%lu).", sock->Fd(),
                       need_size, send_ctx->buf->Capacity(), send_ctx->buf->Used(), send_ctx->buf->Available());
        delete block_refs_ptr;
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }
    PROF_END(URMA_ALLOC_SEND_BUF, true);

    SgeContext ctx;
    SetupSgeContext(urma_sock, buf_offset, need_size, ctx);

    auto seq_no = __atomic_fetch_add(&seq_gen_, 1U, __ATOMIC_RELAXED);

    char *dst = reinterpret_cast<char *>(ctx.src_sges[0].addr);
    auto *head = reinterpret_cast<UrmaMessageHead *>(dst);
    head->sequence_no = static_cast<uint32_t>(seq_no);
    head->data_offset = 0;
    head->opcode = static_cast<uint32_t>(PRE_WRITE);
    head->message_size = static_cast<uint16_t>(need_size);
    head->data_count = valid_count;
    head->ms_ctx = PackMessageSizeUserCtx(head->message_size, reinterpret_cast<uintptr_t>(block_refs_ptr));

    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto *bufs = reinterpret_cast<PageBufferInMessage *>(head + 1);
    auto socket_ctx = urma_sock->GetContext();
    for (uint32_t i = 0; i < valid_count; i++) {
        bufs[i].addr = reinterpret_cast<uint64_t>(block_refs[i].block->data + block_refs[i].offset);
        bufs[i].size = block_refs[i].length;
        auto *local_seg = allocator->get_local_target_seg(socket_ctx, bufs[i].addr);
        if (UNLIKELY(local_seg == nullptr)) {
            UBS_SLOG_ERR("WriteZeroCopy: local target seg is null, block_size_mb="
                         << std::dec << (allocator->get_block_size() >> 20U));
            head->user_ctx = 0;
            send_ctx->buf->DeferRelease(buf_offset, need_size);
            errno = EINVAL;
            delete block_refs_ptr;
            ClearWritableIfBlocked(sock);
            return -1;
        }
        UBS_VLOG_TRACE("WriteZeroCopy: socket(%d) buf[%u] size=%u", sock->Fd(), i, bufs[i].size);
    }

    WriteImmData imm_data{PRE_WRITE, buf_offset / unit};
    urma_rw_wr_t rw = {.src = ctx.src_sg, .dst = ctx.dst_sg, .target_hint = 0, .notify_data = imm_data.data};

    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, fd_, urma_sock->CqeGeneration()}.value;
    head->trace_time = ubsocket_get_timeNs();
    for (uint32_t i = 0; i < valid_count; i++) {
        block_refs[i].block->IncRef();
    }

    /* Stamp before post: release-write the message_size+user_ctx word last. sequence_no and the
     * other head fields are plain-written in the head init block above; the release write of
     * ms_ctx publishes them all, so once the poller acquire-reads a non-empty value it must see
     * the matching seq (same ordering as the compose/ctrl stamp paths) */
    __atomic_store_n(&head->ms_ctx,
                     PackMessageSizeUserCtx(head->message_size, reinterpret_cast<uintptr_t>(block_refs_ptr)),
                     __ATOMIC_RELEASE);
    auto urma_ret =
        urma_sock->jetty_->PostWriteImm(rw, user_ctx, seq_no % (urma_sock->CalcJfsDepth() / 4) == 0 ? 1 : 0);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send req write_imm(%u:%u) seq(%lu) return(%d)", sock->Fd(),
                   static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset),
                   static_cast<unsigned long>(head->sequence_no), urma_ret);
    if (urma_ret != URMA_SUCCESS) {
        /* Post failure never produces an ack: clear the in-flight flag before Release so
         * a stale pointer left after slot reuse cannot be misjudged by a later ack */
        head->user_ctx = 0;
        send_ctx->buf->DeferRelease(buf_offset, need_size);
        UBS_SLOG_ERR("[URMA_API] Urma post write_imm for seq: " << seq_no << " return " << urma_ret);
        errno = EAGAIN;
        for (uint32_t i = 0; i < valid_count; i++) {
            block_refs[i].block->DecRef();
        }
        delete block_refs_ptr;
        ClearWritableIfBlocked(sock);
        return -1;
    }

    UBS_VLOG_TRACE("ctl_msg(seq_no=%lx, msg_size=%hu, data_count=%u, buf_count=%u, return %zu", seq_no,
                   head->message_size, static_cast<unsigned>(head->data_count), valid_count, total);
    auto &stats = urma_sock->GetStatistics();
    stats.UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    stats.UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
    return static_cast<ssize_t>(total);
}

ssize_t UrmaTxOps::WriteLargeIO(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total,
                                uint32_t flags) noexcept
{
    auto allocator = UrmaBackend::Instance().GetAllocator();
    auto block_capacity = allocator->get_mini_block_size() - sizeof(Block);
    auto block_count = static_cast<uint16_t>((total + block_capacity - 1) / block_capacity);

    /* Allocate the BlockRef vector once here and transfer ownership to WriteZeroCopy (it becomes
     * head->user_ctx), avoiding a second allocation + copy there. */
    auto *refs = new (std::nothrow) std::vector<BlockRef>(block_count);
    if (UNLIKELY(refs == nullptr)) {
        errno = ENOMEM;
        return -1L;
    }

    allocator::FixedLinkedBlock *mini_block_head = nullptr;
    if (UNLIKELY(!allocator->multi_allocate(block_count, mini_block_head) || mini_block_head == nullptr)) {
        UBS_VLOG_ERR("socket(%d) write bytes(%zu) allocate(%hu) block failed.", sock->Fd(), total, block_count);
        delete refs;
        errno = ENOMEM;
        return -1L;
    }

    Block *head_block = nullptr;
    Block *tail_block = nullptr;
    auto data_left = total;
    uint32_t i = 0;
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

        (*refs)[i].block = curr_block;
        (*refs)[i].offset = 0;
        (*refs)[i].length = curr_capacity;
        i++;

        mini_block_head = mini_block_next;
        data_left -= curr_capacity;
    }

    size_t src_idx = 0;
    size_t src_offset = 0;
    for (uint32_t d = 0; d < block_count && src_idx < static_cast<size_t>(iovcnt); d++) {
        char *dst = static_cast<char *>((*refs)[d].block->data);
        auto dst_remain = (*refs)[d].length;
        size_t dst_copied = 0;

        while (src_idx < static_cast<size_t>(iovcnt) && dst_copied < dst_remain) {
            size_t src_remain = iov[src_idx].iov_len - src_offset;
            size_t n = std::min(src_remain, dst_remain - dst_copied);
            memcpy(dst + dst_copied, static_cast<const char *>(iov[src_idx].iov_base) + src_offset, n);
            dst_copied += n;
            src_offset += n;
            if (src_offset >= iov[src_idx].iov_len) {
                src_idx++;
                src_offset = 0;
            }
        }
    }

    auto ret = WriteZeroCopy(sock, nullptr, 0, total, flags, refs);
    while (head_block != nullptr) {
        auto next_block = head_block->GetNext();
        head_block->DecRef();
        head_block = next_block;
    }
    return ret;
}

ssize_t UrmaTxOps::WriteCompose(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total,
                                uint32_t bytes_to_be_copied, uint16_t large_count, uint32_t flags) noexcept
{
    (void)flags;
    auto *urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }

    SendBufCtx *send_ctx;
    if (UNLIKELY(!urma_sock->EnsureSendBuf(send_ctx))) {
        errno = ENOTCONN;
        return -1;
    }
    auto *allocator = DataTxPreprocess::GetInstance().pool;
    if (UNLIKELY(allocator == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }
    if (UNLIKELY(iovcnt <= 0)) {
        return 0;
    }

    auto block_refs_ptr = new (std::nothrow) std::vector<BlockRef>(static_cast<size_t>(large_count));
    if (UNLIKELY(block_refs_ptr == nullptr)) {
        errno = EAGAIN;
        return -1;
    }
    auto &block_refs = *block_refs_ptr;

    const uint32_t unit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    const size_t alloc_size = URMA_ROUND_UP_TO_UNIT(bytes_to_be_copied, unit);
    uint64_t buf_offset = 0;
    if (UNLIKELY(!send_ctx->buf->Allocate(alloc_size, buf_offset))) {
        delete block_refs_ptr;
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    SgeContext sge;
    SetupSgeContext(urma_sock, buf_offset, alloc_size, sge);
    const auto seq_no = __atomic_fetch_add(&seq_gen_, 1U, __ATOMIC_RELAXED);
    char *dst = reinterpret_cast<char *>(sge.src_sges[0].addr);
    auto *head = reinterpret_cast<UrmaMessageHead *>(dst);
    SetupComposeHead(head, seq_no, alloc_size, iovcnt);

    ComposeEncodeCtx enc{dst, dst + sizeof(UrmaMessageHead), head, allocator, urma_sock->GetContext(), &block_refs};
    if (UNLIKELY(!EncodeComposeSlices(enc, iov, iovcnt))) {
        send_ctx->buf->DeferRelease(buf_offset, alloc_size);
        delete block_refs_ptr;
        ClearWritableIfBlocked(sock);
        errno = EINVAL;
        return -1;
    }
    FinalizeComposeBlockRefs(block_refs_ptr, block_refs, enc.large_idx, head);
    return FinishComposeSend(sock, urma_sock, seq_no, buf_offset, alloc_size, sge, total, block_refs_ptr, head);
}

ssize_t UrmaTxOps::FinishComposeSend(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t buf_offset,
                                     size_t alloc_size, const SgeContext &sge, size_t total,
                                     std::vector<BlockRef> *&block_refs_ptr, UrmaMessageHead *head) noexcept
{
    auto *send_ctx = urma_sock->SendCtx();
    const bool hasLargeSlice = block_refs_ptr != nullptr;
    head->trace_time = ubsocket_get_timeNs();
    WriteImmData imm{PRE_WRITE_COMPOSE, buf_offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    urma_rw_wr_t rw = {.src = sge.src_sg, .dst = sge.dst_sg, .target_hint = 0, .notify_data = imm.data};
    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, fd_, urma_sock->CqeGeneration()}.value;

    if (UNLIKELY(rw.dst.sge->user_tseg->token_id == 0)) {
        UBS_VLOG_ERR("PostWriteImm PRE_WRITE_COMPOSE remote dst token_id=0 fd=%d seq=%lu addr=0x%lx len=%u "
                     "user_ctx=0x%lx",
                     fd_, seq_no, rw.dst.sge->addr, rw.dst.sge->len, user_ctx);
    }
    auto ret = urma_sock->jetty_->PostWriteImm(rw, user_ctx, seq_no % (urma_sock->CalcJfsDepth() / 4) == 0 ? 1 : 0);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        /* Post failure never produces an ack: clear the in-flight flag before Release so
         * a stale pointer left after slot reuse cannot be misjudged by a later ack */
        head->user_ctx = 0;
        if (send_ctx != nullptr && send_ctx->buf != nullptr) {
            send_ctx->buf->DeferRelease(buf_offset, alloc_size);
        }
        if (block_refs_ptr != nullptr) {
            for (auto &ref : *block_refs_ptr) {
                ref.block->DecRef();
            }
            delete block_refs_ptr;
            block_refs_ptr = nullptr;
        }
        ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }
    auto &stats = urma_sock->GetStatistics();
    stats.UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    if (hasLargeSlice) {
        stats.UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
    }
    return static_cast<ssize_t>(total);
}

ssize_t UrmaTxOps::ExecuteTxPlan(const SocketPtr &sock, const struct iovec *iov, const TxPlan &plan,
                                 uint32_t flags, bool &credit_denied) noexcept
{
    size_t committed = 0;
    /* First batch starts at 0, each later batch starts at the previous end_pos; intervals index
     * the preprocessed valid-iov list */
    int start_pos = 0;
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    auto &limiter = UrmaFcTxCreditLimiter::Instance();

    for (int b = 0; b < plan.count; ++b) {
        const TxBatch &batch = plan.batches[b];
        const int count = batch.end_pos - start_pos;
        const uint64_t charge = CreditBytesOf(batch, iov + start_pos, count);
        if (charge != 0) {
            uint64_t granted = limiter.AcquireCredit(charge);
            if (granted == 0) {
                /* Park then re-check: registration (with this batch's demand) makes the socket
                 * eligible for the next matching wake-up. Two-tier reclaim before the retry -
                 * writer account residuals fold back, release shards drain - leaves the pool
                 * view exact (the crux of the tiered-shard wiring). */
                const uint64_t epoch = limiter.ParkSocket(sock->Fd(), urma_sock->SockGeneration(), charge);
                limiter.ShardReclaimAll();
                granted = limiter.AcquireCredit(charge);
                if (granted == 0) {
                    /* Keep the registration (the socket close path removes it) and stop here. */
                    credit_denied = true;
                    break;
                }
                limiter.UnparkSocketIfEpoch(sock->Fd(), urma_sock->SockGeneration(), epoch);
            }
        }
        ssize_t ret = -1;
        if (batch.type == TxBatchType::INLINE) {
            ret = WriteInline(sock, iov + start_pos, count, batch.bytes, flags);
        } else if (batch.type == TxBatchType::COMPOSE) {
            ret = WriteCompose(sock, iov + start_pos, count, batch.bytes, batch.bytes_to_be_copied, batch.large_count,
                               flags);
        } else {
#if UBS_ENABLE_MERGE_TX_PLAN
            ret = WriteLargePath(sock, iov + start_pos, count, batch.bytes, flags, plan.merge_repack);
#else
            ret = WriteLargePath(sock, iov + start_pos, count, batch.bytes, flags, false);
#endif
        }
        if (ret < 0) {
            if (charge != 0) {
                /* No descriptor was posted, so no ack will ever return this batch's charge. */
                limiter.ReleaseCredit(charge);
            }
            return BytesWrittenOrError(committed);
        }
        committed += static_cast<size_t>(ret);
        if (static_cast<size_t>(ret) < batch.bytes) {
            /* WriteInline allocates best-effort: on a short write the remainder is left to the
             * upper layer for in-order retry; stop the remaining batches here */
            break;
        }
        start_pos = batch.end_pos;
    }
    return static_cast<ssize_t>(committed);
}

ssize_t UrmaTxOps::WriteLargePath(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                                  uint32_t flags, bool merge_repack) noexcept
{
    if ((flags & UBS_IO_FLAG_USE_BRPC_BLOCK) != UBS_IO_FLAG_USE_BRPC_BLOCK) {
        return WriteLargeIO(sock, iov, iovcnt, total, flags);
    }
    /* Merge plan: repack brpc-block backed batches into fresh pool mini blocks (WriteLargeIO
     * allocates 64KB blocks, copies the batch contiguously and sends one iov per block).
     * Each 64KB block becomes a single PageBufferInMessage descriptor, so the peer issues
     * one full-block RDMA READ instead of one per original iov — fewer, larger reads.
     * Trade-off: gives up brpc zero-copy for large batches (one local memcpy per block);
     * the brpc in-block layout ([body][header] per message, header iov first) admits no
     * safe in-place coalescing, so repacking is the only correct way to reach
     * block-granularity merging. The flag comes from the plan (not UBS_TX_PLAN_MODE) so that
     * auto mode also repacks when the Merge builder was selected. */
#if UBS_ENABLE_MERGE_TX_PLAN
    if (merge_repack) {
        return WriteLargeIO(sock, iov, iovcnt, total, flags);
    }
#else
    (void)merge_repack;
#endif
    return WriteZeroCopy(sock, iov, iovcnt, total, flags);
}

} // namespace urma
} // namespace ubs
} // namespace ock

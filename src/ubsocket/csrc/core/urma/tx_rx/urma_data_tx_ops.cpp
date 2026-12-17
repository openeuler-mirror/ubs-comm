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

#include "fc/urma_fc_tx_credit_admission.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_backend.h"
#include "urma_data_tx_plan_executor.h"
#include "urma_data_tx_preprocess.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
void TryFoldInlineTail(TxPlan &plan, const DataTxPreprocess &pre, bool sharedConnBuf, uint32_t flags) noexcept
{
    if (plan.count < 2 || sharedConnBuf || (flags & UBS_IO_FLAG_USE_BRPC_BLOCK) == 0 || !pre.block_refs_valid ||
        !pre.all_in_range || UrmaSetting::UBS_FLOW_CONTROL != FlowControlMode::NONE) {
        return;
    }
#if UBS_ENABLE_MERGE_TX_PLAN
    if (plan.merged_count != 0 || plan.merge_repack) {
        return;
    }
#endif
    TxBatch &body = plan.batches[plan.count - 2];
    const TxBatch &tail = plan.batches[plan.count - 1];
    const int start = plan.count == 2 ? 0 : plan.batches[plan.count - 3].end_pos;
    if (body.type != TxBatchType::LARGE || tail.type != TxBatchType::INLINE ||
        static_cast<uint32_t>(tail.end_pos - start) > UrmaSetting::UBS_WRITE_LARGE_THRESHOLD ||
        tail.bytes > UINT32_MAX - body.bytes) {
        return;
    }

    // INLINE normally copies these bytes. A READ needs every new descriptor to stay in its referenced block.
    for (int i = body.end_pos; i < tail.end_pos; ++i) {
        const auto &ref = pre.block_refs[i];
        if (ref.block == nullptr || ref.offset > pre.full_io_size || ref.length > pre.full_io_size - ref.offset) {
            return;
        }
    }

    // WriteZeroCopy retains the additional block references until the LARGE ACK.
    body.end_pos = tail.end_pos;
    body.bytes += tail.bytes;
    --plan.count;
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
    if (UNLIKELY(!GetTxPlanPolicy().Build(shared_conn_buf_, pre, iov, iovcnt, plan))) {
        auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
        UBS_SLOG_ERR("writev could not build a transmit plan for this iov list so the write fails with EINVAL; check "
                     "iov layout, sizes, and conn-buf TxPlan policy settings. ( "
                     << "iovcnt=" << iovcnt << ", " << urma_sock->LogInfo() << " )");
        errno = EINVAL;
        return -1;
    }

    TryFoldInlineTail(plan, pre, shared_conn_buf_, flags);

    /* Builders that rewrite the caller's list (Merge) put the coalesced entries into
     * plan.merged_iovs (merged_count > 0) and their batches index that view; the executor picks
     * the view from the plan. */
#if UBS_ENABLE_MERGE_TX_PLAN
    UBS_VLOG_TRACE("writev on urma socket(%d) iovcnt=%d, merged=%d, bytes=%zu, batches=%d, flag=%x", sock->Fd(), iovcnt,
                   plan.merged_count, plan.total_bytes, plan.count, flags);
#else
    UBS_VLOG_TRACE("writev on urma socket(%d) iovcnt=%d, bytes=%zu, batches=%d, flag=%x", sock->Fd(), iovcnt,
                   plan.total_bytes, plan.count, flags);
#endif
    if (UNLIKELY(plan.total_bytes == 0)) {
        return 0;
    }

    /* 对端已终结 (收到 CLOSE / 连接级错误) — 对端传输资源随后销毁, 写不可达, 立即 EPIPE。
     * 不单独依赖 IsClosed()(HUP 位) 间接判断, 避免 HUP 注入源变化时此处静默失效; IsClosed() 作为兜底保留。
     * SOCK_STAT_BROKEN: 连接级错误 CQE 已由 TryBreakConnection/HandleErrorCqe 归还了在途 TX 信用;
     * 此处阻断新 charge 否则 Broken socket 仍会扣进程级池子, 重新触发死锁。 */
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    if (UNLIKELY(urma_sock->State() == SOCK_STAT_CLOSE || urma_sock->State() == SOCK_STAT_BROKEN ||
                 urma_sock->IsPeerClosed() || urma_sock->IsPeerReset() || urma_sock->IsClosed())) {
        if (UNLIKELY(urma_sock->IsPeerReset())) {
            /* 连接级错误 CQE：异常断开，保留 ERR */
            UBS_SLOG_ERR("writev was attempted on a peer-reset URMA socket so the write fails with EPIPE; check "
                         "whether the peer sent a connection-level error and reconnect if needed. ( "
                         << urma_sock->LogInfo() << " )");
        } else {
            /* 对端 CLOSE / HUP：正常收尾，降级避免刷屏 */
            UBS_VLOG_TRACE("writev on closed urma socket(%d), return EPIPE", sock->Fd());
        }
        errno = EPIPE;
        return -1;
    }

    /* 本端 SHUT_WR — 后续 writev 返回 -1/EPIPE */
    if (UNLIKELY(urma_sock->IsWriteShutdown())) {
        UBS_SLOG_ERR("writev was attempted after local SHUT_WR on this socket so the write fails with EPIPE; stop "
                     "sending or re-establish the connection if more data is required. ( "
                     << urma_sock->LogInfo() << " )");
        errno = EPIPE;
        return -1;
    }

    /* Execute batch by batch per the plan: an all-small-packet send naturally degenerates into a
     * single INLINE batch, sharing the same executor with split cases; the receiver gets data
     * per batch and send_buf slots are freed by per-batch acks, avoiding first-message latency
     * dragged by a whole-list pull and long occupation of the send ring */
    bool credit_denied = false;
    DataTxPlanExecutor executor(*this, shared_conn_buf_);
    const ssize_t ret = executor.Execute(sock, plan, flags, credit_denied);

    if (ret > 0) {
        if (UrmaSetting::UBS_TX_ACK_TIMEOUT_MS != 0) {
            urma_sock->RecordLastTxTime();
        }
        urma_sock->GetStatistics().UpdateStats(StatCounters::TX_BYTE_COUNT, ret);
    } else if (ret == 0 && credit_denied) {
        /* Nothing committed: the plan opens with a credit-requiring batch. The socket is parked
         * in the gate's wait table with this batch's demand, so the matched wake is the wakeup
         * source: clear the EPOLLOUT reach bit but do NOT refill it through Writable() - the hint
         * is racy (it lets "writable" through while the pool or the share can still turn) and the
         * refill makes level-triggered epoll spin on the deny loop (review B3-01/S2). Concurrent
         * send-buf releases re-arm the bit on their own. */
        auto *urma_socket = static_cast<UrmaSocket *>(sock.Get());
        (void)urma_socket->FetchAndReachEpollEvents(EPOLLOUT);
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
    /* A send_buf slot/page is not enough: the TX gate must also admit READ payload - the pool
     * holds the bytes and this socket's own share can take one more - otherwise the writer would
     * be woken, allocate, and fail admission again (busy EPOLLOUT loop). This applies to both
     * provider-backed and legacy send buffers. */
    /* here we already hold the reference by input param, use raw pointer directly,
     * to avoid increase and def ref */
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr) || !FcTxCreditWritable(*urma_sock)) {
        return false;
    }
    if (UNLIKELY(tx_buf_provider_ != nullptr)) {
        return tx_buf_provider_->Writable();
    }
    if (UNLIKELY(urma_sock->send_buf_ == nullptr)) {
        return false;
    }
    return urma_sock->send_buf_->Available() >= UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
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

ssize_t UrmaTxOps::FinishComposeSend(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t buf_offset,
                                     size_t alloc_size, const SgeContext &sge, size_t total,
                                     std::vector<BlockRef> *&block_refs_ptr, UrmaMessageHead *head) noexcept
{
    const bool hasLargeSlice = block_refs_ptr != nullptr;
    head->trace_time = ubsocket_get_timeNs();
    WriteImmData imm{PRE_WRITE_COMPOSE, buf_offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    urma_rw_wr_t rw = {.src = sge.src_sg, .dst = sge.dst_sg, .target_hint = 0, .notify_data = imm.data};
    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, fd_, urma_sock->CqeGeneration()}.value;

    if (UNLIKELY(rw.dst.sge->user_tseg->token_id == 0)) {
        UBS_SLOG_ERR("The compose write uses remote destination token_id 0 so the segment may be unregistered and the "
                     "post may fail at the URMA layer; verify remote user token registration before posting. ( "
                     << "token_id=0, seq=" << seq_no << ", addr=0x" << std::hex << rw.dst.sge->addr << std::dec
                     << ", len=" << rw.dst.sge->len << ", user_ctx=0x" << std::hex << user_ctx << std::dec << ", "
                     << urma_sock->LogInfo() << " )");
    }
    const auto ret = urma_sock->PostTrackedWrite(rw, user_ctx, seq_no);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        /* Post failure never produces an ack: clear the in-flight flag before Release so
         * a stale pointer left after slot reuse cannot be misjudged by a later ack */
        head->user_ctx = 0;
        if (urma_sock->send_buf_ != nullptr) {
            urma_sock->send_buf_->DeferRelease(buf_offset, alloc_size);
        }
        if (block_refs_ptr != nullptr) {
            for (auto &ref : *block_refs_ptr) {
                ref.block->DecRef();
            }
            delete block_refs_ptr;
            block_refs_ptr = nullptr;
        }
        UBS_SLOG_ERR("Urma post write_imm for a compose control message failed so send-ring space is deferred-released "
                     "and the write returns EAGAIN; check jetty depth and link health. ( "
                     << "seq=" << seq_no << ", urma_ret=" << ret << ", " << urma_sock->LogInfo() << " )");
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

} // namespace urma
} // namespace ubs
} // namespace ock

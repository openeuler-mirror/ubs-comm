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
#include "urma_data_tx_plan_executor.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <tuple>
#include <vector>

#include "common/ubsocket_set.h"
#include "fc/urma_fc_tx_credit_limiter.h"
#include "urma_backend.h"
#include "urma_data_tx_ops.h"
#include "urma_data_tx_preprocess.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

/* The inline payload offset must equal the receiving Block header so the receiver can overlay a
 * valid Block over the head+pad region and reuse the zero-copy path. */
static_assert(URMA_INLINE_MESSAGE_CTRL_COST == sizeof(Block), "inline payload offset must equal sizeof(Block)");

/* Rate-limit window for the TX flow-control logs (trigger + idle reclaim): 10 minutes. */
constexpr uint64_t FC_LOG_INTERVAL_NS = 600000000000ULL;

uint64_t NowNs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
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

/* Inline idle-credit reclaim: ask the limiter for parked waiters whose park duration
 * exceeds the timeout, then credit each idle socket's ledger and release the park demand
 * to the pool. The per-socket reclaimed ledger prevents a later ACK/teardown from
 * double-releasing. This path needs no per-message accounting - the in-flight ledger exists
 * only for the error-path drain. Caller holds BeginReclaimIdle. */
void ReclaimIdleSockets(UrmaFcTxCreditLimiter &limiter, uint64_t timeoutNs) noexcept
{
    if (timeoutNs == 0) {
        return;
    }
    /* thread_local: first call reserves 1024, later calls clear() keeps capacity (no realloc
     * under mutex_). 40K-connection peak touches realloc only once per thread. */
    thread_local std::vector<std::tuple<int, uint64_t, uint64_t>> idleWaiters;
    idleWaiters.clear();
    if (idleWaiters.capacity() < 1024) {
        idleWaiters.reserve(1024);
    }
    limiter.CollectIdleWaiters(timeoutNs, idleWaiters);
    if (idleWaiters.empty()) {
        return;
    }
    auto &socketSet = ArraySet<Socket>::GetInstance();
    for (const auto &entry : idleWaiters) {
        const int fd = std::get<0>(entry);
        const uint64_t generation = std::get<1>(entry);
        const uint64_t wantBytes = std::get<2>(entry);
        if (wantBytes == 0) {
            continue;
        }
        SocketPtr sock = socketSet.GetItem(fd);
        if (sock == nullptr || sock->Type() != SocketProtocol::URMA) {
            continue;
        }
        auto *s = RefStaticCastToRaw<UrmaSocket, Socket>(sock.Get());
        if (s->SockGeneration() != generation) {
            continue;
        }
        /* Release to pool first, then credit ledger with the ACTUAL freed amount (not wantBytes).
         * The park demand was never acquired from the pool, so underflow is expected: ReleaseCredit
         * clamps to 0 and returns the real freed amount. Crediting the ledger with wantBytes would
         * over-credit it and absorb future ACKs that should return to the pool. */
        const uint64_t actualReleased = limiter.ReleaseCredit(wantBytes, true);
        if (actualReleased == 0) {
            continue;
        }
        s->TxCredit().ReclaimIdleCredit(actualReleased);
        limiter.IncIdleReclaimCount();
        UBS_VLOG_WARN_EVERY_NSEC(FC_LOG_INTERVAL_NS, "idle credit reclaim: fd=%d want=%llu released=%llu", fd,
                                 static_cast<unsigned long long>(wantBytes),
                                 static_cast<unsigned long long>(actualReleased));
    }
}

/* TX credit gate past its fast path: the batch was denied, or was admitted while an earlier park of
 * this socket is still pending. Returns the credit taken, 0 when the batch has to wait; on success
 * nothing is left behind (no registration, no heldParkTime on the socket). */
uint64_t TakeTxCreditSlow(UrmaFcTxCreditLimiter &limiter, UrmaSocket &urmaSock, uint64_t heldParkTime, uint64_t charge,
                          uint64_t timeoutNs, uint64_t granted) noexcept
{
    const int fd = urmaSock.Fd();
    const uint64_t generation = urmaSock.SockGeneration();
    bool parkedHere = false;

    if (granted == 0) {
        PROF_START(URMA_TX_FC_DENY);
        /* Park, then re-check: the registration (with this batch's demand) makes the socket
         * eligible for the next matching wake-up. The parkTime handed back is published on the socket
         * by compare_exchange from the heldParkTime read above: a woken writer that finds the bytes gone
         * parks again with it and keeps its queue position, and a value published meanwhile by
         * another writer of the same socket is never overwritten. */
        uint64_t parkTime = 0;
        const uint64_t parkEpoch =
            limiter.ParkSocket(urmaSock.TxCredit().waiter, fd, generation, charge, heldParkTime, &parkTime);
        UBS_VLOG_INFO_EVERY_NSEC(FC_LOG_INTERVAL_NS, "tx flow control trigger: fd=%d want=%llu waiters=%llu", fd,
                                 static_cast<unsigned long long>(charge),
                                 static_cast<unsigned long long>(limiter.WaitingCount()));
        parkedHere = urmaSock.TxCredit().CompareExchangeHeldParkTime(heldParkTime, parkTime);
        if (!parkedHere) {
            /* Another writer of the same socket changed the value meanwhile: drop the registration
             * just made. */
            limiter.UnparkSocketIfEpoch(urmaSock.TxCredit().waiter, parkEpoch);
        } else {
            heldParkTime = parkTime;
            limiter.ShardReclaimAll();
            granted = limiter.AcquireCredit(charge);
            if (granted == 0 && limiter.BeginReclaimIdle(timeoutNs)) {
                PROF_START(URMA_TX_FC_RECLAIM_SCAN);
                const uint64_t nowNs = NowNs();
                ReclaimIdleSockets(limiter, timeoutNs);
                limiter.ReportStuckWaiters(nowNs);
                PROF_END(URMA_TX_FC_RECLAIM_SCAN, true);
                limiter.EndReclaimIdle();
                granted = limiter.AcquireCredit(charge);
            }
        }
        PROF_END(URMA_TX_FC_DENY, granted > 0);
        if (granted == 0) {
            /* Still denied: the registration and its parkTime stay for the next park; close removes them. */
            return 0;
        }
        limiter.UnparkSocketIfEpoch(urmaSock.TxCredit().waiter, parkEpoch);
    }
    if (heldParkTime == 0) {
        return granted;
    }
    /* The pending park time ends with this grant. It is cleared by compare_exchange from the value
     * this call owns: a value another writer of the same socket published meanwhile stays, and the
     * credit goes back. */
    if (!urmaSock.TxCredit().CompareExchangeHeldParkTime(heldParkTime, 0)) {
        limiter.ReleaseCredit(granted);
        return 0;
    }
    if (!parkedHere) {
        /* Admitted without parking: the earlier park's registration is stale. */
        limiter.UnparkSocket(urmaSock.TxCredit().waiter);
    }
    return granted;
}

/* POSIX: once bytes are committed, report them instead of the failure. */
ssize_t BytesWrittenOrError(size_t done) noexcept
{
    return done > 0 ? static_cast<ssize_t>(done) : -1;
}

/* Payload bytes the peer will RDMA READ for one gated batch; the same amount its block_ref
 * lengths return to the gate on ack. Only LARGE is gated (carries every byte); COMPOSE
 * (pointer slices) and INLINE are ungated, so their acks (POST_WRITE_COMPOSE / WRITE_IN_BAND_ACK)
 * must not return credit. */
ALWAYS_INLINE uint64_t CreditBytesOf(const TxBatch &batch, const struct iovec *iov, int count) noexcept
{
    (void)iov;
    (void)count;
    if (batch.type == TxBatchType::LARGE) {
        return batch.bytes;
    }
    return 0;
}
} // namespace

ssize_t DataTxPlanExecutor::Execute(const SocketPtr &sock, const TxPlan &plan, uint32_t flags,
                                    bool &credit_denied) noexcept
{
    auto &pre_proc = DataTxPreprocess::GetInstance();
#if UBS_ENABLE_MERGE_TX_PLAN
    /* Merge builders rewrite the list into plan.merged_iovs and their batches index that view;
     * every other builder plans the preprocessed valid-iov list as-is. */
    const struct iovec *iov = (plan.merged_count > 0) ? plan.merged_iovs : pre_proc.real_iov;
#else
    const struct iovec *iov = pre_proc.real_iov;
#endif

    size_t committed = 0;
    /* Idle reclaim rate-limit interval: same as the idle timeout — no socket can be idle
     * before this elapses, so re-checking within the window is pure overhead. */
    const uint32_t idleTimeoutMs = UrmaSetting::UBS_FC_TX_CREDIT_IDLE_TIMEOUT_MS;
    const uint64_t timeoutNs = static_cast<uint64_t>(idleTimeoutMs) * UBSOCKET_MS_TO_NS;
    /* First batch starts at 0, each later batch starts at the previous end_pos; intervals index
     * the valid-iov list */
    int start_pos = 0;
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    auto &limiter = UrmaFcTxCreditLimiter::Instance();

    for (int b = 0; b < plan.count; ++b) {
        const TxBatch &batch = plan.batches[b];
        const int count = batch.end_pos - start_pos;
        const uint64_t charge = CreditBytesOf(batch, iov + start_pos, count);
        if (charge != 0) {
            PROF_START(URMA_TX_FC_CHARGE);
            /* Held park time, read once per gated batch: a value other than 0 means this socket
             * still owns a registration from an earlier park, and that ends with the next grant. */
            const uint64_t heldParkTime = urma_sock->TxCredit().HeldParkTime();
            uint64_t granted = limiter.AcquireCredit(charge);
            if (UNLIKELY(granted == 0 || heldParkTime != 0)) {
                granted = TakeTxCreditSlow(limiter, *urma_sock, heldParkTime, charge, timeoutNs, granted);
                if (granted == 0) {
                    credit_denied = true;
                    PROF_END(URMA_TX_FC_CHARGE, false);
                    break;
                }
            }
            if (granted > 0) {
                PROF_START(URMA_TX_FC_CHARGE_INFLIGHT);
                /* Gate matches the ACK/teardown Enabled() check; otherwise the ledger counter
                 * would only ever grow while the gate is off. */
                if (limiter.Enabled()) {
                    urma_sock->TxCredit().IncreaseTxInflight(charge);
                }
                PROF_END(URMA_TX_FC_CHARGE_INFLIGHT, true);
            }
            PROF_END(URMA_TX_FC_CHARGE, granted > 0);
        }

        ssize_t ret = -1;
        if (batch.type == TxBatchType::INLINE) {
            ret = shared_conn_buf_ ? SendInlineShared(sock, iov + start_pos, count, batch.bytes) :
                                     WriteInline(sock, iov + start_pos, count, batch.bytes, flags);
        } else if (batch.type == TxBatchType::COMPOSE) {
            ret = shared_conn_buf_ ? SendComposeShared(sock, iov + start_pos, count, batch.bytes,
                                                       batch.bytes_to_be_copied, batch.large_count) :
                                     WriteCompose(sock, iov + start_pos, count, batch.bytes, batch.bytes_to_be_copied,
                                                  batch.large_count, flags);
        } else {
#if UBS_ENABLE_MERGE_TX_PLAN
            const bool merge_repack = plan.merge_repack;
#else
            const bool merge_repack = false;
#endif
            ret = shared_conn_buf_ ? SendLargeShared(sock, iov + start_pos, count, batch.bytes) :
                                     WriteLargePath(sock, iov + start_pos, count, batch.bytes, flags, merge_repack);
        }
        if (ret < 0 || (ret == 0 && charge != 0)) {
            /* The batch was admitted by the TX gate but never handed to the peer, so no ACK
             * will ever return its payload bytes. Refund the whole batch before unwinding;
             * a successfully posted batch returns > 0 and is released by its ACK. */
            if (charge != 0) {
                /* Claim from the ledger first, or the error/teardown drain releases it twice. */
                const uint64_t claimed = urma_sock->TxCredit().DecreaseTxInflight(charge);
                if (claimed != 0) {
                    urma_sock->TxCredit().ReleaseTxCreditWithLedger(claimed, false);
                }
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

ssize_t DataTxPlanExecutor::WriteInline(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                                        uint32_t flags) noexcept
{
    /* here we already hold the reference by input param, use raw pointer directly,
     * to avoid increase and def ref */
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock->send_buf_ == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }

    const uint32_t unit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto min_bytes = URMA_ROUND_UP_TO_UNIT(URMA_INLINE_MESSAGE_CTRL_COST + 1UL, unit);
    auto max_bytes = URMA_ROUND_UP_TO_UNIT(URMA_INLINE_MESSAGE_CTRL_COST + total, unit);
    uint64_t buf_offset = 0;
    PROF_START(URMA_ALLOC_SEND_BUF);
    auto real_size = urma_sock->send_buf_->Allocate(min_bytes, max_bytes, buf_offset);
    PROF_END(URMA_ALLOC_SEND_BUF, real_size >= min_bytes);
    if (real_size < min_bytes) {
        ops_.ClearWritableIfBlocked(sock);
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
        auto *head = reinterpret_cast<UrmaMessageHead *>(urma_sock->send_buf_addr_ + buf_offset);
        head->ms_ctx = PackMessageSizeUserCtx(static_cast<uint16_t>(real_size), 0);
        urma_sock->send_buf_->DeferRelease(buf_offset, real_size);
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    /* Header + 8-byte pad so the inline payload starts at sizeof(Block); the receiver overwrites
     * [0, sizeof(Block)) with a valid Block and hands the page to the zero-copy path. */
    struct InlineCtrlHead {
        UrmaMessageHead head;
        uint8_t pad[URMA_INLINE_MESSAGE_CTRL_COST - sizeof(UrmaMessageHead)];
    };
    static_assert(sizeof(InlineCtrlHead) == URMA_INLINE_MESSAGE_CTRL_COST,
                  "inline control head must equal URMA_INLINE_MESSAGE_CTRL_COST");
    InlineCtrlHead ctrl{};
    auto seq_no = __atomic_fetch_add(&ops_.seq_gen_, 1U, __ATOMIC_RELAXED);
    ctrl.head.sequence_no = static_cast<uint32_t>(seq_no);
    ctrl.head.opcode = static_cast<uint32_t>(WRITE_IN_BAND);
    ctrl.head.data_count = static_cast<uint32_t>(payload_len);
    /* message_size + user_ctx packed in one word; inline/ctrl carry no block_refs, so the
     * in-flight flag is the sentinel value (only null-checked, never dereferenced) */
    ctrl.head.ms_ctx = PackMessageSizeUserCtx(real_size, URMA_INLINE_USER_CTX_SENTINEL);
    UBS_VLOG_TRACE("ctl_msg(seq_no=%lx, msg_size=%hu, body_size=%u", static_cast<unsigned long>(ctrl.head.sequence_no),
                   static_cast<unsigned>(ctrl.head.message_size), static_cast<unsigned>(ctrl.head.data_count));

    /* Fixed-capacity stack buffer: avoid a per-send heap allocation on the small-IO hot path. */
    struct iovec data_iov[UrmaSetting::MAX_TX_IOV_CNT + 1U];
    int data_cnt = 0;
    data_iov[data_cnt].iov_base = reinterpret_cast<char *>(&ctrl);
    data_iov[data_cnt].iov_len = sizeof(ctrl);
    ++data_cnt;
    if (LIKELY(payload_len == total)) {
        /* Whole batch fits: the preprocessed list has no null/empty entries, so use it directly. */
        for (int i = 0; i < iovcnt; ++i) {
            data_iov[data_cnt++] = iov[i];
        }
    } else {
        data_cnt += UrmaTxOps::MakeIovRange(iov, iovcnt, 0, payload_len, data_iov + data_cnt,
                                            static_cast<int>(UrmaSetting::MAX_TX_IOV_CNT + 1U) - data_cnt);
    }

    UrmaTxOps::SgeContext ctx;
    ops_.SetupSgeContext(urma_sock, buf_offset, real_size, ctx);
    PROF_START(URMA_INLINE_MEM_CPY);
    ops_.CopyFromIovToSendBuf(data_iov, data_cnt, ctx.src_sges);
    PROF_END(URMA_INLINE_MEM_CPY, true);

    WriteImmData imm_data{WRITE_IN_BAND, buf_offset / unit};
    urma_rw_wr_t rw = {.src = ctx.src_sg, .dst = ctx.dst_sg, .target_hint = 0, .notify_data = imm_data.data};

    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, ops_.fd_, urma_sock->CqeGeneration()}.value;
    auto req = (UrmaCtrlMessage *)(ctx.src_sges[0].addr);
    req->head.trace_time = ubsocket_get_timeNs();

    if (UNLIKELY(rw.dst.sge->user_tseg->token_id == 0)) {
        UBS_SLOG_ERR("The in-band write uses remote destination token_id 0 so the segment may be unregistered and the "
                     "post may fail at the URMA layer; verify remote user token registration before posting. ( "
                     << "token_id=0, seq=" << seq_no << ", addr=0x" << std::hex << rw.dst.sge->addr << std::dec
                     << ", len=" << rw.dst.sge->len << ", user_ctx=0x" << std::hex << user_ctx << std::dec << ", "
                     << urma_sock->LogInfo() << " )");
    }
    PROF_START(URMA_INLINE_POST);
    const auto urma_ret = urma_sock->PostTrackedWrite(rw, user_ctx, seq_no);
    PROF_END(URMA_INLINE_POST, urma_ret == URMA_SUCCESS);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send req write_imm(%u:%u) seq(%lu) return(%d)", sock->Fd(),
                   static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset),
                   static_cast<unsigned long>(req->head.sequence_no), urma_ret);
    if (urma_ret != URMA_SUCCESS) {
        /* Clear the in-flight flag before Release: a stale sentinel value left behind
         * after slot reuse would fool the ack's null-check */
        req->head.user_ctx = 0;
        urma_sock->send_buf_->DeferRelease(buf_offset, real_size);
        UBS_SLOG_ERR("Urma post write_imm for an in-band control message failed so send-ring space is deferred-released "
                     "and the write returns EAGAIN; check jetty depth and link health. ( "
                     << "seq=" << seq_no << ", urma_ret=" << urma_ret << ", " << urma_sock->LogInfo() << " )");
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    /* POSIX: report the payload bytes committed, not the padded block. */
    urma_sock->GetStatistics().UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    return static_cast<ssize_t>(payload_len);
}

ssize_t DataTxPlanExecutor::WriteZeroCopy(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                                          uint32_t flags, std::vector<BlockRef> *owned_refs) noexcept
{
    UrmaSocketPtr urma_sock = RefStaticCast<UrmaSocket>(sock);
    if (UNLIKELY(urma_sock->send_buf_ == nullptr)) {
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
            UBS_SLOG_ERR("Allocating the BlockRef vector for a zero-copy write failed so the write returns ENOMEM; check "
                         "process memory and iovcnt. ( "
                         << "total=" << total << ", iovcnt=" << iovcnt << ", " << urma_sock->LogInfo() << " )");
            errno = ENOMEM;
            return -1;
        }
        ops_.FillBlockRefs(iov, iovcnt, *block_refs_ptr);
    }
    auto &block_refs = *block_refs_ptr;
    auto valid_count = static_cast<uint32_t>(block_refs.size());

    const uint32_t unit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto need_size = sizeof(UrmaCtrlMessage) + valid_count * sizeof(PageBufferInMessage);
    need_size = URMA_ROUND_UP_TO_UNIT(need_size, unit);

    uint64_t buf_offset = 0;
    PROF_START(URMA_ALLOC_SEND_BUF);
    if (!urma_sock->send_buf_->Allocate(need_size, buf_offset)) {
        PROF_END(URMA_ALLOC_SEND_BUF, false);
        /* Transient backpressure: the ring refills as acks return, so this is not fatal.
         * Permanent forms always have a root cause logged at ERR (beyond window / HandleErrorCqe). */
        UBS_VLOG_TRACE("socket(%d) allocate send buf with size(%lu) failed, cap(%lu) used(%lu) ava(%lu).", sock->Fd(),
                       need_size, urma_sock->send_buf_->Capacity(), urma_sock->send_buf_->Used(),
                       urma_sock->send_buf_->Available());
        delete block_refs_ptr;
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }
    PROF_END(URMA_ALLOC_SEND_BUF, true);

    UrmaTxOps::SgeContext ctx;
    ops_.SetupSgeContext(urma_sock, buf_offset, need_size, ctx);

    auto seq_no = __atomic_fetch_add(&ops_.seq_gen_, 1U, __ATOMIC_RELAXED);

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
            UBS_SLOG_ERR("WriteZeroCopy could not resolve a local target segment for a page buffer so the send buffer "
                         "is deferred-released and the write returns EINVAL; check allocator registration for iov "
                         "addresses. ( "
                         << "block_size_mb=" << std::dec << (allocator->get_block_size() >> 20U) << ", "
                         << urma_sock->LogInfo() << " )");
            head->user_ctx = 0;
            urma_sock->send_buf_->DeferRelease(buf_offset, need_size);
            errno = EINVAL;
            delete block_refs_ptr;
            ops_.ClearWritableIfBlocked(sock);
            return -1;
        }
        UBS_VLOG_TRACE("WriteZeroCopy: socket(%d) buf[%u] size=%u", sock->Fd(), i, bufs[i].size);
    }

    WriteImmData imm_data{PRE_WRITE, buf_offset / unit};
    urma_rw_wr_t rw = {.src = ctx.src_sg, .dst = ctx.dst_sg, .target_hint = 0, .notify_data = imm_data.data};

    auto user_ctx = SenderCRContext{CTRL_DATA_REQUEST, seq_no, ops_.fd_, urma_sock->CqeGeneration()}.value;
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
    const auto urma_ret = urma_sock->PostTrackedWrite(rw, user_ctx, seq_no);
    UBS_VLOG_TRACE("urma_socket_message: socket(%d) send req write_imm(%u:%u) seq(%lu) return(%d)", sock->Fd(),
                   static_cast<unsigned>(imm_data.ubsocket.opcode),
                   static_cast<unsigned>(imm_data.ubsocket.buffer_offset),
                   static_cast<unsigned long>(head->sequence_no), urma_ret);
    if (urma_ret != URMA_SUCCESS) {
        /* Post failure never produces an ack: clear the in-flight flag before Release so
         * a stale pointer left after slot reuse cannot be misjudged by a later ack */
        head->user_ctx = 0;
        urma_sock->send_buf_->DeferRelease(buf_offset, need_size);
        UBS_SLOG_ERR("Urma post write_imm for a PRE_WRITE request failed so send-ring space is deferred-released, block "
                     "refs are dropped, and the write returns EAGAIN; check jetty health. ( "
                     << "seq=" << seq_no << ", urma_ret=" << urma_ret << ", " << urma_sock->LogInfo() << " )");
        errno = EAGAIN;
        for (uint32_t i = 0; i < valid_count; i++) {
            block_refs[i].block->DecRef();
        }
        delete block_refs_ptr;
        ops_.ClearWritableIfBlocked(sock);
        return -1;
    }

    UBS_VLOG_TRACE("ctl_msg(seq_no=%lx, msg_size=%hu, data_count=%u, buf_count=%u, return %zu", seq_no,
                   head->message_size, static_cast<unsigned>(head->data_count), valid_count, total);
    auto &stats = urma_sock->GetStatistics();
    stats.UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    stats.UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
    return static_cast<ssize_t>(total);
}

ssize_t DataTxPlanExecutor::WriteLargeIO(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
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
        UBS_SLOG_ERR("multi_allocate failed for the large write block chain so the write returns ENOMEM; check "
                     "allocator free memory versus total payload size. ( "
                     << "total=" << total << ", block_count=" << block_count << ", "
                     << RefStaticCastToRaw<UrmaSocket>(sock)->LogInfo() << " )");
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

ssize_t DataTxPlanExecutor::WriteCompose(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                                         uint32_t bytes_to_be_copied, uint16_t large_count, uint32_t flags) noexcept
{
    (void)flags;
    auto *urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }

    if (UNLIKELY(urma_sock->send_buf_ == nullptr)) {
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
    if (UNLIKELY(!urma_sock->send_buf_->Allocate(alloc_size, buf_offset))) {
        delete block_refs_ptr;
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    UrmaTxOps::SgeContext sge;
    ops_.SetupSgeContext(urma_sock, buf_offset, alloc_size, sge);
    const auto seq_no = __atomic_fetch_add(&ops_.seq_gen_, 1U, __ATOMIC_RELAXED);
    char *dst = reinterpret_cast<char *>(sge.src_sges[0].addr);
    auto *head = reinterpret_cast<UrmaMessageHead *>(dst);
    SetupComposeHead(head, seq_no, alloc_size, iovcnt);

    ComposeEncodeCtx enc{dst, dst + sizeof(UrmaMessageHead), head, allocator, urma_sock->GetContext(), &block_refs};
    if (UNLIKELY(!UrmaTxComposeHelper::EncodeComposeSlices(enc, iov, iovcnt))) {
        urma_sock->send_buf_->DeferRelease(buf_offset, alloc_size);
        delete block_refs_ptr;
        ops_.ClearWritableIfBlocked(sock);
        errno = EINVAL;
        return -1;
    }
    UrmaTxComposeHelper::FinalizeComposeBlockRefs(block_refs_ptr, block_refs, enc.large_idx, head);
    return ops_.FinishComposeSend(sock, urma_sock, seq_no, buf_offset, alloc_size, sge, total, block_refs_ptr, head);
}

ssize_t DataTxPlanExecutor::WriteLargePath(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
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

/* ---- shared conn-buf send path (SEND_IMM via a shared conn-buf control page) ---- */

namespace {

void CopyIovPrefixLocal(const struct iovec *iov, int iovcnt, size_t len, uint8_t *dst) noexcept
{
    size_t copied = 0;
    for (int i = 0; i < iovcnt && copied < len; ++i) {
        const size_t n = std::min(static_cast<size_t>(iov[i].iov_len), len - copied);
        memcpy(dst + copied, iov[i].iov_base, n);
        copied += n;
    }
}

} // namespace

bool DataTxPlanExecutor::PostImmWithBuf(const SocketPtr &sock, SendBufRef &ref, uint64_t seqNo, IOOpcode opcode,
                                        uint32_t completeEnable, uint16_t messageSize, uint32_t dataCount,
                                        bool inlineCqe) noexcept
{
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    auto *head = reinterpret_cast<UrmaMessageHead *>(ref.addr);
    head->sequence_no = static_cast<uint32_t>(seqNo);
    head->data_offset = static_cast<uint32_t>(ref.buf_id);
    head->opcode = static_cast<uint32_t>(opcode);
    head->message_size = messageSize;
    head->data_count = dataCount;
    head->trace_time = ubsocket_get_timeNs();

    urma_sge_t src{};
    src.addr = reinterpret_cast<uint64_t>(ref.addr);
    src.len = ref.size;
    src.tseg = ref.seg;
    urma_send_wr_t wr{};
    wr.src = {.sge = &src, .num_sge = 1};
    WriteImmData imm{static_cast<uint64_t>(opcode), ref.buf_id};
    wr.imm_data = imm.data;

    /* Shared small IO releases the conn-buf page from the sender CQE, so the CQE context needs the
     * buf_id instead of the request seq. The message header still carries the real seq_no. */
    const auto cqe_type = inlineCqe ? CTRL_DATA_INLINE : CTRL_DATA_REQUEST;
    const auto cqe_payload = inlineCqe ? ref.buf_id : seqNo;
    const auto user_ctx = SenderCRContext{cqe_type, cqe_payload, ops_.fd_, urma_sock->CqeGeneration()}.value;
    const auto post = [&] {
        return urma_sock->Jetty()->PostSendImmWithBuf(wr, user_ctx, completeEnable);
    };
    return urma_sock->PostTrackedData(post, !inlineCqe) == URMA_SUCCESS;
}

ssize_t DataTxPlanExecutor::SendInlineShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt,
                                             size_t total) noexcept
{
    const uint32_t page_size = UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE;
    SendBufRef ref;
    PROF_START(URMA_ALLOC_SEND_BUF);
    const bool acquired = ops_.tx_buf_provider_->Acquire(page_size, page_size, ref);
    PROF_END(URMA_ALLOC_SEND_BUF, acquired && ref.addr != nullptr && ref.size >= URMA_INLINE_MESSAGE_CTRL_COST + 1U);
    if (UNLIKELY(!acquired || ref.addr == nullptr || ref.size < URMA_INLINE_MESSAGE_CTRL_COST + 1U)) {
        errno = EAGAIN;
        return -1;
    }

    const size_t payload_capacity = static_cast<size_t>(ref.size) - URMA_INLINE_MESSAGE_CTRL_COST;
    const size_t payload_len = std::min(total, payload_capacity);
    if (UNLIKELY(payload_len == 0)) {
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        errno = EAGAIN;
        return -1;
    }

    auto *head = reinterpret_cast<UrmaMessageHead *>(ref.addr);
    head->ms_ctx = PackMessageSizeUserCtx(ref.size, URMA_INLINE_USER_CTX_SENTINEL);
    /* Zero the 8-byte pad between the head and the block-aligned payload (no stale page bytes leak). */
    std::memset(ref.addr + sizeof(UrmaMessageHead), 0, URMA_INLINE_MESSAGE_CTRL_COST - sizeof(UrmaMessageHead));
    PROF_START(URMA_INLINE_MEM_CPY);
    CopyIovPrefixLocal(iov, iovcnt, payload_len, ref.addr + URMA_INLINE_MESSAGE_CTRL_COST);
    PROF_END(URMA_INLINE_MEM_CPY, true);

    const uint64_t seq_no = ops_.NextSeq();
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    const bool inline_cqe = urma_sock->InlineCqeReleaseEnabled();
    const uint32_t completeEnable = inline_cqe ? 1U : ((seq_no % (urma_sock->CalcJfsDepth() / 4) == 0) ? 1U : 0U);
    PROF_START(URMA_INLINE_POST);
    const bool posted = PostImmWithBuf(sock, ref, seq_no, WRITE_IN_BAND, completeEnable, ref.size,
                                       static_cast<uint32_t>(payload_len), inline_cqe);
    PROF_END(URMA_INLINE_POST, posted);
    if (UNLIKELY(!posted)) {
        head->user_ctx = 0;
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    urma_sock->GetStatistics().UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    return static_cast<ssize_t>(payload_len);
}

ssize_t DataTxPlanExecutor::SendComposeShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                                              uint32_t bytesToBeCopied, uint16_t largeCount) noexcept
{
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }
    auto *allocator = DataTxPreprocess::GetInstance().pool;
    if (UNLIKELY(allocator == nullptr)) {
        errno = ENOTCONN;
        return -1;
    }
    if (UNLIKELY(iovcnt <= 0 || bytesToBeCopied > UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE)) {
        errno = EINVAL;
        return -1;
    }

    SendBufRef ref;
    if (UNLIKELY(!ops_.tx_buf_provider_->Acquire(UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE,
                                                 UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE, ref) ||
                 ref.addr == nullptr)) {
        errno = EAGAIN;
        return -1;
    }

    auto *block_refs_ptr = new (std::nothrow) std::vector<BlockRef>(static_cast<size_t>(largeCount));
    if (UNLIKELY(block_refs_ptr == nullptr)) {
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        errno = EAGAIN;
        return -1;
    }
    auto &block_refs = *block_refs_ptr;

    auto *head = reinterpret_cast<UrmaMessageHead *>(ref.addr);
    head->first_slice_type = COMPOSE_SLICE_DATA;
    head->ms_ctx = PackMessageSizeUserCtx(static_cast<uint16_t>(bytesToBeCopied), 0);
    ComposeEncodeCtx enc{reinterpret_cast<char *>(ref.addr),
                         reinterpret_cast<char *>(ref.addr + sizeof(UrmaMessageHead)),
                         head,
                         allocator,
                         urma_sock->GetContext(),
                         &block_refs};
    if (UNLIKELY(!UrmaTxComposeHelper::EncodeComposeSlices(enc, iov, iovcnt))) {
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        delete block_refs_ptr;
        errno = EINVAL;
        return -1;
    }
    head->message_size = static_cast<uint16_t>(bytesToBeCopied);
    UrmaTxComposeHelper::FinalizeComposeBlockRefs(block_refs_ptr, block_refs, enc.large_idx, head);

    const uint64_t seq_no = ops_.NextSeq();
    const uint32_t completeEnable = (seq_no % (urma_sock->CalcJfsDepth() / 4) == 0) ? 1U : 0U;
    if (UNLIKELY(!PostImmWithBuf(sock, ref, seq_no, PRE_WRITE_COMPOSE, completeEnable,
                                 static_cast<uint16_t>(bytesToBeCopied), static_cast<uint32_t>(iovcnt)))) {
        head->user_ctx = 0;
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        if (block_refs_ptr != nullptr) {
            for (auto &br : *block_refs_ptr) {
                br.block->DecRef();
            }
            delete block_refs_ptr;
        }
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    urma_sock->GetStatistics().UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    if (largeCount > 0) {
        urma_sock->GetStatistics().UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
    }
    return static_cast<ssize_t>(total);
}

ssize_t DataTxPlanExecutor::SendLargeShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt,
                                            size_t total) noexcept
{
    auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
    if (UNLIKELY(urma_sock == nullptr || iov == nullptr || iovcnt <= 0 || total == 0)) {
        errno = EINVAL;
        return -1;
    }

    const size_t need_size = sizeof(UrmaCtrlMessage) + static_cast<size_t>(iovcnt) * sizeof(PageBufferInMessage);
    if (UNLIKELY(need_size > UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE)) {
        /* Too many descriptors for one shared page: keep the message on compose. */
        size_t ctrl_bytes = sizeof(UrmaMessageHead);
        uint16_t large_count = 0;
        for (int i = 0; i < iovcnt; ++i) {
            if (iov[i].iov_len <= URMA_COMPOSE_TINY_IO_MAX) {
                ctrl_bytes += sizeof(ComposeDataSlice) + iov[i].iov_len;
            } else {
                ctrl_bytes += sizeof(ComposePtrSlice);
                ++large_count;
            }
        }
        if (UNLIKELY(ctrl_bytes > UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE)) {
            errno = EINVAL;
            return -1;
        }
        return SendComposeShared(sock, iov, iovcnt, total, static_cast<uint32_t>(ctrl_bytes), large_count);
    }

    SendBufRef ref;
    if (UNLIKELY(!ops_.tx_buf_provider_->Acquire(UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE,
                                                 UrmaSetting::URMA_CONN_SHARED_BUF_PAGE_SIZE, ref) ||
                 ref.addr == nullptr || ref.size < need_size)) {
        errno = EAGAIN;
        return -1;
    }

    auto *block_refs_ptr = new (std::nothrow) std::vector<BlockRef>(static_cast<size_t>(iovcnt));
    if (UNLIKELY(block_refs_ptr == nullptr)) {
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        errno = ENOMEM;
        return -1;
    }
    auto &block_refs = *block_refs_ptr;
    ops_.FillBlockRefs(iov, iovcnt, block_refs);
    if (UNLIKELY(block_refs.size() != static_cast<size_t>(iovcnt))) {
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        delete block_refs_ptr;
        errno = EINVAL;
        return -1;
    }

    auto *head = reinterpret_cast<UrmaMessageHead *>(ref.addr);
    auto *bufs = reinterpret_cast<PageBufferInMessage *>(head + 1);
    auto *allocator = UrmaBackend::Instance().GetAllocator();
    auto socket_ctx = urma_sock->GetContext();
    for (int i = 0; i < iovcnt; ++i) {
        if (UNLIKELY(block_refs[i].block == nullptr || block_refs[i].length > UINT16_MAX)) {
            ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
            delete block_refs_ptr;
            errno = EINVAL;
            return -1;
        }
        bufs[i].addr = reinterpret_cast<uint64_t>(block_refs[i].block->data + block_refs[i].offset);
        bufs[i].size = static_cast<uint16_t>(block_refs[i].length);
        if (UNLIKELY(allocator->get_local_target_seg(socket_ctx, bufs[i].addr) == nullptr)) {
            ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
            delete block_refs_ptr;
            errno = EINVAL;
            return -1;
        }
    }

    const uint64_t seq_no = ops_.NextSeq();
    head->ms_ctx =
        PackMessageSizeUserCtx(static_cast<uint32_t>(need_size), reinterpret_cast<uintptr_t>(block_refs_ptr));
    head->trace_time = ubsocket_get_timeNs();
    for (auto &br : block_refs) {
        br.block->IncRef();
    }
    const uint32_t completeEnable = (seq_no % (urma_sock->CalcJfsDepth() / 4) == 0) ? 1U : 0U;
    if (UNLIKELY(!PostImmWithBuf(sock, ref, seq_no, PRE_WRITE, completeEnable, static_cast<uint16_t>(need_size),
                                 static_cast<uint32_t>(iovcnt)))) {
        head->user_ctx = 0;
        ops_.tx_buf_provider_->Release(ref.buf_id, ref.size);
        for (auto &br : block_refs) {
            br.block->DecRef();
        }
        delete block_refs_ptr;
        ops_.ClearWritableIfBlocked(sock);
        errno = EAGAIN;
        return -1;
    }

    urma_sock->GetStatistics().UpdateStats(StatCounters::TX_PACKET_COUNT, 1);
    urma_sock->GetStatistics().UpdateStats(StatCounters::LARGE_TX_COUNT, 1);
    return static_cast<ssize_t>(total);
}

} // namespace urma
} // namespace ubs
} // namespace ock

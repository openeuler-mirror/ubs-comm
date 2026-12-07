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
#ifndef UBS_COMM_URMA_DATA_TX_OPS_H
#define UBS_COMM_URMA_DATA_TX_OPS_H

#include <cstdint>
#include <vector>

#include "core/ubsocket_data_tx.h"
#include "fc/urma_fc_tx_credit_limiter.h"
#include "iobuf/expand_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_data_tx_plan.h"
#include "urma_data_tx_send_buf.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaTxOps : public DataTxOps {
public:
    explicit UrmaTxOps(int fd) : fd_(fd) {}

    ~UrmaTxOps() override = default;

    /*
     * Main send entry point (override of DataTxOps::WriteV). One pass builds the whole-list send
     * plan (TxPlanBuilder, see urma_data_tx_plan.h) which DataTxPlanExecutor::Execute then sends in order: inline
     * batches via WriteInline (RDMA WRITE_IMM with inline data), large batches via WriteLargePath.
     *
     * Each call submits once without waiting for buffer space. The caller retries any remainder.
     * Returns: bytes sent (may be less than the requested total), or -1 with errno set.
     */
    ssize_t WriteV(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept override;

    /*
     * Flush pending data to peer before close (override of DataTxOps::Flush).
     * Currently a no-op stub returning UBS_OK.
     */
    Result Flush(const SocketPtr &sock, uint32_t flags) noexcept override;

    /*
     * Trigger EPOLLOUT event on the socket (override of DataTxOps::TriggerPollOut).
     * Currently a no-op stub returning UBS_OK.
     */
    Result TriggerPollOut(const SocketPtr &sock, uint32_t flags) noexcept override;

    /* Accessors used by the shared conn-buf send helpers. */
    int Fd() const noexcept
    {
        return fd_;
    }

    uint64_t NextSeq() noexcept
    {
        return __atomic_fetch_add(&seq_gen_, 1U, __ATOMIC_RELAXED);
    }

    void ClearWritableOnBlocked(const SocketPtr &sock) noexcept
    {
        ClearWritableIfBlocked(sock);
    }

    /* Bind the per-connection conn-buf strategy assembled by UrmaSocket. Both handles are
     * non-owning; ownership stays with the socket. `shared_conn_buf` selects the send
     * implementation (SEND_IMM via shared conn-buf pages vs WRITE_IMM via the per-socket ring). */
    void SetConnBufResources(bool shared_conn_buf, SendBufProvider &provider) noexcept
    {
        shared_conn_buf_ = shared_conn_buf;
        tx_buf_provider_ = &provider;
    }

    void ClearConnBufResources() noexcept
    {
        tx_buf_provider_ = nullptr;
    }

private:
    /* One send attempt: may commit only part of the payload; EAGAIN means nothing was committed. */
    ssize_t WriteVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept;

    /* Append the segments of the valid iovec sequence covering [skip, skip + len) to `out` (fixed
     * capacity max_out); returns the number of segments appended. */
    static int MakeIovRange(const struct iovec *iov, int iovcnt, size_t skip, size_t len, struct iovec *out,
                            int max_out) noexcept;

    /*
     * Holds the source/destination SGE arrays for a single RDMA write operation.
     * The underlying send_buf (UrmaSockContinuousBuf) guarantees physically
     * contiguous allocations, so only one SGE per side is needed.
     */
    struct SgeContext {
        std::vector<urma_sge_t> src_sges; /* source SGE array (local send_buf) */
        std::vector<urma_sge_t> dst_sges; /* destination SGE array (remote recv_buf) */
        urma_sg_t src_sg;                 /* source scatter-gather descriptor */
        urma_sg_t dst_sg;                 /* destination scatter-gather descriptor */
    };

    /* Post the encoded COMPOSE message and finish: on POST failure release the send_buf and the
     * block references. Returns total committed bytes or -1 with errno set. */
    ssize_t FinishComposeSend(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t buf_offset,
                              size_t alloc_size, const SgeContext &sge, size_t total,
                              std::vector<BlockRef> *&block_refs_ptr, UrmaMessageHead *head) noexcept;

    /*
     * Scatter-gather copy from source iov entries into destination SGEs. Handles
     * source iov fragmentation across multiple dest SGE segments. Used to pack
     * the control header + user data into the send_buf before posting RDMA write.
     */
    void CopyFromIovToSendBuf(const struct iovec *iov, int iovcnt, const std::vector<urma_sge_t> &dest) noexcept;

    /*
     * Sets up src/dst SGE arrays for an RDMA write from local send_buf to remote
     * recv_buf. The allocation is guaranteed contiguous (UrmaSockContinuousBuf),
     * so only a single SGE is needed per side.
     */
    void SetupSgeContext(const UrmaSocketPtr &sock, uint64_t buf_offset, uint64_t alloc_size, SgeContext &ctx) noexcept;

    /*
     * Fills BlockRef descriptors for `iov`. If the view is a contiguous slice of the preprocessed
     * real_iov and the cache is valid, this is a plain copy (no get_mini_block_head traversal);
     * otherwise it falls back to deriving them from the iov addresses.
     */
    void FillBlockRefs(const struct iovec *iov, int iovcnt, std::vector<BlockRef> &block_refs) noexcept;

    /*
     * Checks if the send_buf has enough free space for at least one allocation
     * unit, indicating the socket is ready for more writes.
     */
    bool Writable(const SocketPtr &sock) noexcept;

    /*
     * LT support hook: called at WriteV EAGAIN exit. Clears EPOLLOUT reachability, then re-checks
     * send buffer. If still writable, refills via NotifyWritable (clear-then-check-then-refill
     * prevents lost wakeup race with notifier).
     */
    void ClearWritableIfBlocked(const SocketPtr &sock) noexcept;

    int fd_ = -1;          /* socket file descriptor */
    bool shared_conn_buf_{false}; /* SEND_IMM shared-page path vs WRITE_IMM ring path */
    uint64_t seq_gen_ = 0; /* atomic sequence number generator for request IDs */
    SendBufProvider *tx_buf_provider_{nullptr};
    friend class DataTxPlanExecutor;
};

ALWAYS_INLINE void UrmaTxOps::SetupSgeContext(const UrmaSocketPtr &sock, uint64_t buf_offset, uint64_t alloc_size,
                                              SgeContext &ctx) noexcept
{
    auto urma_sock = static_cast<UrmaSocket *>(sock.Get());
    ctx.src_sges.resize(1);
    ctx.dst_sges.resize(1);
    ctx.src_sges[0].addr = urma_sock->send_buf_addr_ + buf_offset;
    ctx.src_sges[0].len = static_cast<uint32_t>(alloc_size);
    ctx.src_sges[0].tseg = sock->SendSeg();
    ctx.dst_sges[0].addr = sock->rmt_recv_buf_addr_ + buf_offset;
    ctx.dst_sges[0].len = static_cast<uint32_t>(alloc_size);
    ctx.dst_sges[0].tseg = nullptr;
    ctx.dst_sges[0].user_tseg = &urma_sock->remote_user_tseg;

    ctx.src_sg = {.sge = ctx.src_sges.data(), .num_sge = 1};
    ctx.dst_sg = {.sge = ctx.dst_sges.data(), .num_sge = 1};
}

ALWAYS_INLINE void UrmaTxOps::ClearWritableIfBlocked(const SocketPtr &sock) noexcept
{
    auto urma_sock = dynamic_cast<UrmaSocket *>(sock.Get());
    if (urma_sock == nullptr) {
        return;
    }
    /* Clear bit first, then re-check and refill: prevents lost wakeup race with NotifyWritable */
    urma_sock->FetchAndReachEpollEvents(EPOLLOUT);
    if (Writable(sock)) {
        (void)urma_sock->NotifyWritable();
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_OPS_H

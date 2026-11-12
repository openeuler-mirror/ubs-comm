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
#include "iobuf/allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_blocking_waiter.h"
#include "urma_data_tx_plan.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaTxOps : public DataTxOps {
public:
    /*
     * The send plan generator is injected via the builder parameter as a non-owning pointer; it
     * defaults to ThresholdTxPlanBuilder (threshold splitting). In UBS_TX_PLAN_MODE=auto (default)
     * WriteVOnce overrides it per writev via SelectTxPlanBuilder. Future scenarios can swap in
     * other TxPlanBuilder implementations at the UrmaBackend assembly point.
     */
    explicit UrmaTxOps(int fd, TxPlanBuilder &builder = ThresholdTxPlanBuilder::Instance())
        : fd_(fd),
          plan_builder_(&builder)
    {
    }

    ~UrmaTxOps() override = default;

    /*
     * Main send entry point (override of DataTxOps::WriteV). One pass builds the whole-list send
     * plan (TxPlanBuilder, see urma_data_tx_plan.h) which ExecuteTxPlan then sends in order: inline
     * batches via WriteInline (RDMA WRITE_IMM with inline data), large batches via WriteLargePath.
     *
     * Large IO batches are all-or-nothing; the inline path may report a short write, which a blocking
     * fd finishes here and a non-blocking fd (or MSG_DONTWAIT) hands back to the caller.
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

private:
    /*
     * One WriteV() request and its progress. `iov` stays intact; `(iov_idx, iov_offset)` is the
     * cursor into it and is advanced by the bytes already committed, so a short-write retry never
     * rescans the committed prefix. `remainder` is reused instead of reallocated.
     */
    struct WriteRequest {
        WriteRequest(const struct iovec *list, int cnt, size_t len, uint32_t f) noexcept
            : iov(list),
              iovcnt(cnt),
              total(len),
              flags(f)
        {
        }

        const struct iovec *iov;
        int iovcnt;
        size_t total; /* valid bytes of the preprocessed list */
        uint32_t flags;
        size_t done = 0;       /* bytes already committed */
        int iov_idx = 0;       /* index of the first not-yet-committed entry in iov */
        size_t iov_offset = 0; /* consumed bytes inside iov[iov_idx] */
        std::vector<struct iovec> remainder;
    };

    /* Submit attempt over [req.done, req.total): the preprocessed list on the first attempt, the
     * narrowed remainder afterwards. Returns bytes committed (> 0) or -1 with errno set. */
    ssize_t SubmitOnce(const SocketPtr &sock, WriteRequest &req) noexcept;

    /* Advance the request cursor by `bytes` committed from the current view. Amortized O(1) per
     * consumed iov, so short-write retries never rescan the already-committed prefix. */
    static void AdvanceCursor(WriteRequest &req, size_t bytes) noexcept;

    /* Rebuild `remainder` as a view starting at the cursor when the cursor sits inside an iov. */
    static void BuildRemainderView(WriteRequest &req) noexcept;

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

    /*
     * Small IO path (≤ UBS_INLINE_DATA_THRESHOLD - header). Copies control message header +
     * user data into a send_buf allocation, then posts RDMA WRITE_IMM with
     * WRITE_IN_BAND opcode. Data arrives inline at the receiver's recv_buf.
     *
     * Returns: payload bytes sent (excludes header), or -1 with errno set.
     */
    ssize_t WriteInline(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags) noexcept;

    /*
     * Large IO path (with UBS_IO_FLAG_USE_BRPC_BLOCK). Builds PageBufferInMessage
     * descriptors for each BRPC Block in the iov, then posts RDMA WRITE_IMM with
     * PRE_WRITE opcode. The receiver uses these descriptors to issue RDMA READs
     * that pull the actual data. Sender's Blocks are IncRef'd to prevent premature
     * release; they are DecRef'd when POST_WRITE acknowledgement arrives.
     *
     * Returns: total bytes committed, or -1 with errno set.
     */
    ssize_t WriteZeroCopy(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags,
                          std::vector<BlockRef> *owned_refs = nullptr) noexcept;

    /*
     * Large IO path WITHOUT zero-copy. Allocates local Blocks, copies user data
     * from iov into them, then sends via WriteZeroCopy. The allocated Blocks are
     * ref-counted and freed by the POST_WRITE/DecRef path on the receiver side.
     *
     * Returns: total bytes committed, or -1 with errno set.
     */
    ssize_t WriteLargeIO(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags) noexcept;

    /*
     * Compose path: encode one PRE_WRITE_COMPOSE control message mixing small inline slices and
     * page-buffer descriptors (one slice per valid iov, original order), post it via
     * WRITE_IN_BAND and keep the referenced blocks alive until POST_WRITE returns.
     * Returns: total logical bytes committed, or -1 with errno set.
     */
    ssize_t WriteCompose(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t bytes_to_be_copied,
                         uint16_t large_count, uint32_t flags) noexcept;

    /* Post the encoded COMPOSE message and finish: on POST failure release the send_buf and the
     * block references. Returns total committed bytes or -1 with errno set. */
    ssize_t FinishComposeSend(const SocketPtr &sock, UrmaSocket *urma_sock, uint64_t seq_no, uint64_t buf_offset,
                              size_t alloc_size, const SgeContext &sge, size_t total,
                              std::vector<BlockRef> *&block_refs_ptr, UrmaMessageHead *head) noexcept;

    /*
     * Batch executor: walks the send plan in order and dispatches each batch by type —
     * INLINE via WriteInline, LARGE via WriteLargePath. Batch k spans [prev end_pos, end_pos),
     * the first batch starts at 0; intervals index the preprocessed valid-iov list. Stops at the
     * first error or short write and reports the
     * committed prefix (POSIX); EAGAIN means nothing was committed.
     * Returns: bytes sent (may be less than the requested total), or -1 with errno set.
     */
    ssize_t ExecuteTxPlan(const SocketPtr &sock, const struct iovec *iov, const TxPlan &plan, uint32_t flags) noexcept;

    /*
     * One accumulated large batch. merge_repack (set by the Merge builder, if enabled) repacks into fresh pool
     * blocks via WriteLargeIO; otherwise BRPC-block backed iovs go zero-copy via WriteZeroCopy and
     * non-BRPC iovs via WriteLargeIO. All-or-nothing per call.
     */
    ssize_t WriteLargePath(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total, uint32_t flags,
                           bool merge_repack) noexcept;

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
    uint64_t seq_gen_ = 0; /* atomic sequence number generator for request IDs */
    /* Send plan generator (constructor-injected, non-owning pointer) */
    TxPlanBuilder *plan_builder_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_OPS_H

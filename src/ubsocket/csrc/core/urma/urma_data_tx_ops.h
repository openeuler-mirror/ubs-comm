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
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaTxOps : public DataTxOps {
public:
    explicit UrmaTxOps(int fd)
    {
        fd_ = fd;
    }

    ~UrmaTxOps() override = default;

    /*
     * Main send entry point (override of DataTxOps::WriteV). Dispatches by size:
     *   total ≤ UrmaInlineDataThreshold  → WriteInline  (RDMA WRITE_IMM with inline data)
     *   otherwise                        → WriteBatched (split-send in ordered batches, see below)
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
     * One WriteV() request and its progress. `iov` stays intact so every attempt can re-derive the
     * remainder from `done`, and `remainder` is reused instead of reallocated.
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
        size_t total; /* valid bytes of the caller's list */
        uint32_t flags;
        size_t done = 0; /* bytes already committed */
        std::vector<struct iovec> remainder;
    };

    /* Submit attempt over [req.done, req.total): the caller's list on the first attempt, the
     * narrowed remainder afterwards. Returns bytes committed (> 0) or -1 with errno set. */
    ssize_t SubmitOnce(const SocketPtr &sock, WriteRequest &req) noexcept;

    /* One send attempt: may commit only part of the payload; EAGAIN means nothing was committed. */
    ssize_t WriteVOnce(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept;

    /* Shared accounting for WriteV()/WriteVOnce(): null and zero-length iovecs contribute nothing. */
    static size_t SumValidIov(const struct iovec *iov, int iovcnt) noexcept;

    /* Collect the segments of the valid iovec sequence covering [skip, skip + len) into `out`. */
    static void MakeIovRange(const struct iovec *iov, int iovcnt, size_t skip, size_t len,
                             std::vector<struct iovec> &out) noexcept;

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
     * Small IO path (≤URMA_INLINE_DATA_THRESHOLD). Copies control message header +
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
    ssize_t WriteZeroCopy(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags) noexcept;

    /*
     * Large IO path WITHOUT zero-copy. Allocates local Blocks, copies user data
     * from iov into them, then sends via WriteZeroCopy. The allocated Blocks are
     * ref-counted and freed by the POST_WRITE/DecRef path on the receiver side.
     *
     * Returns: total bytes committed, or -1 with errno set.
     */
    ssize_t WriteLargeIO(const SocketPtr &sock, const iovec *iov, int iovcnt, size_t total, uint32_t flags) noexcept;

    /*
     * Split-send dispatcher for requests whose valid total exceeds the inline threshold.
     * Sending the whole list as one large-IO ctrl message forces the receiver to pull every
     * byte before the upper layer sees the first message, and holds the send_buf slot until
     * that single ack — under load this pins the send ring and inflates first-message latency.
     * Instead the list is walked in order and cut into batches:
     *   - a small iov accumulates into the inline batch while the running total stays within
     *     UrmaInlineDataThreshold; the batch is flushed through WriteInline when the next
     *     small iov would overflow it (or at the end of the list);
     *   - an iov that alone exceeds the threshold goes to the large batch, flushed through
     *     the large path once it holds more than UrmaSetting::UBS_WRITE_LARGE_THRESHOLD iovs
     *     (or at the end of the list);
     *   - a type switch flushes the pending opposite batch immediately, even when it holds a
     *     single iov below its own flush threshold (ordering beats batching): a small iov
     *     flushes a pending large batch, and a large iov flushes a pending inline batch that
     *     has not overflowed yet. Each batch therefore reaches the wire as early as possible.
     * Ordering (highest priority): the two batches are never simultaneously non-empty, so
     * wire order always equals iov order with no reshuffling.
     * Zero-allocation: a batch is an index interval into the caller's iov array (single cursor
     * + type flag, no per-call heap containers). Interval totals come from SumValidIov so
     * interleaved null/empty entries contribute nothing, and the large threshold counts valid
     * large iovs rather than the interval length for the same reason.
     * Stops at the first error or short write and reports the committed prefix (POSIX).
     * Returns: bytes sent (may be less than the requested total), or -1 with errno set.
     */
    ssize_t WriteBatched(const SocketPtr &sock, const struct iovec *iov, int iovcnt, uint32_t flags) noexcept;

    /*
     * One accumulated large batch: WriteZeroCopy for BRPC-block backed iovs (zero copy),
     * WriteLargeIO otherwise (copy into pool blocks first). All-or-nothing per call.
     */
    ssize_t WriteLargePath(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                           uint32_t flags) noexcept;

    /*
     * Flush helpers used by WriteBatched. `batch` points into the caller's iov array (an index
     * interval) and may contain null/zero-length entries; the batch total is derived via
     * SumValidIov so those entries contribute nothing — totals stay sourced from a single
     * function. Both add the bytes committed by this flush to `committed` and return true when
     * the walk may continue; false means stop and report — either an error (errno set) or a
     * short write whose remainder the caller retries in order.
     */
    bool FlushInlineBatch(const SocketPtr &sock, const struct iovec *batch, int count, uint32_t flags,
                          size_t &committed) noexcept;
    bool FlushLargeBatch(const SocketPtr &sock, const struct iovec *batch, int count, uint32_t flags,
                         size_t &committed) noexcept;

    /*
     * Scatter-gather copy from source iov entries into destination SGEs. Handles
     * source iov fragmentation across multiple dest SGE segments. Used to pack
     * the control header + user data into the send_buf before posting RDMA write.
     */
    void CopyFromIovToSendBuf(const std::vector<iovec> &iov, const std::vector<urma_sge_t> &dest) noexcept;

    /*
     * Sets up src/dst SGE arrays for an RDMA write from local send_buf to remote
     * recv_buf. The allocation is guaranteed contiguous (UrmaSockContinuousBuf),
     * so only a single SGE is needed per side.
     */
    void SetupSgeContext(const UrmaSocketPtr &sock, uint64_t buf_offset, uint64_t alloc_size, SgeContext &ctx) noexcept;

    /*
     * Builds a vector of BlockRef descriptors from the iov entries. Each BRPC
     * Block backing an iov entry is identified via get_mini_block_head(). Skipped
     * entries (null base or zero length) are excluded.
     */
    void BuildBlockRefs(const struct iovec *iov, int iovcnt, std::vector<BlockRef> &block_refs) noexcept;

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
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_OPS_H

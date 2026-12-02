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
#ifndef UBS_COMM_URMA_DATA_TX_PLAN_EXECUTOR_H
#define UBS_COMM_URMA_DATA_TX_PLAN_EXECUTOR_H

#include <sys/uio.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "common/ubsocket_defines.h"
#include "core/ubsocket_data_tx.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_data_tx_plan.h"
#include "urma_data_tx_send_buf.h"
#include "urma_io_buf_pool.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaTxOps;

/**
 * @brief Executor of a built TX plan
 *
 * Walks the ordered batches of a TxPlan and dispatches each one to the matching send path
 * (INLINE/COMPOSE/LARGE). The iovec list is not passed in: the executor reads the valid iov list
 * produced by DataTxPreprocess (or the merged view recorded in the plan).
 */
class DataTxPlanExecutor {
public:
    explicit DataTxPlanExecutor(UrmaTxOps &ops, bool shared_conn_buf) noexcept
        : ops_(ops),
          shared_conn_buf_(shared_conn_buf)
    {
    }

    /*
     * Execute the plan batch by batch: batch k spans [previous end_pos, end_pos), the first batch
     * starts at 0; intervals index the preprocessed valid-iov list (or plan.merged_iovs when the
     * builder rewrote the list). Stops at the first error or short write and reports the committed
     * prefix (POSIX); EAGAIN means nothing was committed.
     * Returns: bytes sent (may be less than the requested total), or -1 with errno set.
     */
    ssize_t Execute(const SocketPtr &sock, const TxPlan &plan, uint32_t flags, bool &credit_denied) noexcept;

private:
    /*
     * Small IO path (≤ UBS_INLINE_DATA_THRESHOLD - header). Copies control message header +
     * user data into a send_buf allocation, then posts RDMA WRITE_IMM with
     * WRITE_IN_BAND opcode. Data arrives inline at the receiver's recv_buf.
     *
     * Returns: payload bytes sent (excludes header), or -1 with errno set.
     */
    ssize_t WriteInline(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                        uint32_t flags) noexcept;

    /*
     * DIRECT zero-copy path: sends the caller's pool-backed buffer(s) as-is via SEND_WITH_IMM,
     * no UrmaMessageHead and no send_buf allocation. Each logical iov is cut into <=4K chunks
     * that never cross a 64K mini-block boundary; every chunk is one SEND with an independent
     * seq and one extra Block reference (released by its own completion CQE). Routing/framing
     * bytes live in the imm (DIRECT_SEND opcode); fd/gen are stamped by the jetty. Falls back to
     * the inline path for any iov that is not pool-backed.
     *
     * Returns: bytes committed (may be short on EAGAIN), or -1 with errno set.
     */
    ssize_t SendDirect(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                        uint32_t flags) noexcept;

    /*
     * Large IO path (with UBS_IO_FLAG_USE_BRPC_BLOCK). Builds PageBufferInMessage
     * descriptors for each BRPC Block in the iov, then posts RDMA WRITE_IMM with
     * PRE_WRITE opcode. The receiver uses these descriptors to issue RDMA READs
     * that pull the actual data. Sender's Blocks are IncRef'd to prevent premature
     * release; they are DecRef'd when POST_WRITE acknowledgement arrives.
     *
     * Returns: total bytes committed, or -1 with errno set.
     */
    ssize_t WriteZeroCopy(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total, uint32_t flags,
                          std::vector<BlockRef> *owned_refs = nullptr) noexcept;

    /*
     * Large IO path WITHOUT zero-copy. Allocates local Blocks, copies user data
     * from iov into them, then sends via WriteZeroCopy. The allocated Blocks are
     * ref-counted and freed by the POST_WRITE/DecRef path on the receiver side.
     *
     * Returns: total bytes committed, or -1 with errno set.
     */
    ssize_t WriteLargeIO(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                         uint32_t flags) noexcept;

    /*
     * Compose path: encode one PRE_WRITE_COMPOSE control message mixing small inline slices and
     * page-buffer descriptors (one slice per valid iov, original order), post it via
     * WRITE_IN_BAND and keep the referenced blocks alive until POST_WRITE returns.
     * Returns: total logical bytes committed, or -1 with errno set.
     */
    ssize_t WriteCompose(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                         uint32_t bytes_to_be_copied, uint16_t large_count, uint32_t flags) noexcept;

    /*
     * One accumulated large batch. merge_repack (set by the Merge builder, if enabled) repacks into fresh pool
     * blocks via WriteLargeIO; otherwise BRPC-block backed iovs go zero-copy via WriteZeroCopy and
     * non-BRPC iovs via WriteLargeIO. All-or-nothing per call.
     */
    ssize_t WriteLargePath(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total, uint32_t flags,
                           bool merge_repack) noexcept;

    /*
     * Shared conn-buf counterparts of the three writers above: SEND_WITH_IMM via a shared 4K
     * page instead of WRITE_WITH_IMM via the per-socket ring (hence the Send* prefix). They use
     * the ops helpers (NextSeq, FillBlockRefs, ClearWritableIfBlocked, tx_buf_provider_) via the
     * existing friend access.
     */
    ssize_t SendInlineShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total) noexcept;
    ssize_t SendComposeShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total,
                              uint32_t bytesToBeCopied, uint16_t largeCount) noexcept;
    ssize_t SendLargeShared(const SocketPtr &sock, const struct iovec *iov, int iovcnt, size_t total) noexcept;

    /* Fill and post the shared-page control message with SEND_IMM. `inlineCqe` selects the
     * CTRL_DATA_INLINE / buf_id CQE convention negotiated with the peer. */
    bool PostImmWithBuf(const SocketPtr &sock, SendBufRef &ref, uint64_t seqNo, IOOpcode opcode,
                        uint32_t completeEnable, uint16_t messageSize, uint32_t dataCount,
                        bool inlineCqe = false) noexcept;

private:
    UrmaTxOps &ops_;             /* owner of the send buffer/helpers the batches use */
    const bool shared_conn_buf_; /* SEND_IMM shared-page path vs WRITE_IMM ring path; ctor-injected */
};

/*
 * Wire encoder for PRE_WRITE_COMPOSE. Shared by the ring executor (WriteCompose) and the
 * shared conn-buf send path: both must produce byte-identical slice layout. `prev` carries the
 * just-emitted slice so its next_slice_type can be patched once the following type is known.
 */
struct ComposePrevSlice {
    bool valid{false};
    bool small{false};
    uint32_t offset{0};
    uint32_t size{0};
    uint64_t addr{0};
};

struct ComposeEncodeCtx {
    char *dst;
    char *p;
    UrmaMessageHead *head;
    UrmaIoBufferPool *allocator;
    UrmaContextPtr socket_ctx;
    std::vector<BlockRef> *block_refs;
    uint32_t large_idx{0};
    bool first{true};
    ComposePrevSlice prev;
};

class UrmaTxComposeHelper {
public:
    ALWAYS_INLINE static bool EncodeComposeSlices(ComposeEncodeCtx &c, const struct iovec *iov, int iovcnt) noexcept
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

    ALWAYS_INLINE static void FinalizeComposeBlockRefs(std::vector<BlockRef> *&refs_ptr, std::vector<BlockRef> &refs,
                                                       uint32_t large_idx, UrmaMessageHead *head) noexcept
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
        __atomic_store_n(&head->ms_ctx,
                         PackMessageSizeUserCtx(head->message_size, reinterpret_cast<uintptr_t>(refs_ptr)),
                         __ATOMIC_RELEASE);
        for (auto &ref : refs) {
            ref.block->IncRef();
        }
    }

private:
    ALWAYS_INLINE static void PatchPrevComposeSlice(ComposeEncodeCtx &c, uint8_t next_type) noexcept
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

    ALWAYS_INLINE static void EncodeComposeDataSlice(ComposeEncodeCtx &c, const struct iovec &v) noexcept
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

    ALWAYS_INLINE static bool EncodeComposePtrSlice(ComposeEncodeCtx &c, const struct iovec &v) noexcept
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
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_PLAN_EXECUTOR_H

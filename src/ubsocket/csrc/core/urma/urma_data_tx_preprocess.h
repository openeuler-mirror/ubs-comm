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
#ifndef UBS_COMM_URMA_DATA_TX_PREPROCESS_H
#define UBS_COMM_URMA_DATA_TX_PREPROCESS_H

#include <sys/uio.h>
#include <cstdint>
#include "iobuf/ubsocket_iobuf.h"
#include "urma_backend.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * Data-plane TX preprocessing: owns the logic that prepares a writev iovec list before the send
 * plan is built (valid-iov filtering, byte accounting, size classification) and the merge-mode
 * per-iov precompute. Kept separate from UrmaTxOps so the preprocessing rules have a single home.
 */
class DataTxPreprocess {
public:
    static DataTxPreprocess &GetInstance() noexcept
    {
        thread_local DataTxPreprocess instance;
        return instance;
    }
    ~DataTxPreprocess() noexcept = default;

    DataTxPreprocess(const DataTxPreprocess &) = delete;
    DataTxPreprocess &operator=(const DataTxPreprocess &) = delete;

    /* needBlockRefs: also cache BlockRef (block head/offset/length) for each valid iov, so the
     * BRPC zero-copy path does not need a second iov traversal. */
    bool Prepare(const struct iovec *iov, int iovcnt, bool needBlockRefs = false) noexcept;
    void Reset() noexcept;

    /*
     * Merge-only precompute over the exact view passed to MergeTxPlanBuilder::Build:
     *  - per iov: owning mini block head (0 when not pool-resident or spanning a block) and the
     *    end of the whole list's span inside that block (removes Merge's per-group span scan);
     *  - sorted iov start/end plus prefix max end (turns the per-copy bound scan into a binary
     *    search).
     * Cost: one O(n log n) precompute per Build instead of O(n^2) inside the merge loop.
     */
    void PrepareMergeView(const struct iovec *iov, int iovcnt) noexcept;

    // 全生命周期不变的变量
    UrmaIoBufferPool *pool{nullptr};
    uint32_t miniBlockSize{0};
    uint32_t fullIoSize{0};

    // 每次IO都发生变化的变量
    struct iovec realIov[UrmaSetting::MAX_TX_IOV_CNT]{};
    int realIovCnt{0};
    size_t totalBytes{0};
    uint16_t tinyIovCnt{0};   // len <= URMA_COMPOSE_TINY_IO_MAX (100B)
    uint16_t smallIovCnt{0};  // tiny < len <= UBS_INLINE_DATA_THRESHOLD (default 2K)
    uint16_t mediumIovCnt{0}; // small < len < URMA_MEDIUM_IO_MAX_SIZE (24K)
    uint16_t largeIovCnt{0};  // len >= URMA_MEDIUM_IO_MAX_SIZE (24K)
    bool allInRange{true};
    BlockRef blockRefs[UrmaSetting::MAX_TX_IOV_CNT]{}; /* valid when blockRefsValid */
    bool blockRefsValid{false};

    /* PrepareMergeView output, indexed like the view it was built from. */
    uintptr_t mergeBlockHead[UrmaSetting::MAX_TX_IOV_CNT]{};
    uintptr_t mergeSpanEnd[UrmaSetting::MAX_TX_IOV_CNT]{};
    int16_t mergeRangeIdx[UrmaSetting::MAX_TX_IOV_CNT]{}; /* index into the per-block range table */

    /* Merge copy-bound precompute: every valid iov start/end sorted by start, plus the running max
     * end. Lets the per-copy destination bound use binary search instead of rescanning all iovs. */
    uintptr_t mergeSortedStart[UrmaSetting::MAX_TX_IOV_CNT]{};
    uintptr_t mergeSortedEnd[UrmaSetting::MAX_TX_IOV_CNT]{};
    uintptr_t mergePrefixMaxEnd[UrmaSetting::MAX_TX_IOV_CNT]{};
    int mergeSortedCnt{0};

private:
    DataTxPreprocess() noexcept;

    /* PrepareMergeView stages. */
    void PrepareMergeBlockInfo(const struct iovec *iov, int n) noexcept;
    void PrepareMergeSortedRanges(const struct iovec *iov, int n) noexcept;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_PREPROCESS_H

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
#include "urma_tx_plan.h"

#include "common/ubsocket_defines.h"
#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

bool ThresholdTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        return true; /* Empty input: produce an empty plan, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        return false; /* Over capacity: the caller translates it to EINVAL (writev(2) IOV_MAX semantics) */
    }

    const uint32_t threshold = UrmaSetting::UBS_INLINE_DATA_THRESHOLD - URMA_INLINE_MESSAGE_CTRL_COST;
    const size_t largeLimit = static_cast<size_t>(UrmaSetting::UBS_WRITE_LARGE_THRESHOLD);

    /* State machine equivalent entry-by-entry to the original WriteVOnce batching logic. At most
     * one unsplit batch exists at any time, described by four state variables: hasUnsplitBatch
     * (existence), batchIsLarge (batch type), batchCount/batchBytes (accumulators).
     * Invariant: hasUnsplitBatch == false => the accumulators are already zero (zero at start,
     * or zeroed on split), so opening a new batch only needs to set the flag.
     * A batch opens only when a valid iov joins it, and an open batch always has valid content,
     * so every plan batch interval contains at least one valid iov (batch count <= valid iov
     * count <= CAPACITY, Append needs no bounds guard). */
    bool hasUnsplitBatch = false;
    bool batchIsLarge = false;
    /* Valid iov count of the current batch, used only by large batches for the threshold check;
     * the interval length cannot replace it: null/empty iovs inside the interval must not count */
    size_t batchCount = 0;
    /* Running sum of the current batch's valid bytes */
    size_t batchBytes = 0;

    /* Split the current batch: freeze [previous endPos, endPos) into one plan entry; the batch
     * takes no further iovs from here on. LARGE/INLINE is decided solely here; the split also
     * zeroes the accumulators (maintaining the head invariant) */
    const auto splitBatch = [&](int16_t endPos) noexcept {
        plan.Append(endPos, batchIsLarge ? TxBatchType::LARGE : TxBatchType::INLINE, batchBytes);
        hasUnsplitBatch = false;
        batchCount = 0;
        batchBytes = 0;
    };

    for (int i = 0; i < iovcnt; ++i) {
        const size_t len = iov[i].iov_len;
        if (iov[i].iov_base == nullptr || len == 0) {
            continue; /* Same semantics as SumValidIov: sparse iovs are excluded from batches and totalBytes */
        }
        plan.totalBytes += len;
        const bool isLarge = len > threshold;

        /* Type switch: an unsplit opposite-type batch is split immediately (even a single-iov
         * batch goes first; ordering wins over batching), so the receiver perceives accumulated
         * messages as early as possible; wire order is naturally preserved as batches are cut at
         * the switch points */
        if (hasUnsplitBatch && batchIsLarge != isLarge) {
            splitBatch(static_cast<int16_t>(i));
        }
        if (!hasUnsplitBatch) { /* Open a new batch ("none" or "just split"); invariant keeps accumulators zero */
            hasUnsplitBatch = true;
            batchIsLarge = isLarge;
        }

        batchBytes += len;
        /* Maintenance pitfall: ++batchCount is a side effect inside a condition and must run only
         * on the large path (the && short-circuit keeps the small path from triggering it); the
         * !isLarge guard on the else-if below cannot be dropped: a large iov (len > threshold)
         * always pushes batchBytes above threshold, and without the guard the small-batch split
         * branch would be taken wrongly, labeling a LARGE batch INLINE with a shifted split
         * point, changing wire behavior. */
        if (isLarge && ++batchCount > largeLimit) {
            /* Large batch: once the count exceeds largeLimit the whole batch (current iov
             * included) is split; the next valid iov opens a new batch (the tail split skips
             * empty intervals thanks to this) */
            splitBatch(static_cast<int16_t>(i + 1));
        } else if (!isLarge && batchBytes > threshold) {
            /* Small batch: on byte overflow split at i (excluding the current iov); the current
             * iov restarts the accumulation in place, the batch stays open, no reopen needed */
            plan.Append(static_cast<int16_t>(i), TxBatchType::INLINE, batchBytes - len);
            batchBytes = len;
        }
    }

    /* Tail split: when hasUnsplitBatch is set the batch surely holds a valid iov (opening implies
     * one), no empty-interval risk */
    if (hasUnsplitBatch) {
        splitBatch(static_cast<int16_t>(iovcnt));
    }
    return true;
}

} // namespace urma
} // namespace ubs
} // namespace ock

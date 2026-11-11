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

#include <algorithm>
#include <cstring>
#include <new>

#include "common/ubsocket_defines.h"
#include "iobuf/ubsocket_iobuf.h"
#include "urma_backend.h"
#include "urma_data_tx_preprocess.h"
#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

void TxPlan::Reset() noexcept
{
    count = 0;
    totalBytes = 0;
    mergedCount = 0;
    mergeRepack = false;
}

bool ThresholdTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_THRESHOLD);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_THRESHOLD, false); /* empty input, 统计为false，不记录耗时*/
        return true;                              /* Empty input: produce an empty plan, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > UrmaSetting::MAX_TX_IOV_CNT)) {
        iovcnt = UrmaSetting::MAX_TX_IOV_CNT;
    }

    const uint32_t threshold = UrmaSetting::UBS_INLINE_DATA_THRESHOLD - URMA_INLINE_MESSAGE_CTRL_COST;
    const size_t largeLimit = static_cast<size_t>(UrmaSetting::UBS_WRITE_LARGE_THRESHOLD);
    const size_t smallLimit = static_cast<size_t>(UrmaSetting::UBS_WRITE_SMALL_THRESHOLD);

    /* State machine equivalent entry-by-entry to the original WriteVOnce batching logic. At most
     * one unsplit batch exists at any time, described by four state variables: hasUnsplitBatch
     * (existence), batchIsLarge (batch type), batchCount/batchBytes (accumulators).
     * Invariant: hasUnsplitBatch == false => the accumulators are already zero (zero at start,
     * or zeroed on split), so opening a new batch only needs to set the flag.
     * A batch opens only when a valid iov joins it, and an open batch always has valid content,
     * so every plan batch interval contains at least one valid iov (batch count <= valid iov
     * count <= UrmaSetting::MAX_TX_IOV_CNT, Append needs no bounds guard). */
    bool hasUnsplitBatch = false;
    bool batchIsLarge = false;
    /* Valid iov count of the current batch. The batch is homogeneous in type (a type switch
     * splits it), so one counter serves both the large-iov limit and the small-iov merge limit */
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
        ++batchCount;
        /* Count/byte caps. Large batch: once it holds more than largeLimit iovs (current iov
         * included) the whole batch is split. Small batch: cut BEFORE the current iov once
         * adding it would exceed smallLimit or the byte threshold, and the current iov restarts
         * the accumulation in place (the batch stays open, so it needs no reopen). isLarge must
         * gate the two branches: a large iov always pushes batchBytes above threshold, and
         * without the check the small split branch would mislabel a LARGE batch INLINE. */
        if (isLarge) {
            if (batchCount > largeLimit) {
                splitBatch(static_cast<int16_t>(i + 1));
            }
        } else if (batchBytes > threshold || batchCount > smallLimit) {
            plan.Append(static_cast<int16_t>(i), TxBatchType::INLINE, batchBytes - len);
            batchBytes = len;
            batchCount = 1;
        }
    }

    /* Tail split: when hasUnsplitBatch is set the batch surely holds a valid iov (opening implies
     * one), no empty-interval risk */
    if (hasUnsplitBatch) {
        splitBatch(static_cast<int16_t>(iovcnt));
    }
    PROF_END(_URMA_TX_PLAN_THRESHOLD, true);
    return true;
}

bool MergeTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_MERGE);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false); /* empty input, 统计为false，不记录耗时，只统计实际merge的时间*/
        return true;                          /* Empty input: produce an empty plan, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > UrmaSetting::MAX_TX_IOV_CNT)) {
        iovcnt = UrmaSetting::MAX_TX_IOV_CNT;
    }

    if (UNLIKELY(static_cast<size_t>(iovcnt) < UrmaSetting::UBS_TX_MERGE_MAX_IOVCNT)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }

    /* Mini-block identity and the block-payload batch bound both need the io buffer pool;
     * without it (partial init) fall back to threshold planning over the caller's list. */
    auto &pre = DataTxPreprocess::GetInstance();
    if (UNLIKELY(pre.pool == nullptr)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }
    pre.PrepareMergeView(iov, iovcnt);

    int mergedCnt = 0;
    int i = 0;
    while (i < iovcnt) {
        char *const start = static_cast<char *>(iov[i].iov_base);
        const size_t baseLen = iov[i].iov_len;
        plan.totalBytes += baseLen; /* every valid iov counts exactly once (opener here) */

        /* Only pool-resident iovs carry a mini-block identity; anything else (plain malloc
         * memory, escape blocks) is emitted as-is and never merged. Block membership is
         * precomputed once by PrepareMergeView. */
        const uintptr_t blockHead = pre.mergeBlockHead[i];
        const uintptr_t blockEnd = blockHead == 0 ? 0 : blockHead + pre.miniBlockSize;
        if (UNLIKELY(blockHead == 0)) {
            plan.mergedIovs[mergedCnt].iov_base = start;
            plan.mergedIovs[mergedCnt].iov_len = baseLen;
            ++mergedCnt;
            ++i;
            continue;
        }

        /* Absorb subsequent iovs into the merged entry [start, curEnd): physically
         * contiguous same-block iovs extend the merge in place (zero copy); non-contiguous
         * ones may be copied into a gap of the block. Copy destination bounds (enforced by
         * the memcpy guard below):
         *  - inside the mini block AND inside this list's own span in the block (spanEnd):
         *    bytes beyond the span may back other in-flight writev lists or previously
         *    repacked data even when no iov of this list covers them;
         *  - not overlapping ANY valid iov of the caller's list — critically including
         *    EARLIER-indexed iovs that physically FOLLOW this group. The brpc layout is
         *    [body][header] per message with iov order [header, body]: a group opened at a
         *    body has the leading header iov sitting right behind it, and the old
         *    forward-only (k > j) guard let the memcpy overwrite that header, corrupting
         *    the wire stream (peer saw shifted/duplicated PRPC headers and framing drift);
         *  - not overlapping any merged entry already emitted for this block.
         * With these guards a copy only ever touches gap bytes inside the list's own span;
         * dense upper-layer layouts (brpc) leave no such gaps and the merge degenerates to
         * a 1:1 view — the LARGE-path repack in UrmaTxOps::WriteLargePath delivers the
         * block-granularity coalescing for such layouts. */
        const uintptr_t spanEnd = pre.mergeSpanEnd[i]; /* end of this list's span inside the block */

        char *curEnd = start + baseLen;
        int j = i + 1;
        while (j < iovcnt) {
            char *const src = static_cast<char *>(iov[j].iov_base);
            const size_t len = iov[j].iov_len;

            const bool sameBlock = pre.mergeBlockHead[j] == blockHead;
            if (sameBlock && src == curEnd) {
                curEnd = src + len; /* contiguous: extend the merge in place */
                plan.totalBytes += len;
                ++j;
                continue;
            }

            /* Copy guard: bound the destination [curEnd, curEnd + len) by the nearest
             * protected range start — any valid iov of the list (ANY index, not only k > j)
             * and every merged entry already emitted — and by spanEnd/blockEnd. A protected
             * range straddling curEnd leaves no room at all. The source itself is a list
             * iov, so the bound also guarantees the copy never overlaps its own source.
             * Iov starts/ends are precomputed sorted by PrepareMergeView, so the iov part of the
             * bound is a binary search; the merged-entry part stays O(mergedCnt). */
            const uintptr_t destStart = reinterpret_cast<uintptr_t>(curEnd);
            uintptr_t bound = std::min(blockEnd, spanEnd);
            int lo = 0;
            int hi = pre.mergeSortedCnt;
            while (lo < hi) {
                const int mid = (lo + hi) / 2;
                if (pre.mergeSortedStart[mid] < destStart) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            if (lo > 0 && pre.mergePrefixMaxEnd[lo - 1] > destStart) {
                bound = destStart; /* some earlier iov straddles the destination start: no room */
            } else if (lo < pre.mergeSortedCnt && pre.mergeSortedStart[lo] < bound) {
                bound = pre.mergeSortedStart[lo]; /* nearest iov start at/after the destination */
            }
            for (int m = 0; m < mergedCnt; ++m) {
                const uintptr_t ms = reinterpret_cast<uintptr_t>(plan.mergedIovs[m].iov_base);
                const uintptr_t me = ms + plan.mergedIovs[m].iov_len;
                if (ms < destStart) {
                    if (me > destStart) {
                        bound = destStart; /* straddles: no room */
                        break;
                    }
                    continue;
                }
                if (ms < bound) {
                    bound = ms;
                }
            }
            if (destStart + len <= bound) {
                memcpy(curEnd, src, len);
                curEnd += len;
                plan.totalBytes += len;
                ++j;
                continue;
            }
            break; /* No safe room in the block: close the group at j */
        }

        plan.mergedIovs[mergedCnt].iov_base = start;
        plan.mergedIovs[mergedCnt].iov_len = static_cast<size_t>(curEnd - start);
        ++mergedCnt;
        i = j; /* The unabsorbed iov at j opens the next group */
    }

    /* Batch planning at mini-block granularity — every batch is LARGE. This replaces the
     * threshold INLINE/LARGE dispatch for the merge strategy: instead of pushing each ~2KB
     * inline (WRITE_IN_BAND), batches accumulate up to one mini block of payload and the
     * large path (UrmaTxOps::WriteLargePath in merge mode → WriteLargeIO) repacks each batch
     * into fresh pool blocks — one contiguous copy per block, one PageBufferInMessage
     * descriptor per block, so the peer issues one full-block RDMA READ per batch instead of
     * per-message inline pushes. Fewer, larger reads is the whole point of the merge mode.
     * Splitting at block payload (not one giant batch) preserves the per-batch ack /
     * incremental delivery semantics of the executor. UBS_INLINE_DATA_THRESHOLD is not
     * consulted here: merge mode deliberately abandons the small-message inline push. */
    plan.mergeRepack = true;
    const size_t blockPayload = pre.fullIoSize;
    size_t batchBytes = 0;
    for (int m = 0; m < mergedCnt; ++m) {
        const size_t len = plan.mergedIovs[m].iov_len;
        if (batchBytes > 0 && batchBytes + len > blockPayload) {
            plan.Append(static_cast<int16_t>(m), TxBatchType::LARGE, batchBytes);
            batchBytes = 0;
        }
        batchBytes += len;
    }
    if (batchBytes > 0) {
        plan.Append(static_cast<int16_t>(mergedCnt), TxBatchType::LARGE, batchBytes);
    }
    plan.mergedCount = mergedCnt;
    PROF_END(_URMA_TX_PLAN_MERGE, true);
    return true;
}

ComposeTxPlanBuilder::ComposeTxPlanBuilder() noexcept
{
    auto *pool = UrmaBackend::Instance().GetAllocator();
    blockPayload_ = pool != nullptr ? static_cast<size_t>(pool->get_mini_block_size()) - sizeof(Block) : 0;
    sendLimit_ = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS) *
                 static_cast<size_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    largeLimit_ = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS) * 64U * 1024U;
}

bool ComposeTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_COMPOSE);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_COMPOSE, false); /* 空输入, 统计为false, 不记录耗时 */
        return true;                            /* 空输入: 生成空计划, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > UrmaSetting::MAX_TX_IOV_CNT)) {
        iovcnt = UrmaSetting::MAX_TX_IOV_CNT;
    }

    auto &pre = DataTxPreprocess::GetInstance();
    if (UNLIKELY(pre.pool == nullptr || !pre.allInRange)) {
        PROF_END(_URMA_TX_PLAN_COMPOSE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }
    plan.totalBytes = 0;
    int i = 0;
    while (i < iovcnt) {
        /* 一条 PRE_WRITE_COMPOSE 的头部 + 所有段头/内联小段必须落在 sendLimit 内，
         * 且大IO数据总量不超过 UBS_COMPOSE_MAX_LARGE_64K_UNITS * 64KB */
        size_t raw = sizeof(UrmaMessageHead);
        size_t largeBytes = 0;
        size_t bytes = 0;
        uint16_t largeCnt = 0;
        int start = i;
        int j = i;
        while (j < iovcnt) {
            const size_t len = iov[j].iov_len;
            size_t sliceSize = 0;
            if (UNLIKELY(len > blockPayload_)) {
                PROF_END(_URMA_TX_PLAN_COMPOSE, false);
                return false; /* 不支持超过一个 mini block 载荷的大IO */
            }

            if (len <= URMA_COMPOSE_TINY_IO_MAX) {
                sliceSize = sizeof(ComposeDataSlice) + len;
            } else {
                if (largeBytes + len > largeLimit_) {
                    break;
                }
                largeBytes += len;
                ++largeCnt;
                sliceSize = sizeof(ComposePtrSlice);
            }
            if (raw + sliceSize > sendLimit_) {
                break;
            }
            raw += sliceSize;
            bytes += len;
            ++j;
        }

        if (UNLIKELY(j == start)) {
            PROF_END(_URMA_TX_PLAN_COMPOSE, false);
            return false; /* 单个合法 iov 都放不下: 不应发生 */
        }
        plan.Append(static_cast<int16_t>(j), TxBatchType::COMPOSE, bytes, static_cast<uint32_t>(raw), largeCnt);
        plan.totalBytes += bytes;
        i = j;
    }
    PROF_END(_URMA_TX_PLAN_COMPOSE, true);
    return true;
}

namespace {
bool Dominates(size_t part, size_t total) noexcept
{
    return total > 0 && part * 100U > total * 90U;
}

/* 统计每种 plan_builder 被选择的次数（Tracepoint::success_count）。比较顺序避免在
 * 未选中 compose 时提前构造 ComposeTxPlanBuilder 单例。 */
void RecordBuilderSelection(TxPlanBuilder *builder) noexcept
{
    if (builder == &MergeTxPlanBuilder::Instance()) {
        PROF_RECORD(_URMA_TPS_MRG, 0, true);
    } else if (builder == &ThresholdTxPlanBuilder::Instance()) {
        PROF_RECORD(_URMA_TPS_THR, 0, true);
    } else {
        PROF_RECORD(_URMA_TPS_CMP, 0, true);
    }
}
} // namespace

TxPlanBuilder *SelectTxPlanBuilder(size_t tinyCnt, size_t smallCnt, size_t mediumCnt, size_t totalCnt) noexcept
{
    TxPlanBuilder *selected = &ThresholdTxPlanBuilder::Instance();
    if (totalCnt != 0) {
        if (Dominates(tinyCnt, totalCnt) || Dominates(tinyCnt + smallCnt, totalCnt)) {
            selected = &ThresholdTxPlanBuilder::Instance();
        } else if (Dominates(tinyCnt + smallCnt + mediumCnt, totalCnt)) {
            selected = &ComposeTxPlanBuilder::Instance();
        }
    }
    RecordBuilderSelection(selected);
    return selected;
}

} // namespace urma
} // namespace ubs
} // namespace ock

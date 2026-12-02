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
#include "urma_data_tx_plan.h"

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
    total_bytes = 0;
#if UBS_ENABLE_MERGE_TX_PLAN
    merged_count = 0;
    merge_repack = false;
#endif
}

bool ThresholdTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    /* Shared conn-buf mode has its own tiered planner; dispatch before the (de)profiling below so
     * BuildForSharedConnBuf owns its PROF_START/PROF_END and plan.Reset(). */
    if (UrmaSetting::UBS_CONNECTS_BUF_SHARED_ENABLE) {
        return BuildForSharedConnBuf(iov, iovcnt, plan);
    }
    PROF_START(_URMA_TX_PLAN_THRESHOLD);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_THRESHOLD, false); /* empty input, 统计为false，不记录耗时*/
        return true;                              /* Empty input: produce an empty plan, total_bytes == 0 */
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

    /* Split the current batch: freeze [previous end_pos, end_pos) into one plan entry; the batch
     * takes no further iovs from here on. LARGE/INLINE is decided solely here; the split also
     * zeroes the accumulators (maintaining the head invariant) */
    const auto splitBatch = [&](int16_t end_pos) noexcept {
        plan.Append(end_pos, batchIsLarge ? TxBatchType::LARGE : TxBatchType::INLINE, batchBytes);
        hasUnsplitBatch = false;
        batchCount = 0;
        batchBytes = 0;
    };

    for (int i = 0; i < iovcnt; ++i) {
        const size_t len = iov[i].iov_len;
        plan.total_bytes += len;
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

bool ThresholdTxPlanBuilder::BuildForSharedConnBuf(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_THRESHOLD);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_THRESHOLD, false); /* empty input, 统计为false，不记录耗时*/
        return true;                              /* Empty input: produce an empty plan, total_bytes == 0 */
    }
    if (UNLIKELY(iovcnt > UrmaSetting::MAX_TX_IOV_CNT)) {
        iovcnt = UrmaSetting::MAX_TX_IOV_CNT;
    }

    /* Tier boundaries for the shared conn-buf planner:
     *   tiny : len <= 2K, merged inline up to one 4K page
     *   small: 2K < len <= 20K, emitted alone as one DIRECT message
     *   large: len > 20K, batched by iov count only (UBS_WRITE_LARGE_THRESHOLD), no byte cap */
    constexpr size_t tinyMax = 2U * 1024U;
    constexpr size_t smallMax = 20U * 1024U;
    constexpr size_t tinyCap = static_cast<size_t>(URMA_CONN_BUF_PAGE_SIZE) - URMA_INLINE_MESSAGE_CTRL_COST;
    /* Runtime setting loaded from UBS_WRITE_LARGE_THRESHOLD, cannot be constexpr. */
    const size_t largeLimit = static_cast<size_t>(UrmaSetting::UBS_WRITE_LARGE_THRESHOLD);

    /* At most one unsplit batch exists at any time. IDLE holds none; TINY/LARGE accumulate a
     * homogeneous batch described by batchBytes/batchCount. A small iov never opens a batch (it
     * is emitted in place as a single DIRECT batch). Flushing writes the exclusive end index of
     * the open batch and resets the accumulators (invariant: a closed batch leaves them zero). */
    enum class BatchState : uint8_t {
        IDLE,
        TINY,
        LARGE,
    };
    BatchState state = BatchState::IDLE;
    size_t batchBytes = 0;
    size_t batchCount = 0;

    /* Tiny flush: one accumulated iov becomes DIRECT, several become INLINE. */
    const auto flushTiny = [&](int16_t endPos) noexcept {
        plan.Append(endPos, batchCount == 1 ? TxBatchType::DIRECT : TxBatchType::INLINE,
                    static_cast<uint32_t>(batchBytes));
        batchBytes = 0;
        batchCount = 0;
    };
    /* Large flush: always LARGE. */
    const auto flushLarge = [&](int16_t endPos) noexcept {
        plan.Append(endPos, TxBatchType::LARGE, static_cast<uint32_t>(batchBytes));
        batchBytes = 0;
        batchCount = 0;
    };

    for (int i = 0; i < iovcnt; ++i) {
        const size_t len = iov[i].iov_len;
        plan.total_bytes += len;

        if (len <= tinyMax) {
            /* tiny: join the open tiny batch while it fits a page, else cut before this iov */
            if (state == BatchState::TINY) {
                if (batchBytes + len <= tinyCap) {
                    batchBytes += len;
                    ++batchCount;
                } else {
                    flushTiny(static_cast<int16_t>(i));
                    batchBytes = len;
                    batchCount = 1;
                }
            } else {
                if (state == BatchState::LARGE) {
                    flushLarge(static_cast<int16_t>(i));
                }
                state = BatchState::TINY;
                batchBytes = len;
                batchCount = 1;
            }
        } else if (len <= smallMax) {
            /* small: close any open batch, then emit this iov alone as DIRECT */
            if (state == BatchState::TINY) {
                flushTiny(static_cast<int16_t>(i));
            } else if (state == BatchState::LARGE) {
                flushLarge(static_cast<int16_t>(i));
            }
            state = BatchState::IDLE;
            plan.Append(static_cast<int16_t>(i + 1), TxBatchType::DIRECT, static_cast<uint32_t>(len));
        } else {
            /* large: join the open large batch until it reaches the iov-count cap, else cut */
            if (state == BatchState::LARGE) {
                if (batchCount >= largeLimit) {
                    flushLarge(static_cast<int16_t>(i));
                    batchBytes = len;
                    batchCount = 1;
                } else {
                    batchBytes += len;
                    ++batchCount;
                }
            } else {
                if (state == BatchState::TINY) {
                    flushTiny(static_cast<int16_t>(i));
                }
                state = BatchState::LARGE;
                batchBytes = len;
                batchCount = 1;
            }
        }
    }

    /* Tail flush: an open batch always holds at least one valid iov, no empty-interval risk */
    if (state == BatchState::TINY) {
        flushTiny(static_cast<int16_t>(iovcnt));
    } else if (state == BatchState::LARGE) {
        flushLarge(static_cast<int16_t>(iovcnt));
    }
    PROF_END(_URMA_TX_PLAN_THRESHOLD, true);
    return true;
}

#if UBS_ENABLE_MERGE_TX_PLAN
bool MergeTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_MERGE);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false); /* empty input, 统计为false，不记录耗时，只统计实际merge的时间*/
        return true;                          /* Empty input: produce an empty plan, total_bytes == 0 */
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

    int merged_cnt = 0;
    int i = 0;
    while (i < iovcnt) {
        char *const start = static_cast<char *>(iov[i].iov_base);
        const size_t baseLen = iov[i].iov_len;
        plan.total_bytes += baseLen; /* every valid iov counts exactly once (opener here) */

        /* Only pool-resident iovs carry a mini-block identity; anything else (plain malloc
         * memory, escape blocks) is emitted as-is and never merged. Block membership is
         * precomputed once by PrepareMergeView. */
        const uintptr_t block_head = pre.merge_block_head[i];
        const uintptr_t block_end = block_head == 0 ? 0 : block_head + pre.mini_block_size;
        if (UNLIKELY(block_head == 0)) {
            plan.merged_iovs[merged_cnt].iov_base = start;
            plan.merged_iovs[merged_cnt].iov_len = baseLen;
            ++merged_cnt;
            ++i;
            continue;
        }

        /* Absorb subsequent iovs into the merged entry [start, curEnd): physically
         * contiguous same-block iovs extend the merge in place (zero copy); non-contiguous
         * ones may be copied into a gap of the block. Copy destination bounds (enforced by
         * the memcpy guard below):
         *  - inside the mini block AND inside this list's own span in the block (span_end):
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
         * a 1:1 view — the LARGE-path repack in DataTxPlanExecutor::WriteLargePath delivers the
         * block-granularity coalescing for such layouts. */
        const uintptr_t span_end = pre.merge_span_end[i]; /* end of this list's span inside the block */

        char *curEnd = start + baseLen;
        int j = i + 1;
        while (j < iovcnt) {
            char *const src = static_cast<char *>(iov[j].iov_base);
            const size_t len = iov[j].iov_len;

            const bool same_block = pre.merge_block_head[j] == block_head;
            if (same_block && src == curEnd) {
                curEnd = src + len; /* contiguous: extend the merge in place */
                plan.total_bytes += len;
                ++j;
                continue;
            }

            /* Copy guard: bound the destination [curEnd, curEnd + len) by the nearest
             * protected range start — any valid iov of the list (ANY index, not only k > j)
             * and every merged entry already emitted — and by span_end/block_end. A protected
             * range straddling curEnd leaves no room at all. The source itself is a list
             * iov, so the bound also guarantees the copy never overlaps its own source.
             * Iov starts/ends are precomputed sorted by PrepareMergeView, so the iov part of the
             * bound is a binary search; the merged-entry part stays O(merged_cnt). */
            const uintptr_t dest_start = reinterpret_cast<uintptr_t>(curEnd);
            uintptr_t bound = std::min(block_end, span_end);
            int lo = 0;
            int hi = pre.merge_sorted_cnt;
            while (lo < hi) {
                const int mid = (lo + hi) / 2;
                if (pre.merge_sorted_start[mid] < dest_start) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            if (lo > 0 && pre.merge_prefix_max_end[lo - 1] > dest_start) {
                bound = dest_start; /* some earlier iov straddles the destination start: no room */
            } else if (lo < pre.merge_sorted_cnt && pre.merge_sorted_start[lo] < bound) {
                bound = pre.merge_sorted_start[lo]; /* nearest iov start at/after the destination */
            }
            for (int m = 0; m < merged_cnt; ++m) {
                const uintptr_t ms = reinterpret_cast<uintptr_t>(plan.merged_iovs[m].iov_base);
                const uintptr_t me = ms + plan.merged_iovs[m].iov_len;
                if (ms < dest_start) {
                    if (me > dest_start) {
                        bound = dest_start; /* straddles: no room */
                        break;
                    }
                    continue;
                }
                if (ms < bound) {
                    bound = ms;
                }
            }
            if (dest_start + len <= bound) {
                memcpy(curEnd, src, len);
                curEnd += len;
                plan.total_bytes += len;
                ++j;
                continue;
            }
            break; /* No safe room in the block: close the group at j */
        }

        plan.merged_iovs[merged_cnt].iov_base = start;
        plan.merged_iovs[merged_cnt].iov_len = static_cast<size_t>(curEnd - start);
        ++merged_cnt;
        i = j; /* The unabsorbed iov at j opens the next group */
    }

    /* Batch planning at mini-block granularity — every batch is LARGE. This replaces the
     * threshold INLINE/LARGE dispatch for the merge strategy: instead of pushing each ~2KB
     * inline (WRITE_IN_BAND), batches accumulate up to one mini block of payload and the
     * large path (DataTxPlanExecutor::WriteLargePath in merge mode → WriteLargeIO) repacks each batch
     * into fresh pool blocks — one contiguous copy per block, one PageBufferInMessage
     * descriptor per block, so the peer issues one full-block RDMA READ per batch instead of
     * per-message inline pushes. Fewer, larger reads is the whole point of the merge mode.
     * Splitting at block payload (not one giant batch) preserves the per-batch ack /
     * incremental delivery semantics of the executor. UBS_INLINE_DATA_THRESHOLD is not
     * consulted here: merge mode deliberately abandons the small-message inline push. */
    plan.merge_repack = true;
    const size_t block_payload = pre.full_io_size;
    size_t batchBytes = 0;
    for (int m = 0; m < merged_cnt; ++m) {
        const size_t len = plan.merged_iovs[m].iov_len;
        if (batchBytes > 0 && batchBytes + len > block_payload) {
            plan.Append(static_cast<int16_t>(m), TxBatchType::LARGE, batchBytes);
            batchBytes = 0;
        }
        batchBytes += len;
    }
    if (batchBytes > 0) {
        plan.Append(static_cast<int16_t>(merged_cnt), TxBatchType::LARGE, batchBytes);
    }
    plan.merged_count = merged_cnt;
    PROF_END(_URMA_TX_PLAN_MERGE, true);
    return true;
}
#endif /* UBS_ENABLE_MERGE_TX_PLAN */

ComposeTxPlanBuilder::ComposeTxPlanBuilder() noexcept
{
    sendLimit_ = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS) *
                 static_cast<size_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    largeLimit_ = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS) * (64U * 1024U - sizeof(Block));
}

bool ComposeTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_COMPOSE);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_COMPOSE, false); /* 空输入, 统计为false, 不记录耗时 */
        return true;                            /* 空输入: 生成空计划, total_bytes == 0 */
    }
    if (UNLIKELY(iovcnt > UrmaSetting::MAX_TX_IOV_CNT)) {
        iovcnt = UrmaSetting::MAX_TX_IOV_CNT;
    }

    auto &pre = DataTxPreprocess::GetInstance();
    if (UNLIKELY(pre.pool == nullptr || !pre.all_in_range)) {
        PROF_END(_URMA_TX_PLAN_COMPOSE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }
    plan.total_bytes = 0;
    int i = 0;
    while (i < iovcnt) {
        /* 一条 PRE_WRITE_COMPOSE 的头部 + 所有段头/内联小段必须落在 send_limit 内，
         * 且大IO数据总量不超过 UBS_COMPOSE_MAX_LARGE_64K_UNITS * 64KB */
        size_t bytes_to_be_copied = sizeof(UrmaMessageHead);
        size_t total_bytes = 0;
        size_t bytes = 0;
        uint16_t large_cnt = 0;
        int start = i;
        int j = i;
        while (j < iovcnt) {
            const size_t len = iov[j].iov_len;
            size_t slice_size = 0;

            if (total_bytes + len > largeLimit_) {
                break;
            }
            if (len <= URMA_COMPOSE_TINY_IO_MAX) {
                slice_size = sizeof(ComposeDataSlice) + len;
            } else {
                total_bytes += len;
                ++large_cnt;
                slice_size = sizeof(ComposePtrSlice);
            }
            if (bytes_to_be_copied + slice_size > sendLimit_) {
                break;
            }
            bytes_to_be_copied += slice_size;
            bytes += len;
            ++j;
        }

        if (UNLIKELY(j == start)) {
            PROF_END(_URMA_TX_PLAN_COMPOSE, false);
            return false; /* 单个合法 iov 都放不下: 不应发生 */
        }
        plan.Append(static_cast<int16_t>(j), TxBatchType::COMPOSE, bytes, static_cast<uint32_t>(bytes_to_be_copied),
                    large_cnt);
        plan.total_bytes += bytes;
        i = j;
    }
    PROF_END(_URMA_TX_PLAN_COMPOSE, true);
    return true;
}

namespace {
ALWAYS_INLINE bool Dominates(size_t part, size_t total) noexcept
{
    return total > 0 && part * 100U > total * 90U;
}

/* 统计每种 plan_builder 被选择的次数（Tracepoint::success_count）。比较顺序避免在
 * 未选中 compose 时提前构造 ComposeTxPlanBuilder 单例。 */
ALWAYS_INLINE void RecordBuilderSelection(TxPlanBuilder *builder) noexcept
{
#if UBS_ENABLE_MERGE_TX_PLAN
    if (builder == &MergeTxPlanBuilder::Instance()) {
        PROF_RECORD(_URMA_TPS_MRG, 0, true);
        return;
    }
#endif
    if (builder == &ThresholdTxPlanBuilder::Instance()) {
        PROF_RECORD(_URMA_TPS_THR, 0, true);
    } else {
        PROF_RECORD(_URMA_TPS_CMP, 0, true);
    }
}
} // namespace

TxPlanBuilder *SelectTxPlanBuilder(size_t tiny_cnt, size_t small_cnt, size_t medium_cnt, size_t total_cnt) noexcept
{
    TxPlanBuilder *selected = &ThresholdTxPlanBuilder::Instance();
    if (LIKELY(total_cnt != 0)) {
        if (Dominates(tiny_cnt, total_cnt) || Dominates(tiny_cnt + small_cnt, total_cnt)) {
            selected = &ThresholdTxPlanBuilder::Instance();
        } else if (Dominates(tiny_cnt + small_cnt + medium_cnt, total_cnt)) {
            selected = &ComposeTxPlanBuilder::Instance();
        }
    }
    RecordBuilderSelection(selected);
    return selected;
}

TxPlanBuilder *TxPlanPolicy::SelectShared(const DataTxPreprocess &pre) const noexcept
{
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::THRESHOLD) {
        return &ThresholdTxPlanBuilder::Instance();
    }
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::COMPOSE) {
        return &ComposeTxPlanBuilder::Instance();
    }
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::AUTO) {
        return SelectTxPlanBuilder(pre.tiny_iov_cnt, pre.small_iov_cnt, pre.medium_iov_cnt,
                                   static_cast<size_t>(pre.real_iov_cnt));
    }
    /* Shared conn-buf has no merge transport; threshold is the safe fallback. */
    return &ThresholdTxPlanBuilder::Instance();
}

TxPlanBuilder *TxPlanPolicy::SelectDedicated(const DataTxPreprocess &pre) const noexcept
{
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::AUTO) {
        return SelectTxPlanBuilder(pre.tiny_iov_cnt, pre.small_iov_cnt, pre.medium_iov_cnt,
                                   static_cast<size_t>(pre.real_iov_cnt));
    }
#if UBS_ENABLE_MERGE_TX_PLAN
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::MERGE) {
        return &MergeTxPlanBuilder::Instance();
    }
#endif
    if (UrmaSetting::UBS_TX_PLAN_MODE == TxPlanMode::COMPOSE) {
        return &ComposeTxPlanBuilder::Instance();
    }
    return &ThresholdTxPlanBuilder::Instance();
}

bool TxPlanPolicy::Build(bool shared_conn_buf, const DataTxPreprocess &pre, const struct iovec *iov, int iovcnt,
                         TxPlan &plan) const noexcept
{
    if (shared_conn_buf) {
        /* One shared conn-buf message must fit a 4K page. */
        ComposeTxPlanBuilder::Instance().SetSendLimit(URMA_CONN_BUF_PAGE_SIZE);
        TxPlanBuilder *builder = SelectShared(pre);
        if (LIKELY(builder->Build(iov, iovcnt, plan))) {
            return true;
        }
        if (builder == &ThresholdTxPlanBuilder::Instance()) {
            return false;
        }
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }

    TxPlanBuilder *builder = SelectDedicated(pre);
    if (LIKELY(builder != nullptr && builder->Build(iov, iovcnt, plan))) {
        return true;
    }
    /* A builder that cannot handle this input falls back to the threshold strategy. */
    if (UNLIKELY(builder == &ThresholdTxPlanBuilder::Instance() ||
                 !ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan))) {
        return false;
    }
    return true;
}

const TxPlanPolicy &GetTxPlanPolicy() noexcept
{
    static const TxPlanPolicy instance;
    return instance;
}

} // namespace urma
} // namespace ubs
} // namespace ock

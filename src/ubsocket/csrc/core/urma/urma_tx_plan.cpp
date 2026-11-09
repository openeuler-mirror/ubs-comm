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
#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

void TxPlan::Reset() noexcept
{
    ReleaseAllocatedBlocks();
    count = 0;
    totalBytes = 0;
    mergedCount = 0;
}

void TxPlan::ReleaseAllocatedBlocks() noexcept
{
    for (int32_t i = 0; i < allocatedBlocksCount; ++i) {
        if (allocatedBlocks[i] != nullptr) {
            /* 只释放 Build 持有的初始引用: WriteZeroCopy 发送时会额外 IncRef，ack 路径再 DecRef,
             * 这里用 DecRef 而非裸 deallocate, 避免 ack 未返回时把内存提前释放 */
            allocatedBlocks[i]->DecRef();
        }
    }
    allocatedBlocksCount = 0;
}

bool ThresholdTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_THRESHOLD);
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        PROF_END(_URMA_TX_PLAN_THRESHOLD, false); /* empty input, 统计为false，不记录耗时*/
        return true; /* Empty input: produce an empty plan, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        PROF_END(_URMA_TX_PLAN_THRESHOLD, false);
        return false; /* Over capacity: the caller translates it to EINVAL (writev(2) IOV_MAX semantics) */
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
     * count <= CAPACITY, Append needs no bounds guard). */
    bool hasUnsplitBatch = false;
    bool batchIsLarge = false;
    /* Valid iov count of the current batch. The batch is homogeneous in type (a type switch
     * splits it), so one counter serves both the large-iov limit and the small-iov merge limit;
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
        PROF_END(_URMA_TX_PLAN_MERGE, false);    /* empty input, 统计为false，不记录耗时，只统计实际merge的时间*/
        return true; /* Empty input: produce an empty plan, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false);
        return false; /* Over capacity: the caller translates it to EINVAL (writev(2) IOV_MAX) */
    }

    if (UNLIKELY(static_cast<size_t>(iovcnt) < UrmaSetting::UBS_TX_MERGE_MAX_IOVCNT)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }

    /* Mini-block identity and the block-payload batch bound both need the io buffer pool;
     * without it (partial init) fall back to threshold planning over the caller's list. */
    auto *pool = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(pool == nullptr)) {
        PROF_END(_URMA_TX_PLAN_MERGE, false);
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }

    int mergedCnt = 0;
    int i = 0;
    while (i < iovcnt) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            ++i; /* Same semantics as SumValidIov: null/empty entries carry no bytes */
            continue;
        }

        char *const start = static_cast<char *>(iov[i].iov_base);
        const size_t baseLen = iov[i].iov_len;
        const uintptr_t startAddr = reinterpret_cast<uintptr_t>(start);
        plan.totalBytes += baseLen; /* every valid iov counts exactly once (opener here) */

        /* Only pool-resident iovs carry a mini-block identity; anything else (plain malloc
         * memory, escape blocks) is emitted as-is and never merged. */
        uintptr_t blockHead = 0;
        uintptr_t blockEnd = 0;
        if (pool->InRange(startAddr, baseLen)) {
            blockHead = pool->get_mini_block_head(startAddr);
            blockEnd = blockHead + pool->get_mini_block_size();
        }
        if (UNLIKELY(blockHead == 0 || startAddr + baseLen > blockEnd)) {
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
        uintptr_t spanEnd = 0;
        for (int k = 0; k < iovcnt; ++k) {
            if (iov[k].iov_base == nullptr || iov[k].iov_len == 0) {
                continue;
            }
            const uintptr_t ks = reinterpret_cast<uintptr_t>(iov[k].iov_base);
            const uintptr_t ke = ks + iov[k].iov_len;
            if (ks >= blockHead && ke <= blockEnd && ke > spanEnd) {
                spanEnd = ke; /* end of this list's span inside the block */
            }
        }

        char *curEnd = start + baseLen;
        int j = i + 1;
        while (j < iovcnt) {
            if (iov[j].iov_base == nullptr || iov[j].iov_len == 0) {
                ++j;
                continue;
            }
            char *const src = static_cast<char *>(iov[j].iov_base);
            const size_t len = iov[j].iov_len;
            const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);

            const bool sameBlock = pool->InRange(srcAddr, len) && pool->get_mini_block_head(srcAddr) == blockHead &&
                                   srcAddr + len <= blockEnd;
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
             * O(iovcnt + mergedCnt) per copy attempt; contiguous absorbs above are O(1). */
            const uintptr_t destStart = reinterpret_cast<uintptr_t>(curEnd);
            uintptr_t bound = std::min(blockEnd, spanEnd);
            for (int k = 0; k < iovcnt; ++k) {
                if (iov[k].iov_base == nullptr || iov[k].iov_len == 0) {
                    continue;
                }
                const uintptr_t ks = reinterpret_cast<uintptr_t>(iov[k].iov_base);
                const uintptr_t ke = ks + iov[k].iov_len;
                if (ks < destStart) {
                    if (ke > destStart) {
                        bound = destStart; /* straddles the destination start: no room */
                        break;
                    }
                    continue;
                }
                if (ks < bound) {
                    bound = ks;
                }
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
    const size_t blockPayload = static_cast<size_t>(pool->get_mini_block_size()) - sizeof(Block);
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

UnionTxPlanBuilder::PrepareStatus UnionTxPlanBuilder::Prepare(const struct iovec *iov, int iovcnt, TxPlan &plan,
                                                              BuildContext &ctx) noexcept
{
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        return PrepareStatus::DONE_TRUE; /* 空输入: 生成空计划, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        return PrepareStatus::DONE_FALSE; /* 超过容量: 调用方将其转换为 EINVAL (对齐 writev(2) IOV_MAX) */
    }

    auto *pool = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(pool == nullptr)) {
        return PrepareStatus::FALLBACK;
    }
    const size_t miniBlockSize = static_cast<size_t>(pool->get_mini_block_size());
    if (UNLIKELY(miniBlockSize <= sizeof(Block))) {
        return PrepareStatus::FALLBACK;
    }

    ctx.pool = pool;
    ctx.blockPayload = miniBlockSize - sizeof(Block);
    /* 小IO判定上下限: 上限取环境变量配置与一个 mini block 载荷的较小值；小于下限的 iov 不参与聚合 */
    ctx.smallMax = std::min<size_t>(static_cast<size_t>(UrmaSetting::UBS_WRITE_SMALL_IO_MAX_SIZE), ctx.blockPayload);
    ctx.smallMin = static_cast<size_t>(UrmaSetting::UBS_WRITE_SMALL_IO_MIN_SIZE);
    ctx.smallLimit = std::max<size_t>(1, static_cast<size_t>(UrmaSetting::UBS_WRITE_SMALL_THRESHOLD));
    ctx.largeLimit = std::max<size_t>(1, static_cast<size_t>(UrmaSetting::UBS_WRITE_LARGE_THRESHOLD));
    return PrepareStatus::READY;
}

bool UnionTxPlanBuilder::Fallback(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    /* 分配失败/容量不足时回退到阈值策略: 先释放本次已分配的 block, 再走普通分批, writev 不因此失败 */
    plan.ReleaseAllocatedBlocks();
    plan.Reset();
    return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
}

bool UnionTxPlanBuilder::BuildSmallRun(const struct iovec *iov, int iovcnt, int &i, int &mergedCnt, TxPlan &plan,
                                       const BuildContext &ctx) noexcept
{
    if (UNLIKELY(mergedCnt >= TxPlan::CAPACITY || plan.allocatedBlocksCount >= TxPlan::CAPACITY)) {
        return false;
    }
    const size_t miniBlockSize = ctx.blockPayload + sizeof(Block);
    void *head = ctx.pool->allocate(miniBlockSize);
    if (UNLIKELY(head == nullptr)) {
        return false;
    }
    auto *block =
        new (head) Block(static_cast<char *>(head) + sizeof(Block), static_cast<uint32_t>(ctx.blockPayload));
    char *dst = block->data;
    size_t bytes = 0;
    int count = 0;
    while (i < iovcnt && count < static_cast<int>(ctx.smallLimit)) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            ++i;
            continue;
        }
        const size_t curLen = iov[i].iov_len;
        if (!ctx.IsSmall(curLen)) {
            break; /* 类型切换/低于聚合下限: 非小IO由下一轮处理 */
        }
        if (bytes + curLen > ctx.blockPayload) {
            break; /* 放不进当前 block: 先冲刷, 当前 iov 开下一个 block */
        }
        memcpy(dst + bytes, iov[i].iov_base, curLen);
        bytes += curLen;
        plan.totalBytes += curLen;
        ++count;
        ++i;
    }
    if (UNLIKELY(count == 0)) {
        block->DecRef();
        return false;
    }
    block->size = static_cast<uint32_t>(bytes);
    block->cap = static_cast<uint32_t>(bytes);
    plan.allocatedBlocks[plan.allocatedBlocksCount] = block;
    ++plan.allocatedBlocksCount;

    plan.mergedIovs[mergedCnt].iov_base = dst;
    plan.mergedIovs[mergedCnt].iov_len = bytes;
    ++mergedCnt;
    plan.Append(static_cast<int16_t>(mergedCnt), TxBatchType::UNION, bytes);
    return true;
}

bool UnionTxPlanBuilder::BuildLargeRun(const struct iovec *iov, int iovcnt, int &i, int &mergedCnt, TxPlan &plan,
                                       const BuildContext &ctx) noexcept
{
    size_t bytes = 0;
    int count = 0;
    while (i < iovcnt && count < static_cast<int>(ctx.largeLimit)) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            ++i;
            continue;
        }
        const size_t curLen = iov[i].iov_len;
        if (ctx.IsSmall(curLen)) {
            break; /* 类型切换: 小IO由下一轮处理 */
        }
        if (UNLIKELY(mergedCnt >= TxPlan::CAPACITY)) {
            return false;
        }
        plan.mergedIovs[mergedCnt].iov_base = iov[i].iov_base;
        plan.mergedIovs[mergedCnt].iov_len = curLen;
        ++mergedCnt;
        bytes += curLen;
        plan.totalBytes += curLen;
        ++count;
        ++i;
    }
    if (UNLIKELY(count == 0)) {
        return false;
    }
    plan.Append(static_cast<int16_t>(mergedCnt), TxBatchType::LARGE, bytes);
    return true;
}

bool UnionTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    PROF_START(_URMA_TX_PLAN_UNION);
    BuildContext ctx;
    const PrepareStatus status = Prepare(iov, iovcnt, plan, ctx);
    if (status == PrepareStatus::DONE_TRUE) {
        PROF_END(_URMA_TX_PLAN_UNION, false);
        return true;
    }
    if (status == PrepareStatus::DONE_FALSE) {
        PROF_END(_URMA_TX_PLAN_UNION, false);
        return false;
    }
    if (status == PrepareStatus::FALLBACK) {
        PROF_END(_URMA_TX_PLAN_UNION, false);
        return Fallback(iov, iovcnt, plan);
    }

    int mergedCnt = 0;
    int i = 0;
    while (i < iovcnt) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            ++i; /* null/空 iov 不带字节, 不参与计数与聚合 */
            continue;
        }
        const bool ok = ctx.IsSmall(iov[i].iov_len)
            ? BuildSmallRun(iov, iovcnt, i, mergedCnt, plan, ctx)
            : BuildLargeRun(iov, iovcnt, i, mergedCnt, plan, ctx);
        if (UNLIKELY(!ok)) {
            PROF_END(_URMA_TX_PLAN_UNION, false);
            return Fallback(iov, iovcnt, plan);
        }
    }

    plan.mergedCount = mergedCnt;
    PROF_END(_URMA_TX_PLAN_UNION, true);
    return true;
}

bool ComposeTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        return true; /* 空输入: 生成空计划, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        return false; /* 超过容量: 调用方将其转换为 EINVAL (对齐 writev(2) IOV_MAX) */
    }

    if (UNLIKELY(static_cast<size_t>(iovcnt) < UrmaSetting::UBS_TX_COMPOSE_MAX_IOVCNT)) {
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }

    auto *pool = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(pool == nullptr)) {
        return ThresholdTxPlanBuilder::Instance().Build(iov, iovcnt, plan);
    }
    const size_t blockSize = static_cast<size_t>(pool->get_mini_block_size());
    if (UNLIKELY(blockSize <= sizeof(Block))) {
        return false;
    }
    const size_t blockPayload = blockSize - sizeof(Block);
    const size_t sendLimit = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS) *
                             static_cast<size_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    const size_t largeLimit = static_cast<size_t>(UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS) * 64U * 1024U;

    plan.totalBytes = 0;
    int i = 0;
    while (i < iovcnt) {
        if (iov[i].iov_base == nullptr || iov[i].iov_len == 0) {
            ++i;
            continue;
        }

        /* 一条 PRE_WRITE_COMPOSE 的头部 + 所有段头/内联小段必须落在 sendLimit 内，
         * 且大IO数据总量不超过 UBS_COMPOSE_MAX_LARGE_64K_UNITS * 64KB */
        size_t raw = sizeof(UrmaMessageHead);
        size_t largeBytes = 0;
        size_t bytes = 0;
        int start = i;
        int j = i;
        while (j < iovcnt) {
            if (iov[j].iov_base == nullptr || iov[j].iov_len == 0) {
                ++j;
                continue;
            }
            const size_t len = iov[j].iov_len;
            size_t sliceSize = 0;
            if (UNLIKELY(len > blockPayload)) {
                return false; /* 不支持超过一个 mini block 载荷的大IO */
            }

            if (len <= URMA_COMPOSE_TINY_IO_MAX) {
                sliceSize = sizeof(ComposeDataSlice) + len;
            }  else {
                const uintptr_t addr = reinterpret_cast<uintptr_t>(iov[j].iov_base);
                if (UNLIKELY(!pool->InRange(addr, len))) {
                    return false; /* Compose 仅支持 pool 内的大IO */
                }
                if (largeBytes + len > largeLimit) {
                    break;
                }
                largeBytes += len;
                sliceSize = sizeof(ComposePtrSlice);
            }
            if (raw + sliceSize > sendLimit) {
                break;
            }
            raw += sliceSize;
            bytes += len;
            ++j;
        }

        if (UNLIKELY(j == start)) {
            return false; /* 单个合法 iov 都放不下: 不应发生 */
        }
        plan.Append(static_cast<int16_t>(j), TxBatchType::COMPOSE, bytes);
        plan.totalBytes += bytes;
        i = j;
    }
    return true;
}

} // namespace urma
} // namespace ubs
} // namespace ock

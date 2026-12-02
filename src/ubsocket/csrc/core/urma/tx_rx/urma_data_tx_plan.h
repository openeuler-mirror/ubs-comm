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
#ifndef UBS_COMM_URMA_DATA_TX_PLAN_H
#define UBS_COMM_URMA_DATA_TX_PLAN_H

#include <sys/uio.h>
#include <cstddef>
#include <cstdint>

#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

class DataTxPreprocess;

/* Batch send type: carried by each plan entry; the executor dispatches on it */
enum class TxBatchType : uint8_t {
    INLINE = 0,  /* Small path: ctrl header + payload copied inline into send_buf, WRITE_IN_BAND (WriteInline) */
    LARGE = 1,   /* Large path: page-buffer descriptors + PRE_WRITE, receiver pulls via RDMA READ (WriteLargePath) */
    COMPOSE = 2, /* Compose batch: one PRE_WRITE_COMPOSE message mixing inline tiny IO and page-buffer large IO */
    DIRECT = 3   /* Single pool-backed iov sent zero-copy via SEND_WITH_IMM, no UrmaMessageHead (SendDirect) */
};

/*
 * Send plan entry: logical format [end_pos, type].
 * The plan splits the whole iov array in order: the first batch spans [0, end_pos), each later
 * batch spans [previous end_pos, this end_pos); batches are back-to-back and never overlap.
 * The input is the preprocessed valid-iov list (`DataTxPreprocess::real_iov`), so intervals never
 * carry null/empty entries.
 * bytes is the valid-byte total of the batch accumulated during the same pass, saving the executor
 * a second scan.
 */
struct TxBatch {
    int16_t end_pos;  /* End position of this batch (exclusive iov index); writev IOV_MAX=1024 fits int16 */
    TxBatchType type; /* Send type of this batch */
    uint32_t bytes;   /* Valid-byte total of this batch (derived data) */
    /* COMPOSE only: control-message byte estimate (header + slice headers + inline data) and the
     * number of page-buffer slices, precomputed by the builder so WriteCompose needs one pass. */
    uint32_t bytes_to_be_copied = 0;
    uint16_t large_count = 0;
};

/*
 * Send plan container: fixed-capacity array backed by a ThreadLocal instance, zero heap
 * allocation on the hot path.
 * Capacity safety: every plan batch interval contains at least one valid iov (a batch opens
 * only when a valid iov joins it) and batch intervals never overlap, so batch count <= valid
 * iov count <= planned iovcnt <= UrmaSetting::MAX_TX_IOV_CNT; Append needs no bounds guard.
 * DataTxPreprocess already caps the list at MAX_TX_IOV_CNT; entries beyond the cap are dropped.
 * Non-reentrancy: WriteVOnce holds one instance for its whole duration; the write path has no
 * same-thread nested calls.
 *
 * Merged iov view: builders that rewrite the caller's list (MergeTxPlanBuilder) store the
 * coalesced entries in merged_iovs and leave merged_count > 0; the plan batches then index into that
 * view instead of the caller's array. Builders that plan the caller's list as-is
 * (ThresholdTxPlanBuilder) leave merged_count == 0.
 */
class TxPlan {
public:
    /* ThreadLocal instance: one per thread, lazily resident from first access */
    static TxPlan &Local() noexcept
    {
        /* Function-scope thread_local: one per thread, lazily resident; TxPlan is trivial, no
         * destructor-registration overhead */
        static thread_local TxPlan localPlan;
        return localPlan;
    }

    void Reset() noexcept;

    void Append(int16_t end_pos, TxBatchType type, uint32_t bytes, uint32_t bytes_to_be_copied = 0,
                uint16_t large_count = 0) noexcept
    {
        /* Capacity safety: see the TxPlan class comment: batch count <= valid iov count <=
         * UrmaSetting::MAX_TX_IOV_CNT, no bounds check needed */
        TxBatch &batch = batches[count];
        batch.end_pos = end_pos;
        batch.type = type;
        batch.bytes = bytes;
        batch.bytes_to_be_copied = bytes_to_be_copied;
        batch.large_count = large_count;
        ++count;
    }

    TxBatch batches[UrmaSetting::MAX_TX_IOV_CNT];
    int32_t count = 0;      /* Generated batch count */
    size_t total_bytes = 0; /* Valid-byte total of the whole list */

#if UBS_ENABLE_MERGE_TX_PLAN
    /* Coalesced iov view; filled only by builders that rewrite the list (see class comment).
     * Capacity: every merged entry absorbs at least one valid iov, so merged_count <= valid
     * iov count <= UrmaSetting::MAX_TX_IOV_CNT. */
    struct iovec merged_iovs[UrmaSetting::MAX_TX_IOV_CNT];
    int32_t merged_count = 0;  /* 0: plan indexes the caller's array; > 0: plan indexes merged_iovs */
    bool merge_repack = false; /* Merge builder: LARGE batches must repack via WriteLargeIO */
#endif
};

/*
 * Send plan generation interface: splits the whole iov array and produces the ordered batch cuts
 * taken by the executor (DataTxPlanExecutor::Execute). Must finish in a single pass and accumulate
 * total_bytes along the way. Future scenarios (priority scheduling, adaptive fusion, etc.) provide
 * their own implementations.
 * Contract: Build resets the plan and generates from scratch; returns false when the strategy
 * cannot handle the input. iovcnt is defensively clamped to MAX_TX_IOV_CNT here; in the normal
 * path DataTxPreprocess has already dropped entries beyond that bound.
 */
class TxPlanBuilder {
public:
    virtual ~TxPlanBuilder() = default;

    virtual bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept = 0;
};

/*
 * UBS_TX_PLAN_MODE=auto only: pick the plan builder for the current writev from the preprocessed
 * iov size mix (counters come from DataTxPreprocess::Prepare):
 *   tiny > 90%                       -> threshold (inline batching absorbs it)
 *   tiny + small > 90%               -> threshold
 *   tiny + small + medium > 90%      -> compose
 *   otherwise (large dominated)      -> threshold
 * MERGE is deliberately not auto-selected: it repacks whole batches into pool blocks and only
 * pays off for the brpc block layout, so it stays opt-in via UBS_TX_PLAN_MODE=merge.
 * Only auto-mode selections are counted in the _URMA_TPS_* tracepoints.
 */
TxPlanBuilder *SelectTxPlanBuilder(size_t tiny_cnt, size_t small_cnt, size_t medium_cnt, size_t total_cnt) noexcept;

/*
 * Default plan implementation: threshold-based splitting, entry-by-entry equivalent to the
 * original inline batching logic of WriteVOnce (full rules in the Build implementation).
 * Stateless, process-wide singleton.
 */
class ThresholdTxPlanBuilder : public TxPlanBuilder {
public:
    static ThresholdTxPlanBuilder &Instance() noexcept
    {
        static ThresholdTxPlanBuilder instance;
        return instance;
    }

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

    /*
     * Shared conn-buf plan: three-tier (tiny/small/large) state machine. tiny iovs merge into an
     * INLINE batch capped at one 4K page (a lone tiny goes DIRECT); each small iov (2K, 20K] is
     * emitted alone as DIRECT; large iovs (>20K) batch by iov count only. Entry-by-entry rules are
     * documented at the definition.
     */
    bool BuildForSharedConnBuf(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept;

private:
    ThresholdTxPlanBuilder() = default;
};

#if UBS_ENABLE_MERGE_TX_PLAN
/*
 * Mini-block merge implementation: accumulate the caller's iov list into mini-block (64KB by
 * default) sized batches, ALL sent via the large path. Two stages:
 *  1. merge pass — consecutive iovs resident in the same mini block coalesce into one entry:
 *     physically contiguous iovs extend in place (zero copy); non-contiguous ones copy into a
 *     gap when guards allow (destination confined to the list's own span, never overlapping
 *     any list iov or emitted entry — see the Build implementation). Dense upper-layer layouts
 *     (brpc: [body][header] per block, iov order [header, body]) leave no safe gaps and this
 *     stage degenerates to a 1:1 view;
 *  2. batch planning at block payload granularity, every batch LARGE — the large path
 *     (DataTxPlanExecutor::WriteLargePath in merge mode → WriteLargeIO) then repacks each batch into
 *     fresh pool blocks: one contiguous copy per block, one PageBufferInMessage descriptor
 *     per block, so the peer issues one full-block RDMA READ per batch instead of per-message
 *     inline pushes (fewer, larger reads). UBS_INLINE_DATA_THRESHOLD is not consulted: merge
 *     mode deliberately abandons the small-message inline push.
 * Stateless, process-wide singleton; selected via SelectTxPlanBuilder (iov size mix) or
 * UrmaSetting::UBS_TX_PLAN_MODE.
 */
class MergeTxPlanBuilder : public TxPlanBuilder {
public:
    static MergeTxPlanBuilder &Instance() noexcept
    {
        static MergeTxPlanBuilder instance;
        return instance;
    }

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

private:
    MergeTxPlanBuilder() = default;
};
#endif /* UBS_ENABLE_MERGE_TX_PLAN */

/*
 * Compose implementation: pack one writev into one or more PRE_WRITE_COMPOSE messages. In each
 * message every valid iov becomes one slice, in original order:
 *  - iov_len <= URMA_COMPOSE_TINY_IO_MAX (100B): ComposeDataSlice, payload copied inline
 *    into the control message;
 *  - otherwise: ComposePtrSlice, zero-copy pool block pulled by the peer via RDMA READ.
 * Per message limits (runtime configurable): large-IO bytes <= UBS_COMPOSE_MAX_LARGE_64K_UNITS
 * * 64KB (default 16 -> 1MB) and send_buf occupancy <= UBS_COMPOSE_MAX_SEND_BUF_UNITS * 128B
 * (default 8 -> 1KB, including every slice header and inline payload). If any iov is outside the
 * pool the whole plan falls back to ThresholdTxPlanBuilder. The first slice type goes into
 * UrmaMessageHead::first_slice_type (1 bit); every later type is carried by the previous slice's
 * `next_slice_type` field.
 */
class ComposeTxPlanBuilder : public TxPlanBuilder {
public:
    static ComposeTxPlanBuilder &Instance() noexcept
    {
        static ComposeTxPlanBuilder instance;
        return instance;
    }

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

    /* Shared conn-buf: cap one message's control bytes to one 4K page. */
    void SetSendLimit(size_t bytes) noexcept
    {
        sendLimit_ = bytes;
    }

private:
    ComposeTxPlanBuilder() noexcept;

    /* Lifetime-constant limits (UrmaSetting is fixed after init). */
    size_t sendLimit_{0};  /* send_buf bytes per COMPOSE message */
    size_t largeLimit_{0}; /* large-IO bytes per COMPOSE message */
};

/*
 * Send-plan policy. Single concrete implementation: the conn-buf mode is passed by the caller so
 * shared conn-buf (4K page, no merge transport) and dedicated conn-buf select different builders
 * at runtime.
 */
class TxPlanPolicy {
public:
    /* Build the plan according to the policy, including 4K splitting for shared conn-buf. */
    bool Build(bool shared_conn_buf, const DataTxPreprocess &pre, const struct iovec *iov, int iovcnt,
               TxPlan &plan) const noexcept;

private:
    /* Select the builder for the current writev (may be null when fixed by the policy). */
    TxPlanBuilder *SelectShared(const DataTxPreprocess &pre) const noexcept;
    TxPlanBuilder *SelectDedicated(const DataTxPreprocess &pre) const noexcept;
};

/* Process-wide stateless plan policy. */
const TxPlanPolicy &GetTxPlanPolicy() noexcept;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_TX_PLAN_H

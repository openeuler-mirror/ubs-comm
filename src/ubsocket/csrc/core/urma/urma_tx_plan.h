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
#ifndef UBS_COMM_URMA_TX_PLAN_H
#define UBS_COMM_URMA_TX_PLAN_H

#include <sys/uio.h>
#include <cstddef>
#include <cstdint>

namespace ock {
namespace ubs {
struct Block;
namespace urma {

class UrmaIoBufferPool;

/* Batch send type: carried by each plan entry; the executor dispatches on it */
enum class TxBatchType : uint8_t {
    INLINE = 0, /* Small path: ctrl header + payload copied inline into send_buf, WRITE_IN_BAND (WriteInline) */
    LARGE = 1,  /* Large path: page-buffer descriptors + PRE_WRITE, receiver pulls via RDMA READ (WriteLargePath) */
    UNION = 2,  /* Union small batch: payload already copied into a fresh pool mini block (WriteZeroCopy) */
    COMPOSE = 3 /* Compose batch: one PRE_WRITE_COMPOSE message mixing inline tiny IO and page-buffer large IO */
};

/*
 * Send plan entry: logical format [endPos, type].
 * The plan splits the whole iov array in order: the first batch spans [0, endPos), each later
 * batch spans [previous endPos, this endPos); batches are back-to-back and never overlap; an
 * interval may carry null/empty iovs (each write path skips them internally, so the byte stream
 * is unaffected).
 * bytes is the valid-byte total of the batch accumulated during the same pass (same semantics
 * as SumValidIov), saving the executor a second scan.
 */
struct TxBatch {
    int16_t endPos;   /* End position of this batch (exclusive iov index); writev IOV_MAX=1024 fits int16 */
    TxBatchType type; /* Send type of this batch */
    size_t bytes;     /* Valid-byte total of this batch (derived data) */
};

/*
 * Send plan container: fixed-capacity array backed by a ThreadLocal instance, zero heap
 * allocation on the hot path.
 * Capacity safety: every plan batch interval contains at least one valid iov (a batch opens
 * only when a valid iov joins it) and batch intervals never overlap, so batch count <= valid
 * iov count <= iovcnt <= CAPACITY; Append needs no bounds guard.
 * Non-reentrancy: WriteVOnce holds one instance for its whole duration; the write path has no
 * same-thread nested calls.
 *
 * Merged iov view: builders that rewrite the caller's list (MergeTxPlanBuilder,
 * UnionTxPlanBuilder) store the coalesced entries in mergedIovs and leave mergedCount > 0; the
 * plan batches then index into that view instead of the caller's array. Builders that plan the
 * caller's list as-is (ThresholdTxPlanBuilder) leave mergedCount == 0.
 */
class TxPlan {
public:
    static constexpr int CAPACITY = 1024; /* == IOV_MAX: iov array capacity limit of a single writev */

    /* ThreadLocal instance: one per thread, lazily resident from first access */
    static TxPlan &Local() noexcept
    {
        /* Function-scope thread_local: one per thread, lazily resident; TxPlan is trivial, no
         * destructor-registration overhead */
        static thread_local TxPlan localPlan;
        return localPlan;
    }

    void Reset() noexcept;

    /* Drop the initial reference taken by builders that allocate pool blocks (UnionTxPlanBuilder).
     * WriteZeroCopy takes its own reference when posting, so the initial one must be released only
     * after ExecuteTxPlan returns; Release here uses DecRef (never a raw deallocate) to stay safe
     * even when an ack is still in flight. */
    void ReleaseAllocatedBlocks() noexcept;

    void Append(int16_t endPos, TxBatchType type, size_t bytes) noexcept
    {
        /* Capacity safety: see the TxPlan class comment: batch count <= valid iov count <=
         * CAPACITY, no bounds check needed */
        TxBatch &batch = batches[count];
        batch.endPos = endPos;
        batch.type = type;
        batch.bytes = bytes;
        ++count;
    }

    TxBatch batches[CAPACITY];
    int32_t count = 0;     /* Generated batch count */
    size_t totalBytes = 0; /* Valid-byte total of the whole list */

    /* Coalesced iov view; filled only by builders that rewrite the list (see class comment).
     * Capacity: every merged entry absorbs at least one valid iov, so mergedCount <= valid
     * iov count <= CAPACITY. */
    struct iovec mergedIovs[CAPACITY];
    int32_t mergedCount = 0; /* 0: plan indexes the caller's array; > 0: plan indexes mergedIovs */
    /* Blocks allocated by UnionTxPlanBuilder for small-IO aggregation. The plan owns the initial
     * reference; every entry absorbs at least one valid iov, so the count <= valid iov count. */
    int32_t allocatedBlocksCount = 0;
    Block *allocatedBlocks[CAPACITY];
};

/*
 * Send plan generation interface: splits the whole iov array and produces the ordered batch cuts
 * taken by the executor (UrmaTxOps::ExecuteTxPlan). Must finish in a single pass and accumulate
 * totalBytes along the way. Future scenarios (priority scheduling, adaptive fusion, etc.) provide
 * their own implementations.
 * Contract: Build resets the plan and generates from scratch; returns false when the input
 * exceeds capacity (iovcnt > TxPlan::CAPACITY).
 */
class TxPlanBuilder {
public:
    virtual ~TxPlanBuilder() = default;

    virtual bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept = 0;
};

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

private:
    ThresholdTxPlanBuilder() = default;
};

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
 *     (UrmaTxOps::WriteLargePath in merge mode → WriteLargeIO) then repacks each batch into
 *     fresh pool blocks: one contiguous copy per block, one PageBufferInMessage descriptor
 *     per block, so the peer issues one full-block RDMA READ per batch instead of per-message
 *     inline pushes (fewer, larger reads). UBS_INLINE_DATA_THRESHOLD is not consulted: merge
 *     mode deliberately abandons the small-message inline push.
 * Stateless, process-wide singleton; selected via UrmaSetting::UBS_TX_PLAN_MODE.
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

/*
 * Union implementation: walk the caller's iovs in order and group runs by size.
 *  - Consecutive small iovs (>= UBS_WRITE_SMALL_IO_MIN_SIZE (default 4KB) and
 *    <= UBS_WRITE_SMALL_IO_MAX_SIZE (default 16KB)) are copied into a fresh pool mini block and
 *    emitted as ONE merged entry; a small batch is closed when adding the next iov would exceed one
 *    mini block payload, or when the batch already holds UBS_WRITE_SMALL_THRESHOLD (default 16)
 *    original iovs, or when a non-small iov is met.
 *  - Consecutive large iovs are passed through as-is (zero copy) and batched up to
 *    UBS_WRITE_LARGE_THRESHOLD (default 64) original iovs per batch.
 * Small batches are sent via WriteZeroCopy (the data already lives in a pool block); large
 * batches go through the normal large path. Allocation failure (or a missing pool) falls back to
 * ThresholdTxPlanBuilder so writev never fails because of the strategy.
 * Stateless, process-wide singleton; selected via UrmaSetting::UBS_TX_PLAN_MODE ("union").
 */
class UnionTxPlanBuilder : public TxPlanBuilder {
public:
    static UnionTxPlanBuilder &Instance() noexcept
    {
        static UnionTxPlanBuilder instance;
        return instance;
    }

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

private:
    UnionTxPlanBuilder() = default;

    enum class PrepareStatus : uint8_t {
        READY,     /* 参数/环境就绪, 继续遍历 iov */
        DONE_TRUE, /* 空输入等已处理完毕, Build 返回 true */
        DONE_FALSE, /* 超过容量等已处理完毕, Build 返回 false */
        FALLBACK    /* pool 不可用, 需回退阈值策略 */
    };

    struct BuildContext {
        UrmaIoBufferPool *pool = nullptr;
        size_t blockPayload = 0; /* 一个 mini block 可用于载荷的字节数 */
        size_t smallMin = 0;     /* 小IO判定下限: 小于该值的 iov 不参与聚合 */
        size_t smallMax = 0;     /* 小IO判定上限 */
        size_t smallLimit = 1;   /* 小IO聚合批最多包含的原始 iov 个数 */
        size_t largeLimit = 1;   /* 大IO批最多包含的原始 iov 个数 */

        bool IsSmall(size_t len) const noexcept
        {
            return len >= smallMin && len <= smallMax;
        }
    };

    /* 函数前部异常处理: 重置计划、校验入参、探测 pool 并准备聚合参数 */
    PrepareStatus Prepare(const struct iovec *iov, int iovcnt, TxPlan &plan, BuildContext &ctx) noexcept;
    /* 回退阈值策略: 释放本次已分配的 block 后交给 ThresholdTxPlanBuilder */
    bool Fallback(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept;
    /* 处理一段连续小IO: 申请新 block 拷贝聚合; 失败返回 false */
    bool BuildSmallRun(const struct iovec *iov, int iovcnt, int &i, int &mergedCnt, TxPlan &plan,
                       const BuildContext &ctx) noexcept;
    /* 处理一段连续大IO: 原样记录并批量切分; 失败返回 false */
    bool BuildLargeRun(const struct iovec *iov, int iovcnt, int &i, int &mergedCnt, TxPlan &plan,
                       const BuildContext &ctx) noexcept;
};

/*
 * Compose implementation: pack one writev into one or more PRE_WRITE_COMPOSE messages. In each
 * message every valid iov becomes one segment, in original order:
 *  - iov_len <= URMA_COMPOSE_TINY_IO_MAX (100B): ComposeDataSlice, payload copied inline
 *    into the control message;
 *  - otherwise: ComposePtrSlice, zero-copy pool block pulled by the peer via RDMA READ.
 * Per message limits (runtime configurable): large-IO bytes <= UBS_COMPOSE_MAX_LARGE_64K_UNITS
 * * 64KB (default 64 -> 4MB) and send_buf occupancy <= UBS_COMPOSE_MAX_SEND_BUF_UNITS * 128B
 * (default 16 -> 2KB, including every segment header
 * and inline payload). Non-pool large iovs and iovs larger than one mini block payload are not
 * supported, so Build rejects them. The first segment type goes into UrmaMessageHead::reserved
 * (low 2 bits); every later type is carried by the previous segment's `next` field.
 */
class ComposeTxPlanBuilder : public TxPlanBuilder {
public:
    static ComposeTxPlanBuilder &Instance() noexcept
    {
        static ComposeTxPlanBuilder instance;
        return instance;
    }

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

private:
    ComposeTxPlanBuilder() = default;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_TX_PLAN_H

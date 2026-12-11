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
#ifndef UBS_COMM_URMA_FC_TX_CREDIT_SHARD_H
#define UBS_COMM_URMA_FC_TX_CREDIT_SHARD_H

#include <atomic>
#include <cstdint>

#include "common/ubsocket_defines.h"

namespace ock {
namespace ubs {
namespace urma {

/* Which TX-credit shard a set of rows belongs to. It only keeps the per-thread row of two
 * registries apart when they happen to carry the same row count. */
enum class FcShardKind : uint8_t {
    ACQUIRE,
    RELEASE
};

/*
 * One shard registry: a row of per-thread byte balances plus the monotonic allocator that hands each
 * participating thread its own row. Rows are never reused; an exhausted thread falls back to the
 * plain global path (RowOfThisThread() then returns kNoRow, and HasRow() is false).
 *
 * The two TX-credit shards share this registry: the writer's borrow shard (takes a chunk from the
 * pool, spends it conditionally) and the poller's release shard (accumulates, folds past a
 * threshold). What each side does with a row - when to borrow, when to fold, and how a drained
 * balance returns to the pool with the matching wake - stays with the limiter.
 */
template <uint32_t kRows, FcShardKind kKind>
class FcByteShardRegistry {
public:
    static constexpr uint32_t kNoRow = 0xFFFFFFFFu;

    /* Row of the calling thread, allocating one on first use. */
    uint32_t RowOfThisThread() noexcept
    {
        uint32_t row = threadRow_;
        if (UNLIKELY(row > kRows)) {
            row = next_.fetch_add(1U, std::memory_order_relaxed);
            threadRow_ = (row < kRows) ? row : kRows;
        }
        return row;
    }

    /* Row of the calling thread without allocating one (KPI/diagnostics). */
    uint32_t CurrentRowOfThisThread() const noexcept
    {
        return threadRow_;
    }

    bool HasRow(uint32_t row) const noexcept
    {
        return row < kRows;
    }

    /* Spend up to want from the row; false when the balance is short (a cross-thread drain may have
     * taken it). */
    bool Take(uint32_t row, uint64_t want) noexcept
    {
        uint64_t balance = rows_[row].load(std::memory_order_relaxed);
        for (;;) {
            if (balance < want) {
                return false;
            }
            if (rows_[row].compare_exchange_weak(balance, balance - want, std::memory_order_relaxed,
                                                 std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    /* Add to the row; returns the new balance. */
    uint64_t AddAndGet(uint32_t row, uint64_t bytes) noexcept
    {
        return rows_[row].fetch_add(bytes, std::memory_order_relaxed) + bytes;
    }

    /* Take the whole row and reset it to zero: whichever side grabs the balance releases it. */
    uint64_t Exchange(uint32_t row) noexcept
    {
        return rows_[row].exchange(0, std::memory_order_relaxed);
    }

    /* Sum and clear every allocated row. */
    uint64_t SumAndClearAll() noexcept
    {
        const uint32_t rows = AllocatedRows();
        uint64_t sum = 0;
        for (uint32_t i = 0; i < rows; ++i) {
            sum += rows_[i].exchange(0, std::memory_order_relaxed);
        }
        return sum;
    }

    /* Sum of the allocated rows, without clearing them. */
    uint64_t SumAllocated() const noexcept
    {
        const uint32_t rows = AllocatedRows();
        uint64_t sum = 0;
        for (uint32_t i = 0; i < rows; ++i) {
            sum += rows_[i].load(std::memory_order_relaxed);
        }
        return sum;
    }

    /* Zero every row at init. The row allocator is deliberately not reset: monotonic allocation
     * rules out row reuse. */
    void ClearAll() noexcept
    {
        for (uint32_t i = 0; i < kRows; ++i) {
            rows_[i].store(0, std::memory_order_relaxed);
        }
    }

    uint32_t AllocatedRows() const noexcept
    {
        const uint32_t rows = next_.load(std::memory_order_relaxed);
        return (rows < kRows) ? rows : kRows;
    }

private:
    alignas(64) std::atomic<uint64_t> rows_[kRows];
    std::atomic<uint32_t> next_{0};
    static thread_local uint32_t threadRow_;
};

template <uint32_t kRows, FcShardKind kKind>
thread_local uint32_t FcByteShardRegistry<kRows, kKind>::threadRow_ = FcByteShardRegistry<kRows, kKind>::kNoRow;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_CREDIT_SHARD_H

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_POOL_SPACE_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_POOL_SPACE_H

#include <sys/mman.h>
#include <cerrno>

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Tracks the reserved VA and the expansion high-water mark. Callers serialize updates. */
class PoolSpace {
public:
    Result Reserve(const FixedAllocatorOptions &options) noexcept
    {
        const uint64_t spaceSizeBytes = SIZE_1G * options.pool_space_size_gb;

        /* Retry at the next pool-sized address when a hint cannot be honored. */
        const uint64_t baseBytes = SIZE_1T * options.pool_space_start_tb;
        for (uint64_t i = 0; i < POOL_RESERVE_MAX_ATTEMPTS; i++) {
            const uintptr_t candidate = baseBytes + i * spaceSizeBytes;

            auto result = mmap(reinterpret_cast<void *>(candidate), spaceSizeBytes, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            if (result == MAP_FAILED) {
                continue;
            }

            /* Reject an address other than the requested base. */
            if (reinterpret_cast<uintptr_t>(result) != candidate) {
                munmap(result, spaceSizeBytes);
                continue;
            }

            start_ = candidate;
            /* Keep the reserved VMA out of THP: on a 64K-page kernel the fault path picks the
             * largest THP order whose aligned window fits inside the VMA, and a GB-scale
             * VM_HUGEPAGE VMA always fits a 512M PMD window. Expansion re-enables THP per
             * block so the largest fitting order stays 2M. */
            if (madvise(result, spaceSizeBytes, MADV_NOHUGEPAGE) != 0) {
                UBS_VLOG_WARN("[IOBUF_POOL] Failed to exclude pool from huge pages, errno(%d)", errno);
            }
#ifdef ENABLE_OPEN_EULER
            madvise(reinterpret_cast<void *>(start_), spaceSizeBytes, MADV_FCMA_ENABLE);
#endif
            break;
        }

        if (start_ == 0) {
            UBS_VLOG_ERR("[IOBUF_POOL] Failed to reserve pool space from %uTB with size %uGB",
                         options.pool_space_start_tb, options.pool_space_size_gb);
            return UBS_ERROR;
        }

        end_ = start_ + spaceSizeBytes;
        highWater_ = start_;
        return UBS_OK;
    }

    /* The caller unmaps the VA before resetting these bounds. */
    void Reset() noexcept
    {
        start_ = 0;
        end_ = 0;
        highWater_ = 0;
    }

    bool IsReserved() const noexcept
    {
        return start_ != 0;
    }

    uintptr_t Start() const noexcept
    {
        return start_;
    }

    uintptr_t End() const noexcept
    {
        return end_;
    }

    /* End of the VA already assigned to blocks. */
    uintptr_t &HighWaterRef() noexcept
    {
        return highWater_;
    }

    /* The caller supplies an address within the pool. */
    uint32_t BlockIndexOf(uintptr_t addr, uint32_t blockSizeMb) const noexcept
    {
        return static_cast<uint32_t>((addr - start_) / (SIZE_1M * blockSizeMb));
    }

    /* Subtract first to avoid overflow in the range check. */
    bool InRange(uintptr_t addr, uint64_t size) const noexcept
    {
        if (addr < start_ || addr >= end_ || size == 0) {
            return false;
        }
        return size <= end_ - addr;
    }

    uint32_t Slots(uint32_t blockSizeMb) const noexcept
    {
        return static_cast<uint32_t>((end_ - start_) / SIZE_1M / blockSizeMb);
    }

private:
    uintptr_t start_ = 0;
    uintptr_t end_ = 0;
    uintptr_t highWater_ = 0;
};

/* Cache-aligned contiguous metadata indexed by block number. */
class BlockRegistry {
public:
    BlockRegistry() = default;
    BlockRegistry(const BlockRegistry &) = delete;
    BlockRegistry &operator=(const BlockRegistry &) = delete;

    ~BlockRegistry()
    {
        Reset();
    }

    /* Initialize VA slots as RESERVED until registration succeeds. */
    void InitSlots(uintptr_t poolStart, uint32_t slotCount, uint32_t blockSizeKb) noexcept
    {
        Reset();
        if (slotCount == 0) {
            return;
        }

        void *memory = nullptr;
        if (posix_memalign(&memory, CACHE_LINE_ALIGNMENT, sizeof(BlockMeta) * slotCount) != 0) {
            return;
        }
        blocks_ = static_cast<BlockMeta *>(memory);
        count_ = slotCount;
        for (uint32_t i = 0; i < slotCount; i++) {
            BlockMeta *meta = new (&blocks_[i]) BlockMeta();
            meta->address = poolStart + static_cast<uint64_t>(i) * blockSizeKb * SIZE_1K;
            meta->blockIndex = i;
            meta->sizeKb = blockSizeKb;
        }
    }

    void Reset() noexcept
    {
        if (blocks_ != nullptr) {
            free(blocks_);
            blocks_ = nullptr;
        }
        count_ = 0;
    }

    /* The caller checks the index bounds. */
    BlockMeta &operator[](size_t idx) noexcept
    {
        return blocks_[idx];
    }

    const BlockMeta &operator[](size_t idx) const noexcept
    {
        return blocks_[idx];
    }

    size_t size() const noexcept
    {
        return count_;
    }

    BlockMeta *begin() noexcept
    {
        return blocks_;
    }

    BlockMeta *end() noexcept
    {
        return blocks_ + count_;
    }

    const BlockMeta *begin() const noexcept
    {
        return blocks_;
    }

    const BlockMeta *end() const noexcept
    {
        return blocks_ + count_;
    }

private:
    BlockMeta *blocks_ = nullptr;
    uint32_t count_ = 0;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_POOL_SPACE_H

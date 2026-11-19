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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DIRECT_POOL_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DIRECT_POOL_H

#include <map>
#include <vector>

#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_shrink_state.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Per-block free ranges. Callers serialize access. */
class BlockedRangeAllocator {
public:
    Result Init(uintptr_t poolStart, uint32_t blockSizeBytes, uint32_t blockCount) noexcept
    {
        if (blockSizeBytes == 0 || blockCount == 0) {
            return UBS_INVALID_PARAM;
        }
        poolStart_ = poolStart;
        blockSizeBytes_ = blockSizeBytes;
        blockCount_ = blockCount;
        ranges_.clear();
        ranges_.resize(blockCount);
        return UBS_OK;
    }

    void UnInit() noexcept
    {
        ranges_.clear();
        poolStart_ = 0;
        blockSizeBytes_ = 0;
        blockCount_ = 0;
    }

    void RebuildBlock(BlockMeta &meta) noexcept
    {
        if (meta.blockIndex >= blockCount_) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] RebuildBlock dropped: blockIndex %u >= block_count_ %u (addr=0x%lx)",
                           meta.blockIndex, blockCount_, meta.address);
            return;
        }
        auto &vec = ranges_[meta.blockIndex];
        vec.clear();
        vec.push_back(BlockRange{meta.address, static_cast<uint32_t>(static_cast<uint64_t>(meta.sizeKb) * SIZE_1K)});
    }

    /* The caller must ensure that the block has no live allocations. */
    void DetachBlock(BlockMeta &meta) noexcept
    {
        if (meta.blockIndex < blockCount_) {
            ranges_[meta.blockIndex].clear();
        }
    }

    bool Allocate(uint32_t size, uint32_t blockIndex, uintptr_t &address) noexcept
    {
        if (blockIndex >= blockCount_ || size == 0) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] Direct range Allocate rejected: blockIndex=%u block_count_=%u size=%u",
                           blockIndex, blockCount_, size);
            return false;
        }

        auto &vec = ranges_[blockIndex];
        /* Use a linear best-fit search within the block. */
        size_t bestPos = vec.size();
        uint32_t bestBytes = UINT32_MAX;
        for (size_t i = 0; i < vec.size(); ++i) {
            if (vec[i].size_bytes >= size && vec[i].size_bytes < bestBytes) {
                bestBytes = vec[i].size_bytes;
                bestPos = i;
            }
        }
        if (bestPos == vec.size()) {
            return false;
        }

        address = vec[bestPos].address;
        const uint32_t rangeBytes = vec[bestPos].size_bytes;
        vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(bestPos));
        if (rangeBytes > size) {
            BlockRange remain{address + size, rangeBytes - size};
            auto it = vec.begin();
            while (it != vec.end() && it->address < remain.address) {
                ++it;
            }
            vec.insert(it, remain);
        }
        return true;
    }

    /* Coalesce only with adjacent ranges in the same block. */
    bool Free(uintptr_t address, uint32_t size) noexcept
    {
        if (size == 0 || address < poolStart_) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] Direct range Free rejected: addr=0x%lx size=%u pool_start=0x%lx", address,
                           size, poolStart_);
            return false;
        }

        const uint32_t blockIndex = static_cast<uint32_t>((address - poolStart_) / blockSizeBytes_);
        if (blockIndex >= blockCount_) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] Direct range Free rejected: addr=0x%lx maps to blockIndex %u >= %u", address,
                           blockIndex, blockCount_);
            return false;
        }

        auto &vec = ranges_[blockIndex];
        size_t pos = 0;
        while (pos < vec.size() && vec[pos].address < address) {
            ++pos;
        }
        vec.insert(vec.begin() + static_cast<std::ptrdiff_t>(pos), BlockRange{address, size});

        if (pos > 0) {
            auto &prev = vec[pos - 1];
            auto &cur = vec[pos];
            if (prev.address + prev.size_bytes == cur.address) {
                prev.size_bytes += cur.size_bytes;
                vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(pos));
                --pos;
            }
        }
        if (pos + 1 < vec.size()) {
            auto &cur = vec[pos];
            auto &next = vec[pos + 1];
            if (cur.address + cur.size_bytes == next.address) {
                cur.size_bytes += next.size_bytes;
                vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(pos) + 1);
            }
        }
        return true;
    }

private:
    uintptr_t poolStart_ = 0;
    uint32_t blockSizeBytes_ = 0;
    uint32_t blockCount_ = 0;
    std::vector<std::vector<BlockRange>> ranges_; /* One address-sorted list per block. */
};

class DirectPool {
public:
    BlockedRangeAllocator ranges;
    std::map<uintptr_t, uint32_t> allocated;
    std::vector<uint32_t> retiredVas;
    uint32_t usedBlocks = 0;
    uint32_t resident = 0;
    uint32_t minResident = 0;
    /* Track allocated bytes under spinlock_aligned_ for the expansion threshold. */
    uint64_t allocatedBytes = 0;

    Result Init(uintptr_t poolStart, uint32_t blockSizeBytes, uint32_t blockCount) noexcept
    {
        return ranges.Init(poolStart, blockSizeBytes, blockCount);
    }

    void Bind(ShrinkPlane &shrink) noexcept
    {
        shrink_ = &shrink;
    }

    void Reset() noexcept
    {
        ranges.UnInit();
        allocated.clear();
        retiredVas.clear();
        usedBlocks = 0;
        resident = 0;
        minResident = 0;
        allocatedBytes = 0;
    }

    static bool IsUsable(const BlockMeta &meta) noexcept
    {
        return meta.isDirect && (meta.state == BlockState::ACTIVE || meta.state == BlockState::FULL_FREE);
    }

    bool TakeLive(uintptr_t address, uint32_t &sizeOut) noexcept
    {
        auto iter = allocated.find(address);
        if (iter == allocated.end()) {
            return false;
        }
        sizeOut = iter->second;
        allocated.erase(iter);
        return true;
    }

    bool AccountAlloc(BlockMeta &meta, uint32_t size) noexcept
    {
        if (UNLIKELY(meta.state != BlockState::ACTIVE && meta.state != BlockState::FULL_FREE)) {
            return false;
        }
        if (meta.allocatedBytes == 0) {
            usedBlocks++;
            if (meta.state == BlockState::FULL_FREE) {
                meta.state = BlockState::ACTIVE;
                shrink_->Remove(meta);
            }
        }
        meta.allocatedBytes += size;
        allocatedBytes += size;
        return true;
    }

    void AccountFree(BlockMeta &meta, uint32_t size, uint64_t nowMs) noexcept
    {
        uint32_t freedBytes = size;
        if (UNLIKELY(meta.allocatedBytes < size)) {
            UBS_VLOG_ERR("[IOBUF_POOL] Direct block %u accounting underflow on free, size=%u allocatedBytes=%u",
                         meta.blockIndex, size, meta.allocatedBytes);
            freedBytes = meta.allocatedBytes;
            meta.allocatedBytes = 0;
        } else {
            meta.allocatedBytes -= size;
        }
        /* Saturate at zero to match block-level accounting. */
        allocatedBytes = (allocatedBytes >= freedBytes) ? allocatedBytes - freedBytes : 0;
        if (meta.allocatedBytes != 0) {
            return;
        }
        if (LIKELY(meta.state == BlockState::ACTIVE)) {
            if (usedBlocks > 0) {
                usedBlocks--;
            }
            meta.state = BlockState::FULL_FREE;
            meta.fullFreeSinceMs = nowMs;
            shrink_->Push(meta);
            return;
        }
        UBS_VLOG_WARN("[IOBUF_POOL] Direct block %u freed to zero but state %u is not ACTIVE, skip requeue",
                      meta.blockIndex, static_cast<uint32_t>(meta.state));
    }

    void OnPublished() noexcept
    {
        resident++;
    }

    void MarkPublishFullyFree(BlockMeta &meta, uint64_t nowMs) noexcept
    {
        if (meta.state != BlockState::ACTIVE || meta.allocatedBytes != 0) {
            return;
        }
        meta.state = BlockState::FULL_FREE;
        meta.fullFreeSinceMs = nowMs;
        shrink_->Push(meta);
    }

    void OnRetired(BlockMeta &meta, bool reclaimed) noexcept
    {
        if (resident > 0) {
            resident--;
        }
        if (reclaimed) {
            meta.registered = false;
            meta.state = BlockState::RETIRED;
            retiredVas.push_back(meta.blockIndex);
        } else {
            meta.state = BlockState::ERROR;
        }
    }

private:
    ShrinkPlane *shrink_ = nullptr;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DIRECT_POOL_H

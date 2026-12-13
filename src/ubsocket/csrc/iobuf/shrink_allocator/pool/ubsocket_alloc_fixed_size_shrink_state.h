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

#ifndef UBS_COMM_UBSOCKET_SHRINK_STATE_H
#define UBS_COMM_UBSOCKET_SHRINK_STATE_H

#include <algorithm>

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

struct ShrinkPolicy {
    uint32_t decayMs = 0;
    uint32_t minisPerBlock = 0;
    uint32_t minFreeBlocks = 0;
    uint32_t freeRatio = 0;
};

struct ShrinkPoolUsage {
    uint32_t resident = 0;
    uint32_t used = 0;
    uint32_t minResident = 0;
};

/* Retirement candidates and policy helpers. Callers hold spinlock_aligned_. */
class ShrinkPlane {
public:
    /* Capture under lock and log after retirement. */
    struct RetireStats {
        uint64_t ageMs = 0;
        uint32_t resident = 0;
        uint32_t used = 0;
        uint32_t free = 0;
        uint32_t waterline = 0;
        uint32_t fullFree = 0;
    };

    BlockMeta *candidateHead = nullptr;
    RetireStats claim;

    void Reset() noexcept
    {
        candidateHead = nullptr;
        claim = RetireStats{};
    }

    void Push(BlockMeta &meta) noexcept
    {
        meta.candNext = candidateHead;
        candidateHead = &meta;
    }

    void Remove(BlockMeta &meta) noexcept
    {
        BlockMeta **pp = &candidateHead;
        while (*pp != nullptr) {
            if (*pp == &meta) {
                *pp = meta.candNext;
                meta.candNext = nullptr;
                return;
            }
            pp = &(*pp)->candNext;
        }
    }

    /* caller holds spinlock_aligned_; run before Remove(meta); fullFree walks the candidate chain. */
    void TakeClaimSnapshot(const BlockMeta &meta, uint64_t nowMs, const ShrinkPoolUsage &usage,
                           const ShrinkPolicy &policy) noexcept
    {
        claim.ageMs = nowMs - meta.fullFreeSinceMs;
        claim.resident = usage.resident;
        claim.used = usage.used;
        claim.free = usage.resident - usage.used;
        claim.waterline =
            static_cast<uint32_t>(WaterlineThreshold(usage.resident, policy.minFreeBlocks, policy.freeRatio));
        claim.fullFree = 0;
        for (const BlockMeta *m = candidateHead; m != nullptr; m = m->candNext) {
            if (m->isDirect == meta.isDirect) {
                claim.fullFree++;
            }
        }
    }

    /* Compute the minimum free blocks required after retiring one block. */
    static uint64_t WaterlineThreshold(uint32_t resident, uint32_t minFreeBlocks, uint32_t freeRatio) noexcept
    {
        const uint64_t targetResident = static_cast<uint64_t>(resident) - 1;
        return std::max(static_cast<uint64_t>(minFreeBlocks),
                        (targetResident * freeRatio + (PERCENT_BASE - 1)) / PERCENT_BASE);
    }

    static bool WaterlineAllows(const ShrinkPoolUsage &usage, const ShrinkPolicy &policy) noexcept
    {
        if (usage.resident <= usage.minResident) {
            return false;
        }
        const uint32_t freeBlocks = usage.resident - usage.used;
        if (freeBlocks == 0) {
            return false;
        }
        const uint64_t targetFree = static_cast<uint64_t>(freeBlocks) - 1;
        return targetFree >= WaterlineThreshold(usage.resident, policy.minFreeBlocks, policy.freeRatio);
    }

    static bool DecayAged(const BlockMeta &meta, uint64_t nowMs, uint32_t decayMs) noexcept
    {
        return nowMs >= meta.fullFreeSinceMs && nowMs - meta.fullFreeSinceMs >= decayMs;
    }

    static bool IsFullyIdle(const BlockMeta &meta, uint32_t minisPerBlock) noexcept
    {
        if (meta.state != BlockState::FULL_FREE) {
            return false;
        }
        if (meta.isDirect) {
            return meta.allocatedBytes == 0;
        }
        return meta.freeMinis == minisPerBlock;
    }
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif

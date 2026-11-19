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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MINI_POOL_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MINI_POOL_H

#include <algorithm>
#include <vector>

#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_pool_space.h"
#include "iobuf/shrink_allocator/pool/ubsocket_alloc_fixed_size_shrink_state.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Pool geometry and shared references remain fixed after initialization. */
struct MiniPoolEnv {
    uint32_t minisPerBlock = 0;
    uint32_t blockSizeMb = 0;
    uint32_t batchSize = 0;
    const PoolSpace *space = nullptr;
    ShrinkPlane *shrink = nullptr;
    BlockRegistry *blocks = nullptr;
};

/* Callers hold spinlock_aligned_. Each block owns its free list and is bucketed by freeMinis / batchSize. */
class MiniPool {
public:
    std::vector<BlockMeta *> buckets;
    std::vector<uint32_t> retiredVas;
    uint32_t freeMinis = 0; /* Total free minis, including partial batches. */
    uint64_t totalMini = 0;
    uint32_t resident = 0;
    uint32_t usedBlocks = 0;
    uint32_t minResident = 0;

    void Init(uint32_t maxBatches, const MiniPoolEnv &env) noexcept
    {
        buckets.assign(static_cast<size_t>(maxBatches) + 1, nullptr);
        env_ = env;
    }

    void Reset() noexcept
    {
        buckets.clear();
        retiredVas.clear();
        freeMinis = 0;
        totalMini = 0;
        resident = 0;
        usedBlocks = 0;
        minResident = 0;
        env_ = MiniPoolEnv();
    }

    /* Unlink before changing freeMinis, which determines the bucket index. */
    void BucketRemove(BlockMeta &meta) noexcept
    {
        const uint32_t batches = meta.freeMinis / env_.batchSize;
        if (batches == 0 || batches >= buckets.size()) {
            meta.activePrev = nullptr;
            meta.activeNext = nullptr;
            return;
        }

        auto *&head = buckets[batches];
        if (meta.activePrev != nullptr) {
            meta.activePrev->activeNext = meta.activeNext;
        } else if (head == &meta) {
            head = meta.activeNext;
        }
        if (meta.activeNext != nullptr) {
            meta.activeNext->activePrev = meta.activePrev;
        }
        meta.activePrev = nullptr;
        meta.activeNext = nullptr;
    }

    void BucketMove(BlockMeta &meta, uint32_t newFreeMinis) noexcept
    {
        BucketRemove(meta);
        meta.freeMinis = newFreeMinis;

        const uint32_t batches = newFreeMinis / env_.batchSize;
        if (batches == 0 || batches >= buckets.size()) {
            meta.activePrev = nullptr;
            meta.activeNext = nullptr;
            return;
        }
        auto *&head = buckets[batches];
        meta.activePrev = nullptr;
        meta.activeNext = head;
        if (head != nullptr) {
            head->activePrev = &meta;
        }
        head = &meta;
    }

    /* Fill partially used blocks first so more blocks can stay fully free. */
    BlockMeta *LowestNonEmptyBucket() const noexcept
    {
        for (size_t i = 1; i < buckets.size(); ++i) {
            if (buckets[i] != nullptr) {
                return buckets[i];
            }
        }
        return nullptr;
    }

    void NoteBorrowFromFull(BlockMeta &meta) noexcept
    {
        if (meta.state == BlockState::FULL_FREE) {
            env_.shrink->Remove(meta);
        }
        meta.state = BlockState::ACTIVE;
        usedBlocks++;
    }

    void NoteReturnToFull(BlockMeta &meta, uint64_t nowMs) noexcept
    {
        meta.state = BlockState::FULL_FREE;
        meta.fullFreeSinceMs = nowMs;
        env_.shrink->Push(meta);
        if (usedBlocks > 0) {
            usedBlocks--;
        }
    }

    void OnPublished() noexcept
    {
        resident++;
    }

    void MarkPublishFullyFree(BlockMeta &meta, uint64_t nowMs) noexcept
    {
        if (meta.state != BlockState::ACTIVE || meta.freeMinis != env_.minisPerBlock) {
            return;
        }
        meta.state = BlockState::FULL_FREE;
        meta.fullFreeSinceMs = nowMs;
        env_.shrink->Push(meta);
    }

    void AttachNewBlock(BlockMeta &meta, FixedMiniBlock *head, uint32_t count) noexcept
    {
        if (head == nullptr || count == 0) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] AttachNewBlock dropped: block %u head=%p count=%u", meta.blockIndex,
                           static_cast<void *>(head), count);
            return;
        }
        meta.freeHead = head;
        BucketMove(meta, count);
        freeMinis += count;
        totalMini += count;
    }

    /* Detach whole batches and fail if the free list is shorter than its count. */
    bool DetachFreeMinis(BlockMeta &meta, uint32_t wantMinis, uint32_t &taken, FixedMiniBlock *&segHead,
                         FixedMiniBlock *&segTail) noexcept
    {
        const uint32_t batches = meta.freeMinis / env_.batchSize;
        taken = std::min(wantMinis, batches * env_.batchSize);
        segHead = meta.freeHead;
        segTail = segHead;
        FixedMiniBlock *batchHead = segHead;
        uint32_t batchRemaining = env_.batchSize;
        for (uint32_t i = 1; i <= taken; ++i) {
            if (segTail == nullptr) {
                return false;
            }
            if (--batchRemaining == 0) {
                batchHead->next_n_m = segTail;
                batchHead = segTail->next;
                batchRemaining = env_.batchSize;
            }
            if (i < taken) {
                segTail = segTail->next;
            }
        }
        if (taken == 0 || segTail == nullptr) {
            return false;
        }

        const bool wasFull = (meta.freeMinis == env_.minisPerBlock);
        meta.freeHead = segTail->next;
        segTail->next = nullptr;
        if (wasFull) {
            NoteBorrowFromFull(meta);
        }
        BucketMove(meta, meta.freeMinis - taken);
        return true;
    }

    void Quarantine(BlockMeta &meta) noexcept
    {
        UBS_VLOG_ERR("[IOBUF_POOL] Quarantine malformed mini block %u (state %u, freeMinis %u)", meta.blockIndex,
                     static_cast<uint32_t>(meta.state), meta.freeMinis);

        env_.shrink->Remove(meta);
        if (meta.state != BlockState::FULL_FREE && usedBlocks > 0) {
            usedBlocks--;
        }
        BucketRemove(meta);
        freeMinis = (freeMinis >= meta.freeMinis) ? freeMinis - meta.freeMinis : 0;
        totalMini = (totalMini >= env_.minisPerBlock) ? totalMini - env_.minisPerBlock : 0;

        meta.state = BlockState::ERROR;
        meta.freeHead = nullptr;
        meta.freeMinis = 0;
    }

    void StripForShrinkClaim(BlockMeta &meta) noexcept
    {
        /* The retirement claim guarantees that the whole block is free. */
        BucketRemove(meta);
        freeMinis = (freeMinis >= meta.freeMinis) ? freeMinis - meta.freeMinis : 0;
        meta.freeHead = nullptr;
        meta.freeMinis = 0;
    }

    /* The caller holds both spinlocks. */
    uint32_t AllocatePartialLocked(uint32_t requestSize, FixedMiniBlock *&blocks) noexcept
    {
        uint32_t allocated = 0;
        FixedMiniBlock *head = nullptr;
        FixedMiniBlock *tail = nullptr;

        if (freeMinis < env_.batchSize) {
            return 0;
        }

        while (allocated < requestSize) {
            BlockMeta *meta = LowestNonEmptyBucket();
            if (meta == nullptr) {
                break;
            }
            FixedMiniBlock *segHead = nullptr;
            FixedMiniBlock *segTail = nullptr;
            uint32_t taken = 0;
            if (!DetachFreeMinis(*meta, requestSize - allocated, taken, segHead, segTail)) {
                Quarantine(*meta);
                continue;
            }
            if (head == nullptr) {
                head = segHead;
            } else {
                tail->next = segHead;
            }
            tail = segTail;
            allocated += taken;
        }

        if (allocated > 0) {
            freeMinis -= allocated;
            head->tail = tail;
            blocks = head;
        }
        return allocated;
    }

    /* The caller holds both spinlocks. */
    void FreeLocked(FixedMiniBlock *block, uint32_t freeSize, uint64_t nowMs) noexcept
    {
        FixedMiniBlock *current = block;
        for (uint32_t i = 0; i < freeSize && current != nullptr; ++i) {
            FixedMiniBlock *next = current->next;
            BlockMeta &meta = MetaOf(reinterpret_cast<uintptr_t>(current));
            InsertFreeMini(meta, current, nowMs);
            current = next;
        }
    }

    void OnRetired(BlockMeta &meta, bool reclaimed) noexcept
    {
        if (resident > 0) {
            resident--;
        }
        totalMini = (totalMini >= env_.minisPerBlock) ? totalMini - env_.minisPerBlock : 0;
        if (reclaimed) {
            meta.registered = false;
            meta.state = BlockState::RETIRED;
            retiredVas.push_back(meta.blockIndex);
        } else {
            meta.state = BlockState::ERROR;
        }
    }

private:
    void InsertFreeMini(BlockMeta &meta, FixedMiniBlock *mini, uint64_t nowMs) noexcept
    {
        if (meta.state != BlockState::ACTIVE) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] Drop late mini block of non-allocatable block %u (state %u)", meta.blockIndex,
                           static_cast<uint32_t>(meta.state));
            return;
        }
        mini->next = meta.freeHead;
        mini->tail = nullptr;
        meta.freeHead = mini;
        freeMinis++;
        BucketMove(meta, meta.freeMinis + 1);
        if (meta.freeMinis == env_.minisPerBlock) {
            NoteReturnToFull(meta, nowMs);
        }
    }

    BlockMeta &MetaOf(uintptr_t addr) noexcept
    {
        return (*env_.blocks)[env_.space->BlockIndexOf(addr, env_.blockSizeMb)];
    }

    MiniPoolEnv env_;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MINI_POOL_H

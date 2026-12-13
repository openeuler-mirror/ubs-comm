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
#include <sys/mman.h>

#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "profiling/ubsocket_prof.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

void Maintainer::ShrinkAll(FixedGlobalCache &gc) noexcept
{
    if (gc.options_.expanded_callback == nullptr) {
        UBS_VLOG_WARN("[IOBUF_POOL] Option 'expanded_callback' is nullptr");
        return;
    }

    /* Only blocks with a successful ADD still require REMOVE. */
    for (auto &meta : gc.blocks_) {
        if (!meta.registered) {
            continue;
        }
        auto result = gc.options_.expanded_callback(meta.address, SIZE_1K * meta.sizeKb, BlockExpandFlag::REMOVE);
        if (result != UBS_OK) {
            /* Record the error before the pool mapping is released. */
            UBS_VLOG_ERR("[IOBUF_POOL] Failed to invoke callback when shrink block %u at 0x%lx", meta.blockIndex,
                         meta.address);
            meta.state = BlockState::ERROR;
            continue;
        }
        meta.registered = false;
        meta.state = BlockState::RETIRED;
    }
}

void Maintainer::Start(FixedGlobalCache &gc) noexcept
{
    if (running.exchange(true)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Maintenance thread already running");
        return;
    }

    FixedGlobalCache *owner = &gc;
    thread = std::thread([this, owner]() { Run(*owner); });
    UBS_VLOG_DEBUG("[IOBUF_POOL] Maintenance thread started");
}

void Maintainer::Stop(FixedGlobalCache &gc) noexcept
{
    (void)gc;
    if (!running.exchange(false)) {
        return;
    }

    {
        /* Cancel pending expansions with UBS_ERROR so waiters cannot see a stale success. */
        std::lock_guard<std::mutex> lock(mutex);
        miniExpandPending = false;
        directExpandPending = false;
        lastMiniExpandResult = UBS_ERROR;
        lastDirectExpandResult = UBS_ERROR;
    }
    cv.notify_all();

    if (thread.joinable()) {
        try {
            thread.join();
        } catch (...) {
            UBS_VLOG_ERR("[IOBUF_POOL] Exception caught during maintenance thread join");
        }
    }
}

void Maintainer::Run(FixedGlobalCache &gc) noexcept
{
    pthread_setname_np(pthread_self(), "ubs_iobuf_maintain");
    UBS_VLOG_INFO("[IOBUF_POOL] iobuf maintenance thread started: tick=%ums decay=%ums cooldown=%ums",
                  gc.options_.shrink_tick_ms, gc.options_.shrink_decay_ms, gc.options_.shrink_cooldown_ms);

    while (running.load()) {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, std::chrono::milliseconds(gc.options_.shrink_tick_ms),
                    [&]() { return !running.load() || miniExpandPending || directExpandPending; });
        if (!running.load()) {
            break;
        }

        bool doMini = miniExpandPending;
        bool doDirect = directExpandPending;
        lock.unlock();

        Result miniResult = UBS_OK;
        Result directResult = UBS_OK;
        if (doMini) {
            miniResult = DoExpandMini(gc);
        }
        if (doDirect) {
            directResult = DoExpandDirect(gc);
        }

        lock.lock();
        if (doMini) {
            gc.dfx_.DfxNoteExpandMini(miniResult);
            miniExpandPending = false;
            lastMiniExpandResult = miniResult;
            if (miniResult != UBS_OK) {
                UBS_VLOG_DEBUG("[IOBUF_POOL] Maintenance expand mini failed, result=%d", miniResult);
            }
        }
        if (doDirect) {
            gc.dfx_.DfxNoteExpandDirect(directResult);
            directExpandPending = false;
            lastDirectExpandResult = directResult;
            if (directResult != UBS_OK) {
                UBS_VLOG_DEBUG("[IOBUF_POOL] Maintenance expand direct failed, result=%d", directResult);
            }
        }
        lock.unlock();
        cv.notify_all();

        TryRetire(gc, FixedGlobalCache::NowMs());
    }
    UBS_VLOG_INFO("[IOBUF_POOL] Ubs iobuf maintenance thread is end.");
}

/* Claim a decay-aged block and mark it RETIRING before releasing the lock. */
void Maintainer::TryRetire(FixedGlobalCache &gc, uint64_t nowMs) noexcept
{
    /* Acquire gc.mutex_ before spinlock_aligned_. */
    BlockMeta *target = nullptr;
    uint64_t sinceLastRetireMs = 0;
    {
        std::lock_guard<std::mutex> dlock(gc.mutex_);
        pthread_spin_lock(&gc.spinlock_aligned_);
        sinceLastRetireMs = nowMs - lastRetireMs;
        if (sinceLastRetireMs < gc.options_.shrink_cooldown_ms) {
            pthread_spin_unlock(&gc.spinlock_aligned_);
            return;
        }
        ShrinkPolicy policy;
        policy.decayMs = gc.options_.shrink_decay_ms;
        policy.minisPerBlock = gc.minis_per_block_;
        policy.minFreeBlocks = gc.options_.shrink_min_free_blocks;
        policy.freeRatio = gc.options_.shrink_free_ratio;
        for (auto *p = gc.shrink_.candidateHead; p != nullptr; p = p->candNext) {
            if (!ShrinkPlane::DecayAged(*p, nowMs, policy.decayMs) ||
                !ShrinkPlane::IsFullyIdle(*p, policy.minisPerBlock)) {
                continue;
            }
            ShrinkPoolUsage usage;
            usage.resident = p->isDirect ? gc.direct_.resident : gc.mini_.resident;
            usage.used = p->isDirect ? gc.direct_.usedBlocks : gc.mini_.usedBlocks;
            usage.minResident = p->isDirect ? gc.direct_.minResident : gc.mini_.minResident;
            if (!ShrinkPlane::WaterlineAllows(usage, policy)) {
                continue;
            }
            gc.shrink_.TakeClaimSnapshot(*p, nowMs, usage, policy);
            gc.shrink_.Remove(*p);
            if (!p->isDirect) {
                gc.mini_.StripForShrinkClaim(*p);
            }
            p->freeHead = nullptr;
            p->freeMinis = 0;
            p->allocatedBytes = 0;
            p->activePrev = nullptr;
            p->activeNext = nullptr;
            p->fullFreeSinceMs = 0;
            p->state = BlockState::RETIRING;
            lastRetireMs = nowMs;
            target = p;
            break;
        }
        pthread_spin_unlock(&gc.spinlock_aligned_);
        if (target == nullptr) {
            UBS_VLOG_DEBUG("[IOBUF_POOL] tick shrink: no decay-aged shrinkable candidate, since_last_retire=%llums",
                           static_cast<unsigned long long>(sinceLastRetireMs));
            return;
        }
    }
    UBS_VLOG_DEBUG("[IOBUF_POOL] block %u (%s) idle for >= %ums, retiring", target->blockIndex,
                   target->isDirect ? "direct" : "mini", gc.options_.shrink_decay_ms);

    FinishRetire(gc, target, nowMs);
}

void Maintainer::FinishRetire(FixedGlobalCache &gc, BlockMeta *meta, uint64_t nowMs) noexcept
{
    /* Unregister from all contexts before releasing pinned pages. */
    auto result = gc.options_.expanded_callback(meta->address, SIZE_1K * meta->sizeKb, BlockExpandFlag::REMOVE);
    const bool reclaimed = (result == UBS_OK);
    if (reclaimed) {
        gc.dfx_.DfxNoteShrinkRetired(meta->isDirect);
        if (madvise(reinterpret_cast<void *>(meta->address), static_cast<size_t>(meta->sizeKb) * SIZE_1K,
                    MADV_DONTNEED) != 0) {
            /* The VA can still be reused after a failed madvise. */
            UBS_VLOG_WARN("[IOBUF_POOL] Block %u at 0x%lx: madvise MADV_DONTNEED failed, RSS will not drop",
                          meta->blockIndex, meta->address);
        }
    } else {
        gc.dfx_.DfxNoteShrinkFail(meta->isDirect);
        UBS_VLOG_ERR("[IOBUF_POOL] Block %u at 0x%lx: unregister failed, isolated as ERROR", meta->blockIndex,
                     meta->address);
    }

    if (meta->isDirect) {
        std::lock_guard<std::mutex> lock(gc.mutex_);
        gc.direct_.ranges.DetachBlock(*meta);
    }

    pthread_spin_lock(&gc.spinlock_aligned_);
    if (meta->isDirect) {
        gc.direct_.OnRetired(*meta, reclaimed);
    } else {
        gc.mini_.OnRetired(*meta, reclaimed);
    }
    pthread_spin_unlock(&gc.spinlock_aligned_);

    if (reclaimed) {
        UBS_VLOG_INFO("[IOBUF_POOL] [shrink] %s pool: block %u idle=%lums >= decay=%ums (all-free & block-pure), "
                      "waterline: free_after_retire=%u >= max(min_free=%u, %u%% of resident=%u)=%u, "
                      "resident=%u > min_resident; pool at claim: used=%u free=%u full_free=%u (%uKB freed)",
                      meta->isDirect ? "direct" : "mini", meta->blockIndex,
                      static_cast<unsigned long>(gc.shrink_.claim.ageMs),
                      static_cast<unsigned long>(gc.options_.shrink_decay_ms), gc.shrink_.claim.free - 1,
                      gc.options_.shrink_min_free_blocks, gc.options_.shrink_free_ratio, gc.shrink_.claim.resident - 1,
                      gc.shrink_.claim.waterline, gc.shrink_.claim.resident, gc.shrink_.claim.used,
                      gc.shrink_.claim.free, gc.shrink_.claim.fullFree, meta->sizeKb);
    }
}

/* ---- FixedGlobalCache thin wire ---- */
Result Maintainer::ExpandOneBlock(FixedGlobalCache &gc, BlockMeta &meta) noexcept
{
    pthread_spin_lock(&gc.spinlock_aligned_);
    meta.state = BlockState::REGISTERING;
    pthread_spin_unlock(&gc.spinlock_aligned_);

    /* Enable THP only for this block while the callback pins its pages: the fault path picks the
     * largest THP order whose aligned window fits inside the VMA, so a block-sized VM_HUGEPAGE
     * VMA caps the mapping at 2M on a 64K-page kernel instead of 512M. Restore MADV_NOHUGEPAGE
     * right after so the VMA merges back and khugepaged stops scanning the pool. */
    const uint64_t blockBytes = SIZE_1K * meta.sizeKb;
    if (madvise(reinterpret_cast<void *>(meta.address), blockBytes, MADV_HUGEPAGE) != 0) {
        UBS_VLOG_WARN("[IOBUF_POOL] Failed to request huge pages for block %u at 0x%lx", meta.blockIndex,
                      meta.address);
    }
    auto result = gc.options_.expanded_callback(meta.address, blockBytes, BlockExpandFlag::ADD);
    if (madvise(reinterpret_cast<void *>(meta.address), blockBytes, MADV_NOHUGEPAGE) != 0) {
        UBS_VLOG_WARN("[IOBUF_POOL] Failed to restore huge page policy for block %u at 0x%lx", meta.blockIndex,
                      meta.address);
    }
    if (result != UBS_OK) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to register block %u at 0x%lx, disable it", meta.blockIndex, meta.address);
        pthread_spin_lock(&gc.spinlock_aligned_);
        meta.state = BlockState::ERROR;
        pthread_spin_unlock(&gc.spinlock_aligned_);
        return result;
    }

    pthread_spin_lock(&gc.spinlock_aligned_);
    meta.state = BlockState::ACTIVE;
    meta.registered = true;
    if (meta.isDirect) {
        gc.direct_.OnPublished();
    } else {
        gc.mini_.OnPublished();
    }
    pthread_spin_unlock(&gc.spinlock_aligned_);
    return UBS_OK;
}

Result Maintainer::ExpandMiniFromHighWater(FixedGlobalCache &gc) noexcept
{
    const uint64_t expand_begin_ns = ubsocket_get_timeNs();
    BlockMeta *mp = nullptr;
    uintptr_t cur = 0;
    const uint64_t blockBytes = static_cast<uint64_t>(gc.options_.block_size_mb) * SIZE_1M;
    pthread_spin_lock(&gc.spinlock_aligned_);
    cur = gc.space_.HighWaterRef();
    const uint32_t index = gc.BlockIndexOf(cur);
    /* The remaining VA may be smaller than one block. */
    if (gc.space_.End() - cur < blockBytes || index >= gc.blocks_.size()) {
        pthread_spin_unlock(&gc.spinlock_aligned_);
        UBS_VLOG_ERR_EVERY_SECOND(
            "[IOBUF_POOL] Failed to expand block as run out of space, start 0x%lx-end 0x%lx, current 0x%lx",
            gc.space_.Start(), gc.space_.End(), cur);
        return UBS_ERROR;
    }
    mp = &gc.blocks_[index];
    gc.space_.HighWaterRef() = cur + blockBytes;
    mp->isDirect = false;
    pthread_spin_unlock(&gc.spinlock_aligned_);

    auto &meta = *mp;
    auto result = ExpandOneBlock(gc, meta);
    if (result != UBS_OK) {
        const uint64_t expand_cost_us = (ubsocket_get_timeNs() - expand_begin_ns) / 1000;
        UBS_SLOG_WARN("[IOBUF_POOL] [expand] IOBUF mini pool ExpandOneBlock failed while carving from high water, so "
                      "this expansion attempt aborts and the caller receives an error; check registration and THP "
                      "paths. ( block=" << meta.blockIndex << ", result=" << result
                      << ", cost_us=" << expand_cost_us << " )");
        return result;
    }

    uint32_t count = 0;
    FixedMiniBlock *head = nullptr;
    MakeMiniBlocksForBlock(gc, meta, count, head);
    AttachMiniBatch(gc, meta, head, count);
    /* PreExpandBlocksLocked runs before the maintenance thread starts, so its blocks are init-path, not async. */
    const char *provenance = gc.maintainer_.running.load() ?
                             (gc.maintainer_.miniExpandBySync.load(std::memory_order_relaxed) ? "sync" : "async") :
                             "init path";
    const uint64_t expand_cost_us = (ubsocket_get_timeNs() - expand_begin_ns) / 1000;
    UBS_SLOG_INFO("[IOBUF_POOL] [expand] IOBUF mini pool registered a new block from high water and attached minis for "
                  "allocation. ( block=" << meta.blockIndex << ", provenance=" << provenance << ", minis=" << count
                  << ", cost_us=" << expand_cost_us << " )");
    return UBS_OK;
}

/* Run the registration callback outside gc.mutex_. RebuildBlock takes the mutex itself. */
Result Maintainer::ExpandDirectFromHighWater(FixedGlobalCache &gc) noexcept
{
    BlockMeta *meta = nullptr;
    auto result = ExpandDirectBlock(gc, meta);
    if (result != UBS_OK) {
        return result;
    }

    {
        std::lock_guard<std::mutex> lock(gc.mutex_);
        gc.direct_.ranges.RebuildBlock(*meta);
    }
    pthread_spin_lock(&gc.spinlock_aligned_);
    gc.direct_.MarkPublishFullyFree(*meta, FixedGlobalCache::NowMs());
    const uint32_t resident = gc.direct_.resident;
    const uint32_t usedBlocks = gc.direct_.usedBlocks;
    const uint64_t allocatedBytes = gc.direct_.allocatedBytes;
    pthread_spin_unlock(&gc.spinlock_aligned_);
    UBS_VLOG_INFO("[IOBUF_POOL] [expand] direct pool: block %u registered at high water (%s), %uKB, resident=%u "
                  "used=%u allocated=%luB",
                  meta->blockIndex, gc.maintainer_.directExpandBySync.load(std::memory_order_relaxed) ? "sync" :
                                                                                                       "async",
                  meta->sizeKb, resident, usedBlocks, static_cast<unsigned long>(allocatedBytes));
    return UBS_OK;
}

Result Maintainer::ExpandDirectFromHighWaterLocked(FixedGlobalCache &gc) noexcept
{
    BlockMeta *meta = nullptr;
    auto result = ExpandDirectBlock(gc, meta);
    if (result != UBS_OK) {
        return result;
    }

    /* The initialization path already holds gc.mutex_. */
    gc.direct_.ranges.RebuildBlock(*meta);
    pthread_spin_lock(&gc.spinlock_aligned_);
    gc.direct_.MarkPublishFullyFree(*meta, FixedGlobalCache::NowMs());
    const uint32_t resident = gc.direct_.resident;
    const uint32_t usedBlocks = gc.direct_.usedBlocks;
    const uint64_t allocatedBytes = gc.direct_.allocatedBytes;
    pthread_spin_unlock(&gc.spinlock_aligned_);
    UBS_VLOG_INFO("[IOBUF_POOL] [expand] direct pool: block %u registered at high water (init path), %uKB, "
                  "resident=%u used=%u allocated=%luB",
                  meta->blockIndex, meta->sizeKb, resident, usedBlocks, static_cast<unsigned long>(allocatedBytes));
    return UBS_OK;
}

Result Maintainer::ExpandDirectBlock(FixedGlobalCache &gc, BlockMeta *&meta) noexcept
{
    pthread_spin_lock(&gc.spinlock_aligned_);
    const uintptr_t cur = gc.space_.HighWaterRef();
    const uint32_t index = gc.BlockIndexOf(cur);
    const uint64_t blockBytes = static_cast<uint64_t>(gc.options_.block_size_mb) * SIZE_1M;
    if (gc.space_.End() - cur < blockBytes || index >= gc.blocks_.size()) {
        pthread_spin_unlock(&gc.spinlock_aligned_);
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to expand direct block as run out of space, start 0x%lx-end 0x%lx, "
                     "current 0x%lx, need %luKB",
                     gc.space_.Start(), gc.space_.End(), cur, static_cast<unsigned long>(blockBytes / SIZE_1K));
        return UBS_ERROR;
    }
    meta = &gc.blocks_[index];
    gc.space_.HighWaterRef() = cur + blockBytes;
    meta->isDirect = true;
    const uintptr_t newHigh = gc.space_.HighWaterRef();
    pthread_spin_unlock(&gc.spinlock_aligned_);
    UBS_VLOG_DEBUG("[IOBUF_POOL] [expand] direct pool: cut block %u at 0x%lx (%luKB), high water 0x%lx -> 0x%lx",
                   meta->blockIndex, meta->address, static_cast<unsigned long>(blockBytes / SIZE_1K), cur, newHigh);
    return ExpandOneBlock(gc, *meta);
}

Result Maintainer::DoExpandMini(FixedGlobalCache &gc) noexcept
{
    if (!NeedAsyncExpand(gc)) {
        return UBS_OK;
    }

    /* Try retired addresses first and skip any block that fails registration. */
    for (;;) {
        uint32_t idx;
        pthread_spin_lock(&gc.spinlock_aligned_);
        if (!gc.mini_.retiredVas.empty()) {
            idx = gc.mini_.retiredVas.back();
            gc.mini_.retiredVas.pop_back();
        } else {
            idx = UINT32_MAX;
        }
        pthread_spin_unlock(&gc.spinlock_aligned_);

        if (idx == UINT32_MAX) {
            break;
        }

        auto &meta = gc.blocks_[idx];
        auto result = ExpandOneBlock(gc, meta);
        if (result != UBS_OK) {
            UBS_VLOG_WARN("[IOBUF_POOL] expand mini: reuse of block %u failed, trying next candidate", idx);
            continue;
        }
        uint32_t count = 0;
        FixedMiniBlock *head = nullptr;
        MakeMiniBlocksForBlock(gc, meta, count, head);
        AttachMiniBatch(gc, meta, head, count);
        UBS_VLOG_INFO("[IOBUF_POOL] [expand] mini pool: block %u re-registered (%s), %u minis", meta.blockIndex,
                      gc.maintainer_.miniExpandBySync.load(std::memory_order_relaxed) ? "sync" : "async", count);
        return UBS_OK;
    }

    UBS_VLOG_DEBUG("[IOBUF_POOL] expand mini: free_va stack empty, falling back to high water");
    return ExpandMiniFromHighWater(gc);
}

Result Maintainer::DoExpandDirect(FixedGlobalCache &gc) noexcept
{
    /* RebuildBlock takes gc.mutex_ to serialize with direct allocation and free. */
    for (;;) {
        uint32_t idx;
        pthread_spin_lock(&gc.spinlock_aligned_);
        if (!gc.direct_.retiredVas.empty()) {
            idx = gc.direct_.retiredVas.back();
            gc.direct_.retiredVas.pop_back();
        } else {
            idx = UINT32_MAX;
        }
        pthread_spin_unlock(&gc.spinlock_aligned_);

        if (idx == UINT32_MAX) {
            break;
        }

        auto &meta = gc.blocks_[idx];
        auto result = ExpandOneBlock(gc, meta);
        if (result != UBS_OK) {
            UBS_VLOG_WARN("[IOBUF_POOL] expand direct: reuse of block %u failed, trying next candidate", idx);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(gc.mutex_);
            gc.direct_.ranges.RebuildBlock(meta);
        }
        pthread_spin_lock(&gc.spinlock_aligned_);
        gc.direct_.MarkPublishFullyFree(meta, FixedGlobalCache::NowMs());
        const uint32_t resident = gc.direct_.resident;
        const uint32_t usedBlocks = gc.direct_.usedBlocks;
        const uint64_t allocatedBytes = gc.direct_.allocatedBytes;
        pthread_spin_unlock(&gc.spinlock_aligned_);
        UBS_VLOG_INFO("[IOBUF_POOL] [expand] direct pool: block %u re-registered from retired VA (%s), %uKB, "
                      "resident=%u used=%u allocated=%luB",
                      meta.blockIndex, gc.maintainer_.directExpandBySync.load(std::memory_order_relaxed) ? "sync" :
                                                                                                         "async",
                      meta.sizeKb, resident, usedBlocks, static_cast<unsigned long>(allocatedBytes));
        return UBS_OK;
    }

    UBS_VLOG_DEBUG("[IOBUF_POOL] expand direct: free_va stack empty, falling back to high water");

    return ExpandDirectFromHighWater(gc);
}

/* Build the mini chain and store its tail in the head node. */
void Maintainer::MakeMiniBlocksForBlock(FixedGlobalCache &gc, BlockMeta &meta, uint32_t &count,
                                        FixedMiniBlock *&head) noexcept
{
    const uint64_t stride = SIZE_1K * gc.options_.mini_block_size_kb;

    count = gc.minis_per_block_;
    head = reinterpret_cast<FixedMiniBlock *>(meta.address);
    FixedMiniBlock *node = head;
    uintptr_t address = meta.address;
    for (uint32_t i = 1; i < count; ++i) {
        address += stride;
        auto *next = reinterpret_cast<FixedMiniBlock *>(address);
        node->next = next;
        node = next;
    }
    node->next = nullptr;
    head->tail = node;
}

void Maintainer::AttachMiniBatch(FixedGlobalCache &gc, BlockMeta &meta, FixedMiniBlock *head, uint32_t count) noexcept
{
    pthread_spin_lock(&gc.spinlock_aligned_);
    gc.mini_.AttachNewBlock(meta, head, count);
    gc.mini_.MarkPublishFullyFree(meta, FixedGlobalCache::NowMs());
    pthread_spin_unlock(&gc.spinlock_aligned_);
}

Result Maintainer::RequestExpandMini(FixedGlobalCache &gc, ExpandWait wait) noexcept
{
    /* Check and publish under the same mutex as Stop so a waiter cannot miss cancellation. */
    std::unique_lock<std::mutex> lock(mutex);
    if (!running.load()) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] RequestExpandMini failed: maintenance thread not running");
        return UBS_ERROR;
    }
    miniExpandPending = true;
    miniExpandBySync.store(wait == ExpandWait::Sync, std::memory_order_relaxed);
    lock.unlock();
    UBS_VLOG_DEBUG("[IOBUF_POOL] expand mini requested (sync=%d)", wait == ExpandWait::Sync ? 1 : 0);
    cv.notify_one();

    if (wait == ExpandWait::Async) {
        return UBS_OK;
    }

    lock.lock();
    cv.wait(lock, [&]() { return !miniExpandPending; });
    if (lastMiniExpandResult != UBS_OK) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] RequestExpandMini wait finished with result=%d", lastMiniExpandResult);
    }
    return lastMiniExpandResult;
}

Result Maintainer::RequestExpandDirect(FixedGlobalCache &gc, ExpandWait wait) noexcept
{
    /* Publish under the same mutex as Stop, as in RequestExpandMini. */
    std::unique_lock<std::mutex> lock(mutex);
    if (!running.load()) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] RequestExpandDirect failed: maintenance thread not running");
        return UBS_ERROR;
    }
    directExpandPending = true;
    directExpandBySync.store(wait == ExpandWait::Sync, std::memory_order_relaxed);
    lock.unlock();
    UBS_VLOG_DEBUG("[IOBUF_POOL] expand direct requested (sync=%d)", wait == ExpandWait::Sync ? 1 : 0);
    cv.notify_one();

    if (wait == ExpandWait::Async) {
        return UBS_OK;
    }

    lock.lock();
    cv.wait(lock, [&]() { return !directExpandPending; });
    if (lastDirectExpandResult != UBS_OK) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] RequestExpandDirect wait finished with result=%d", lastDirectExpandResult);
    }
    return lastDirectExpandResult;
}

bool Maintainer::NeedAsyncExpand(FixedGlobalCache &gc) noexcept
{
    pthread_spin_lock(&gc.spinlock_aligned_);
    const uint32_t total = static_cast<uint32_t>(gc.mini_.totalMini);
    const uint32_t freeMinis = gc.mini_.freeMinis;
    pthread_spin_unlock(&gc.spinlock_aligned_);

    /* An empty pool must expand before evaluating the usage ratio. */
    if (UNLIKELY(total == 0)) {
        return true;
    }
    const float usageRatio = static_cast<float>(total - freeMinis) / static_cast<float>(total);
    return usageRatio >= gc.options_.async_expand_threshold;
}

/* Use allocated bytes over resident bytes to avoid treating partially used blocks as full. */
bool Maintainer::NeedDirectAsyncExpand(FixedGlobalCache &gc) noexcept
{
    pthread_spin_lock(&gc.spinlock_aligned_);
    const uint32_t resident = gc.direct_.resident;
    const uint64_t usedBytes = gc.direct_.allocatedBytes;
    /* Skip expansion when the remaining VA cannot fit a block and no retired slot is available. */
    const uint64_t blockBytes = static_cast<uint64_t>(gc.options_.block_size_mb) * SIZE_1M;
    const bool hasRoom = gc.space_.End() - gc.space_.HighWaterRef() >= blockBytes || !gc.direct_.retiredVas.empty();
    pthread_spin_unlock(&gc.spinlock_aligned_);

    if (!hasRoom || resident == 0) {
        return false;
    }
    const uint64_t totalBytes = static_cast<uint64_t>(resident) * gc.options_.block_size_mb * SIZE_1M;
    return static_cast<float>(usedBytes) / static_cast<float>(totalBytes) >= gc.options_.async_expand_threshold;
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

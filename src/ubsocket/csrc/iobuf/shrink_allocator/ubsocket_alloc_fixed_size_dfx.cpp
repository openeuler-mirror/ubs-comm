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

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"

#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string>

#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "iobuf/shrink_allocator/tc/ubsocket_alloc_fixed_size_tc.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

namespace {

constexpr uint32_t DFX_BUCKET_LINE_MAX = 64;

uint64_t DfxPercent(uint64_t part, uint64_t total) noexcept
{
    if (total == 0) {
        return 0;
    }
    return part * PERCENT_BASE / total;
}

uint64_t DfxTcHeldMinis(const std::vector<FixedDumpTcRow> &rows) noexcept
{
    uint64_t held = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        held += rows[i].unaligned + rows[i].alignedMinis;
    }
    return held;
}

} // namespace

/* 锁内采集定点快照: 池计数与桶直方图在双自旋锁下取, 线程缓存数据经注册表锁取,
 * options/计数器随快照一并拷贝, 渲染阶段不再回读池状态。 */
bool DfxDumper::CollectImpl(FixedGlobalCache &gc, FixedPoolDumpData &out) noexcept
{
    out = FixedPoolDumpData{};
    {
        std::lock_guard<std::mutex> dlock(gc.mutex_);
        if (UNLIKELY(!gc.IsInit())) {
            return false;
        }

        std::ostringstream optionsOss;
        optionsOss << gc.options_;
        out.optionsText = optionsOss.str();

        pthread_spin_lock(&gc.spinlock_unaligned_);
        pthread_spin_lock(&gc.spinlock_aligned_);
        out.nowMs = FixedGlobalCache::NowMs();

        const uint64_t blockBytes = static_cast<uint64_t>(gc.options_.block_size_mb) * SIZE_1M;
        out.blockBytes = blockBytes;
        out.expandThreshold = gc.options_.async_expand_threshold;
        out.asyncExpand = gc.options_.async_expand;
        out.directAsyncExpand = gc.direct_async_expand_enable_;
        out.shrinkMinFreeBlocks = gc.options_.shrink_min_free_blocks;
        out.shrinkFreeRatio = gc.options_.shrink_free_ratio;
        out.shrinkDecayMs = gc.options_.shrink_decay_ms;
        out.shrinkCooldownMs = gc.options_.shrink_cooldown_ms;

        out.vaStart = gc.space_.Start();
        out.vaEnd = gc.space_.End();
        out.highWater = gc.space_.HighWaterRef();
        out.slots = static_cast<uint32_t>(gc.blocks_.size());
        out.blocksCut = static_cast<uint32_t>((out.highWater - out.vaStart) / blockBytes);
        out.expandRoom = static_cast<uint32_t>((out.vaEnd - out.highWater) / blockBytes);

        out.miniResident = gc.mini_.resident;
        out.miniUsed = gc.mini_.usedBlocks;
        out.miniFreeVa = static_cast<uint32_t>(gc.mini_.retiredVas.size());
        out.miniMinResident = gc.mini_.minResident;
        out.miniTotalMinis = gc.mini_.totalMini;
        out.miniFreeMinis = gc.mini_.freeMinis;

        out.dirResident = gc.direct_.resident;
        out.dirUsed = gc.direct_.usedBlocks;
        out.dirFreeVa = static_cast<uint32_t>(gc.direct_.retiredVas.size());
        out.dirMinResident = gc.direct_.minResident;
        out.dirAllocatedBytes = gc.direct_.allocatedBytes;
        out.dirLiveChunks = static_cast<uint32_t>(gc.direct_.allocated.size());

        out.lastRetireMs = gc.maintainer_.lastRetireMs;

        out.bucketHisto.assign(gc.mini_.buckets.size(), 0);
        for (size_t fb = 1; fb < gc.mini_.buckets.size(); ++fb) {
            uint32_t count = 0;
            for (const BlockMeta *p = gc.mini_.buckets[fb]; p != nullptr; p = p->activeNext) {
                ++count;
            }
            out.bucketHisto[fb] = count;
        }

        for (const BlockMeta *p = gc.shrink_.candidateHead; p != nullptr; p = p->candNext) {
            if (p->isDirect) {
                out.candDirect++;
                if (out.candDirectOldestMs == 0 || p->fullFreeSinceMs < out.candDirectOldestMs) {
                    out.candDirectOldestMs = p->fullFreeSinceMs;
                }
            } else {
                out.candMini++;
                if (out.candMiniOldestMs == 0 || p->fullFreeSinceMs < out.candMiniOldestMs) {
                    out.candMiniOldestMs = p->fullFreeSinceMs;
                }
            }
        }

        out.tcBindTotal = gc.dfx_.tcBindTotal.load(std::memory_order_relaxed);
        out.expandMiniTotal = gc.dfx_.expandMiniTotal.load(std::memory_order_relaxed);
        out.expandMiniFail = gc.dfx_.expandMiniFail.load(std::memory_order_relaxed);
        out.expandDirectTotal = gc.dfx_.expandDirectTotal.load(std::memory_order_relaxed);
        out.expandDirectFail = gc.dfx_.expandDirectFail.load(std::memory_order_relaxed);
        out.shrinkMiniTotal = gc.dfx_.shrinkMiniTotal.load(std::memory_order_relaxed);
        out.shrinkMiniFail = gc.dfx_.shrinkMiniFail.load(std::memory_order_relaxed);
        out.shrinkDirectTotal = gc.dfx_.shrinkDirectTotal.load(std::memory_order_relaxed);
        out.shrinkDirectFail = gc.dfx_.shrinkDirectFail.load(std::memory_order_relaxed);

        pthread_spin_unlock(&gc.spinlock_aligned_);
        pthread_spin_unlock(&gc.spinlock_unaligned_);
    }

    /* 线程缓存数据在池锁外采集(注册表持锁)。每个池最多展示 10 行已退出线程, 超出的用省略行带过。 */
    constexpr size_t DFX_RETIRED_SHOW = 10;
    size_t retiredShown = 0;
    size_t retiredTotal = 0;
    out.tcs.clear();
    out.activeTcCount = 0;
    out.borrowedSum = 0;
    GetDfxTcRegistry().DfxForEach([&](const FixedDfxTcEntry &entry) {
        uint32_t unaligned = 0;
        uint32_t alignedMinis = 0;
        int64_t borrowed = 0;
        FixedGlobalCache *owner = nullptr;
        entry.tc->DfxFillSnapshot(unaligned, alignedMinis, borrowed, owner);
        if (owner != &gc) {
            return;
        }
        FixedDumpTcRow row;
        row.tid = entry.tid;
        row.active = true;
        row.unaligned = unaligned;
        row.alignedMinis = alignedMinis;
        row.borrowed = borrowed;
        out.tcs.push_back(row);
        out.borrowedSum += borrowed;
        out.activeTcCount++;
    });
    GetDfxTcRegistry().DfxForEachRetired([&](const FixedDfxRetiredTc &entry) {
        if (entry.owner != &gc) {
            return;
        }
        retiredTotal++;
        if (retiredShown >= DFX_RETIRED_SHOW) {
            return;
        }
        retiredShown++;
        FixedDumpTcRow row;
        row.tid = entry.tid;
        row.active = false;
        row.unaligned = entry.unaligned;
        row.alignedMinis = entry.alignedMinis;
        row.borrowed = entry.borrowed;
        out.tcs.push_back(row);
        out.borrowedSum += entry.borrowed;
    });
    out.retiredOverflow = (retiredTotal > DFX_RETIRED_SHOW) ? retiredTotal - DFX_RETIRED_SHOW : 0;

    out.inited = true;
    return true;
}

void DfxFormatShrinkWatermark(std::ostringstream &os, const char *kind, uint32_t resident, uint32_t used,
                              uint32_t minResident, uint32_t minFreeBlocks, uint32_t freeRatio) noexcept
{
    ShrinkPolicy policy;
    policy.minFreeBlocks = minFreeBlocks;
    policy.freeRatio = freeRatio;
    ShrinkPoolUsage usage;
    usage.resident = resident;
    usage.used = used;
    usage.minResident = minResident;
    const uint32_t freeBlocks = resident - used;
    const uint64_t waterline = ShrinkPlane::WaterlineThreshold(resident, minFreeBlocks, freeRatio);
    os << "[watermark] shrink(" << kind << "): free=" << freeBlocks << ", retire_one_needs_free>=" << (waterline + 1)
       << " (waterline=" << waterline << "=max(min_free=" << minFreeBlocks << "," << freeRatio
       << "%*(resident-1))), resident=" << resident << (resident > minResident ? " > " : " <= ")
       << "min_resident=" << minResident << ", allowed_now=" << (ShrinkPlane::WaterlineAllows(usage, policy) ? 1 : 0)
       << "\n";
}

/* 仅依赖快照渲染: 锁外执行, 不读池状态, 不受日志级别影响。 */
void DfxDumper::FormatImpl(const FixedPoolDumpData &data, std::ostream &ostreamRef) noexcept
{
    std::ostringstream os;
    const FixedPoolDumpData &snap = data;

    os << "[dfx] ================= iobuf pool dfx dump BEGIN =================\n";
    os << "[options] " << data.optionsText << "\n";
    os << "[va] pool=[0x" << std::hex << snap.vaStart << ", 0x" << snap.vaEnd << ")" << std::dec
       << " slots=" << snap.slots << " blocks_cut=" << snap.blocksCut << " free_va(mini=" << snap.miniFreeVa
       << ", direct=" << snap.dirFreeVa << ") expand_room_blocks=" << snap.expandRoom << "\n";
    os << "[gc] mini: resident=" << snap.miniResident << " used=" << snap.miniUsed
       << " free=" << snap.miniResident - snap.miniUsed << " min_resident=" << snap.miniMinResident
       << " | minis: total=" << snap.miniTotalMinis << " free=" << snap.miniFreeMinis
       << " outstanding=" << snap.miniTotalMinis - snap.miniFreeMinis << "\n";
    os << "[gc] mini buckets(fb=free batches):";
    uint32_t printed = 0;
    for (size_t fb = 1; fb < snap.bucketHisto.size() && printed < DFX_BUCKET_LINE_MAX; ++fb) {
        if (snap.bucketHisto[fb] == 0) {
            continue;
        }
        os << " fb" << fb << "=" << snap.bucketHisto[fb];
        ++printed;
    }
    if (printed == 0) {
        os << " empty";
    }
    os << "\n";
    os << "[gc] direct: resident=" << snap.dirResident << " used=" << snap.dirUsed
       << " free=" << snap.dirResident - snap.dirUsed << " min_resident=" << snap.dirMinResident
       << " allocated=" << (snap.dirAllocatedBytes >> 20) << "MB live_chunks=" << snap.dirLiveChunks << "\n";
    const uint64_t tcHeld = DfxTcHeldMinis(data.tcs);
    const int wTid = 10;
    const int wActive = 8;
    const int wNum = 11;
    os << "[tc] " << std::left << std::setw(wTid) << "tid" << std::setw(wActive) << "active" << std::right
       << std::setw(wNum) << "unaligned" << std::setw(wNum) << "aligned" << std::setw(wNum) << "held" << std::setw(wNum)
       << "borrowed" << std::setw(wNum) << "unreturned"
       << "\n";
    os << "[tc] " << std::string(static_cast<size_t>(wTid) + static_cast<size_t>(wActive), '-')
       << std::string(static_cast<size_t>(wNum) * 5, '-') << "\n";
    uint64_t sumUnaligned = 0;
    uint64_t sumAligned = 0;
    for (size_t i = 0; i < data.tcs.size(); ++i) {
        const uint64_t held = static_cast<uint64_t>(data.tcs[i].unaligned) + data.tcs[i].alignedMinis;
        const int64_t unreturned = (data.tcs[i].borrowed >= static_cast<int64_t>(held)) ? data.tcs[i].borrowed - held :
                                                                                          0;
        os << "[tc] " << std::left << std::setw(wTid) << data.tcs[i].tid << std::setw(wActive)
           << (data.tcs[i].active ? "true" : "false") << std::right;
        if (data.tcs[i].active) {
            os << std::setw(wNum) << data.tcs[i].unaligned << std::setw(wNum) << data.tcs[i].alignedMinis
               << std::setw(wNum) << held << std::setw(wNum) << data.tcs[i].borrowed;
            sumUnaligned += data.tcs[i].unaligned;
            sumAligned += data.tcs[i].alignedMinis;
        } else {
            os << std::setw(wNum) << "-" << std::setw(wNum) << "-" << std::setw(wNum) << "-" << std::setw(wNum)
               << data.tcs[i].borrowed;
        }
        os << std::setw(wNum) << unreturned << "\n";
    }
    if (data.retiredOverflow > 0) {
        os << "[tc] ... (" << data.retiredOverflow << " more retired tids)\n";
    }
    const int64_t totalUnreturned =
        (data.borrowedSum > static_cast<int64_t>(tcHeld)) ? data.borrowedSum - static_cast<int64_t>(tcHeld) : 0;
    os << "[tc] " << std::left << std::setw(wTid) << "total" << std::string(static_cast<size_t>(wActive), ' ')
       << std::right << std::setw(wNum) << sumUnaligned << std::setw(wNum) << sumAligned << std::setw(wNum) << tcHeld
       << std::setw(wNum) << data.borrowedSum << std::setw(wNum) << totalUnreturned
       << " (active_tc=" << data.activeTcCount << " total_tc=" << data.tcBindTotal << ")"
       << "\n";
    os << "[expand] mini: total=" << data.expandMiniTotal << " fail=" << data.expandMiniFail
       << " | direct: total=" << data.expandDirectTotal << " fail=" << data.expandDirectFail << "\n";
    os << "[shrink] mini: total=" << data.shrinkMiniTotal << " fail=" << data.shrinkMiniFail
       << " | direct: total=" << data.shrinkDirectTotal << " fail=" << data.shrinkDirectFail << "\n";
    const uint64_t miniUsage = DfxPercent(snap.miniTotalMinis - snap.miniFreeMinis, snap.miniTotalMinis);
    const uint64_t dirTotalBytes = static_cast<uint64_t>(snap.dirResident) * snap.blockBytes;
    const uint64_t dirUsage = DfxPercent(snap.dirAllocatedBytes, dirTotalBytes);
    char threshold[32];
    (void)std::snprintf(threshold, sizeof(threshold), "%.2f", data.expandThreshold * PERCENT_BASE);
    os << "[watermark] expand(mini): usage=" << miniUsage << "% (threshold=" << threshold
       << "%, async=" << (data.asyncExpand ? 1 : 0) << ") | expand(direct): usage=" << dirUsage
       << "% (threshold=" << threshold << "%, async=" << (data.directAsyncExpand ? 1 : 0) << ")\n";
    DfxFormatShrinkWatermark(os, "mini", snap.miniResident, snap.miniUsed, snap.miniMinResident,
                             data.shrinkMinFreeBlocks, data.shrinkFreeRatio);
    DfxFormatShrinkWatermark(os, "direct", snap.dirResident, snap.dirUsed, snap.dirMinResident,
                             data.shrinkMinFreeBlocks, data.shrinkFreeRatio);
    os << "[shrink] candidates: mini=" << snap.candMini
       << " oldest_age=" << (snap.candMiniOldestMs != 0 ? snap.nowMs - snap.candMiniOldestMs : 0)
       << "ms (decay=" << data.shrinkDecayMs << "ms) | direct=" << snap.candDirect
       << " oldest_age=" << (snap.candDirectOldestMs != 0 ? snap.nowMs - snap.candDirectOldestMs : 0) << "ms\n";
    uint64_t cooldownLeft = 0;
    if (snap.lastRetireMs != 0 && snap.nowMs > snap.lastRetireMs &&
        snap.nowMs - snap.lastRetireMs < data.shrinkCooldownMs) {
        cooldownLeft = data.shrinkCooldownMs - (snap.nowMs - snap.lastRetireMs);
    }
    os << "[shrink] since_last_retire=";
    if (snap.lastRetireMs == 0) {
        os << "never";
    } else {
        os << (snap.nowMs - snap.lastRetireMs) << "ms";
    }
    os << ", cooldown_left=" << cooldownLeft << "ms\n";
    os << "[dfx] ================= iobuf pool dfx dump END =================\n";

    ostreamRef << os.str();
}

/* 采集+渲染+按行边界分段走日志输出, 每段带 [i/N] 标记。 */
void DfxDumper::DumpLog(FixedGlobalCache &gc) noexcept
{
    if (Logger::Instance().GetLogLevel() > LEVEL_INFO) {
        return;
    }
    FixedPoolDumpData data;
    if (!CollectImpl(gc, data)) {
        UBS_VLOG_INFO("[IOBUF_POOL] [dfx dump] pool not initialized");
        return;
    }

    std::ostringstream os;
    FormatImpl(data, os);

    const std::string text = os.str();
    const size_t SEG_MAX = 4096;
    const size_t total = text.size();
    if (total == 0) {
        return;
    }
    std::vector<size_t> segEnds;
    for (size_t segPos = 0; segPos < total;) {
        size_t end = std::min(segPos + SEG_MAX, total);
        if (end < total) {
            const size_t nl = text.rfind('\n', end);
            if (nl != std::string::npos && nl > segPos) {
                end = nl + 1;
            }
        }
        segEnds.push_back(end);
        segPos = end;
    }
    size_t segBegin = 0;
    for (size_t i = 0; i < segEnds.size(); ++i) {
        UBS_LOG_STREAM_RAW(LEVEL_INFO, "[" << (i + 1) << "/" << segEnds.size() << "]\n"
                                           << text.substr(segBegin, segEnds[i] - segBegin));
        segBegin = segEnds[i];
    }
}

/* 采集/渲染的公开入口: FixedAllocator 三接口转发至此, 亦可供池外(CLI/巡检/UT)直取。 */
bool DfxCollectDumpData(FixedGlobalCache &gc, FixedPoolDumpData &out) noexcept
{
    return DfxDumper::CollectImpl(gc, out);
}

void DfxFormatDumpData(const FixedPoolDumpData &data, std::ostream &os) noexcept
{
    DfxDumper::FormatImpl(data, os);
}

void FixedGlobalCache::DfxDumpToLog() noexcept
{
    DfxDumper::DumpLog(*this);
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

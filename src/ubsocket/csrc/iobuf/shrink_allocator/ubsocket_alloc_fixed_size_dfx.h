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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DFX_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DFX_H

#include <sys/syscall.h>
#include <unistd.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

#include "common/ubsocket_common_includes.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

class FixedThreadCache2;
class FixedGlobalCache;

struct FixedDumpTcRow {
    long tid = 0;
    bool active = true;
    uint32_t unaligned = 0;
    uint32_t alignedMinis = 0;
    int64_t borrowed = 0;
};

/* 池状态的一次定点快照。采集时把渲染 dump 文本所需的全部字段拷贝进来,
 * 拿到快照后池再怎么变化都不影响这份拷贝; 渲染只读本结构, 不回读池。 */
struct FixedPoolDumpData {
    bool inited = false;
    std::string optionsText; /* [options] 行原文 */

    /* [va] */
    uintptr_t vaStart = 0;
    uintptr_t vaEnd = 0;
    uintptr_t highWater = 0;
    uint32_t slots = 0;
    uint32_t blocksCut = 0;
    uint32_t expandRoom = 0;

    /* [gc] mini */
    uint32_t miniResident = 0;
    uint32_t miniUsed = 0;
    uint32_t miniFreeVa = 0;
    uint32_t miniMinResident = 0;
    uint64_t miniTotalMinis = 0;
    uint64_t miniFreeMinis = 0;
    std::vector<uint32_t> bucketHisto;

    /* [gc] direct */
    uint32_t dirResident = 0;
    uint32_t dirUsed = 0;
    uint32_t dirFreeVa = 0;
    uint32_t dirMinResident = 0;
    uint64_t dirAllocatedBytes = 0;
    uint32_t dirLiveChunks = 0;

    /* [tc] 表 + 汇总 */
    std::vector<FixedDumpTcRow> tcs;
    size_t activeTcCount = 0;
    size_t retiredOverflow = 0;
    int64_t borrowedSum = 0;

    /* [expand]/[shrink] 计数器(采集时的一次定点读) */
    uint64_t tcBindTotal = 0;
    uint64_t expandMiniTotal = 0;
    uint64_t expandMiniFail = 0;
    uint64_t expandDirectTotal = 0;
    uint64_t expandDirectFail = 0;
    uint64_t shrinkMiniTotal = 0;
    uint64_t shrinkMiniFail = 0;
    uint64_t shrinkDirectTotal = 0;
    uint64_t shrinkDirectFail = 0;

    /* [watermark]/[shrink] 渲染所需的 options 定点值 */
    uint64_t blockBytes = 0;
    float expandThreshold = 0.0f;
    bool asyncExpand = false;
    bool directAsyncExpand = false;
    uint32_t shrinkMinFreeBlocks = 0;
    uint32_t shrinkFreeRatio = 0;
    uint32_t shrinkDecayMs = 0;
    uint32_t shrinkCooldownMs = 0;

    /* [shrink] 候选链/节流 */
    uint32_t candMini = 0;
    uint32_t candDirect = 0;
    uint64_t candMiniOldestMs = 0;
    uint64_t candDirectOldestMs = 0;
    uint64_t lastRetireMs = 0;
    uint64_t nowMs = 0;
};

/* 采集一份池状态快照。池未初始化时返回 false 且 out.inited 保持 false。 */
bool DfxCollectDumpData(FixedGlobalCache &gc, FixedPoolDumpData &out) noexcept;

/* 把快照渲染为文本。纯读入参, 不触碰池状态, 不受日志级别影响。 */
void DfxFormatDumpData(const FixedPoolDumpData &data, std::ostream &os) noexcept;

/* DFX 实现体: GC 的 friend。CollectImpl 采集, FormatImpl 渲染,
 * DumpLog = 采集+渲染+分段日志输出。 */
struct DfxDumper {
    static bool CollectImpl(FixedGlobalCache &gc, FixedPoolDumpData &out) noexcept;
    static void FormatImpl(const FixedPoolDumpData &data, std::ostream &os) noexcept;
    static void DumpLog(FixedGlobalCache &gc) noexcept;
};

struct alignas(CACHE_LINE_ALIGNMENT) FixedDfxCounters {
    std::atomic<uint64_t> tcBindTotal{0};
    std::atomic<uint64_t> expandMiniTotal{0};
    std::atomic<uint64_t> expandMiniFail{0};
    std::atomic<uint64_t> expandDirectTotal{0};
    std::atomic<uint64_t> expandDirectFail{0};
    std::atomic<uint64_t> shrinkMiniTotal{0};
    std::atomic<uint64_t> shrinkMiniFail{0};
    std::atomic<uint64_t> shrinkDirectTotal{0};
    std::atomic<uint64_t> shrinkDirectFail{0};

    void DfxNoteExpandMini(Result result) noexcept
    {
        expandMiniTotal.fetch_add(1, std::memory_order_relaxed);
        if (result != UBS_OK) {
            expandMiniFail.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void DfxNoteExpandDirect(Result result) noexcept
    {
        expandDirectTotal.fetch_add(1, std::memory_order_relaxed);
        if (result != UBS_OK) {
            expandDirectFail.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void DfxNoteShrinkRetired(bool isDirect) noexcept
    {
        if (isDirect) {
            shrinkDirectTotal.fetch_add(1, std::memory_order_relaxed);
        } else {
            shrinkMiniTotal.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void DfxNoteShrinkFail(bool isDirect) noexcept
    {
        if (isDirect) {
            shrinkDirectFail.fetch_add(1, std::memory_order_relaxed);
        } else {
            shrinkMiniFail.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void DfxReset() noexcept
    {
        tcBindTotal.store(0, std::memory_order_relaxed);
        expandMiniTotal.store(0, std::memory_order_relaxed);
        expandMiniFail.store(0, std::memory_order_relaxed);
        expandDirectTotal.store(0, std::memory_order_relaxed);
        expandDirectFail.store(0, std::memory_order_relaxed);
        shrinkMiniTotal.store(0, std::memory_order_relaxed);
        shrinkMiniFail.store(0, std::memory_order_relaxed);
        shrinkDirectTotal.store(0, std::memory_order_relaxed);
        shrinkDirectFail.store(0, std::memory_order_relaxed);
    }
};

struct FixedDfxTcEntry {
    long tid = 0;
    FixedThreadCache2 *tc = nullptr;
};

class FixedGlobalCache;

/* 已退出线程的最终快照: 仅记录退出时仍持有未归还 mini 的线程。 */
struct FixedDfxRetiredTc {
    long tid = 0;
    FixedGlobalCache *owner = nullptr;
    uint32_t unaligned = 0;
    uint32_t alignedMinis = 0;
    int64_t borrowed = 0;
};

class FixedDfxTcRegistry {
public:
    void DfxBind(FixedThreadCache2 *tc) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].tc == tc) {
                return;
            }
        }
        entries_.push_back(FixedDfxTcEntry{static_cast<long>(syscall(SYS_gettid)), tc});
    }

    void DfxUnbind(FixedThreadCache2 *tc) noexcept;

    /* 遍历已退出线程的快照; 调用方按 gc 过滤、自行限制行数。 */
    template <class Visitor>
    void DfxForEachRetired(Visitor visitor) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < retired_.size(); ++i) {
            visitor(retired_[i]);
        }
    }

    template <class Visitor>
    void DfxForEach(Visitor visitor) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < entries_.size(); ++i) {
            visitor(entries_[i]);
        }
    }

private:
    /* 已退出线程快照的存储上限(FIFO 淘汰); dump 侧每个池最多展示 DFX_RETIRED_SHOW 行。 */
    static constexpr size_t DFX_RETIRED_MAX = 256;

    std::mutex mutex_;
    std::vector<FixedDfxTcEntry> entries_;
    std::vector<FixedDfxRetiredTc> retired_;
};

inline FixedDfxTcRegistry &GetDfxTcRegistry() noexcept
{
    static FixedDfxTcRegistry *registry = new FixedDfxTcRegistry();
    return *registry;
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_DFX_H

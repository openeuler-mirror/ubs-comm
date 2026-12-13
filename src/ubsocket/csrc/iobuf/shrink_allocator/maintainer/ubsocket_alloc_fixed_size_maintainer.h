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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MAINTAINER_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MAINTAINER_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "common/ubsocket_common_includes.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

class FixedGlobalCache;

/* Serializes expansion and checks retirement candidates. The mutex guards non-atomic request state. */
class Maintainer {
public:
    std::thread thread;
    std::atomic<bool> running{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool miniExpandPending = false;
    bool directExpandPending = false;
    /* Log provenance only: set by the last request that raised the pending flag, read by the worker when
     * printing. Concurrent requests collapse into one execution, so the tag reflects the last requester. */
    std::atomic<bool> miniExpandBySync{false};
    std::atomic<bool> directExpandBySync{false};
    Result lastMiniExpandResult = UBS_OK;
    Result lastDirectExpandResult = UBS_OK;
    uint64_t lastRetireMs = 0;

    void Reset() noexcept
    {
        running.store(false, std::memory_order_relaxed);
        miniExpandPending = false;
        directExpandPending = false;
        miniExpandBySync.store(false, std::memory_order_relaxed);
        directExpandBySync.store(false, std::memory_order_relaxed);
        lastMiniExpandResult = UBS_OK;
        lastDirectExpandResult = UBS_OK;
        lastRetireMs = 0;
    }

    void Start(FixedGlobalCache &gc) noexcept;
    void Stop(FixedGlobalCache &gc) noexcept;
    void Run(FixedGlobalCache &gc) noexcept;
    void TryRetire(FixedGlobalCache &gc, uint64_t nowMs) noexcept;
    void FinishRetire(FixedGlobalCache &gc, BlockMeta *meta, uint64_t nowMs) noexcept;
    void ShrinkAll(FixedGlobalCache &gc) noexcept;

    Result RequestExpandMini(FixedGlobalCache &gc, ExpandWait wait) noexcept;
    Result RequestExpandDirect(FixedGlobalCache &gc, ExpandWait wait) noexcept;
    Result DoExpandMini(FixedGlobalCache &gc) noexcept;
    Result DoExpandDirect(FixedGlobalCache &gc) noexcept;
    Result ExpandMiniFromHighWater(FixedGlobalCache &gc) noexcept;
    Result ExpandDirectFromHighWater(FixedGlobalCache &gc) noexcept;
    Result ExpandDirectFromHighWaterLocked(FixedGlobalCache &gc) noexcept;
    Result ExpandOneBlock(FixedGlobalCache &gc, BlockMeta &meta) noexcept;
    bool NeedAsyncExpand(FixedGlobalCache &gc) noexcept;
    bool NeedDirectAsyncExpand(FixedGlobalCache &gc) noexcept;
    void MakeMiniBlocksForBlock(FixedGlobalCache &gc, BlockMeta &meta, uint32_t &count, FixedMiniBlock *&head) noexcept;
    void AttachMiniBatch(FixedGlobalCache &gc, BlockMeta &meta, FixedMiniBlock *head, uint32_t count) noexcept;
    Result ExpandDirectBlock(FixedGlobalCache &gc, BlockMeta *&meta) noexcept;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_MAINTAINER_H

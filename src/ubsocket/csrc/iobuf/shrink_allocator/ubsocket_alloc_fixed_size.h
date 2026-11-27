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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_H

#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

class FixedGlobalCache;
class FixedThreadCache2;
class FixedAllocator {
public:
    FixedAllocator() noexcept = default;
    ~FixedAllocator() noexcept;

    Result Init(FixedAllocatorOptions &options) noexcept;

    void UnInit() noexcept;

    bool Allocate(uintptr_t &address) noexcept;

    void Free(uintptr_t address) noexcept;

    bool BatchAllocate(uint16_t batchSize, uintptr_t *&addresses) noexcept;

    void BatchFree(uint16_t batchSize, uintptr_t *addresses) noexcept;

    /* Return a linked batch for the zero-copy path. */
    bool BatchAllocateWithLinkList(uint16_t batchSize, FixedLinkedBlock *&blocks) noexcept;

    /* Check whether the entire range lies within the pool's reserved VA. */
    bool InRange(uintptr_t address, uint64_t size) noexcept;

    uintptr_t MiniBlockHead(uintptr_t address) const noexcept;

    bool BatchInRange(uint16_t batchSize, uintptr_t *addresses, uint64_t *size) noexcept;

    /* Allocate a contiguous range from the direct pool, aligned to 4 KiB. */
    bool DirectAllocate(uint32_t size, uintptr_t &address) noexcept;

    void DirectFree(uintptr_t address) noexcept;

    FixedAllocatorStats GetStats() noexcept;

    /* DFX 三接口: 取快照结构 / 结构渲染为文本 / 快照+渲染+日志输出。
     * UnInit 前会自动经 DfxDumpToLog 输出最终快照。 */
    bool DfxCollectDumpData(FixedPoolDumpData &out) noexcept;

    void DfxFormatDumpData(const FixedPoolDumpData &data, std::ostream &os) noexcept;

    void DfxDumpToLog() noexcept;

private:
    void UnInitInner() noexcept;
    FixedThreadCache2 &GetTC() noexcept;
    bool EnsureInited() const noexcept;

    static uint32_t AlignUp4K(uint32_t size) noexcept;

private:
    Ref<FixedGlobalCache> gc_{nullptr};
    uint64_t mini_block_head_mask_ = 0;
    std::mutex mutex_;
};

ALWAYS_INLINE bool FixedAllocator::EnsureInited() const noexcept
{
    if (LIKELY(gc_ != nullptr)) {
        return true;
    }
    UBS_VLOG_ERR("[IOBUF_POOL] Not initialized");
    return false;
}

ALWAYS_INLINE bool FixedAllocator::InRange(uintptr_t address, uint64_t size) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    if (UNLIKELY(address == 0 || size == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] InRange rejected: address=0x%lx size=%llu", address,
                       static_cast<unsigned long long>(size));
        return false;
    }

    return gc_->InRange(address, size);
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_FIXED_H

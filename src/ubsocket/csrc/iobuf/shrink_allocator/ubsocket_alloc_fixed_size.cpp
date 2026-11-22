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
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/shrink_allocator/gc/ubsocket_alloc_fixed_size_gc.h"
#include "iobuf/shrink_allocator/tc/ubsocket_alloc_fixed_size_tc.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"

#include <sstream>

namespace ock {
namespace ubs {
namespace shrink_allocator {
FixedAllocator::~FixedAllocator() noexcept
{
    UnInit();
}

Result FixedAllocator::Init(FixedAllocatorOptions &options) noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (gc_ != nullptr) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Already initialized");
        return UBS_OK;
    }

    auto tmp_gc = new (std::nothrow) FixedGlobalCache();
    if (tmp_gc == nullptr) {
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to create global cache object, probably out of memory");
        return UBS_MALLOC_FAILED;
    }

    auto result = tmp_gc->Init(options);
    if (result != UBS_OK) {
        delete tmp_gc;
        UBS_VLOG_ERR("[IOBUF_POOL] Failed to create fixed size allocator, result=%d", result);
        return result;
    }

    gc_ = tmp_gc;
    mini_block_head_mask_ = ~(options.mini_block_size_kb * SIZE_1K - 1UL);
    std::ostringstream optsOss;
    optsOss << options;
    UBS_VLOG_INFO("[IOBUF_POOL] iobuf pool initialized: %s", optsOss.str().c_str());
    return UBS_OK;
}

void FixedAllocator::UnInit() noexcept
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (gc_ == nullptr) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Not initialized");
        return;
    }

    gc_->DfxDumpToLog();
    UnInitInner();
    UBS_VLOG_INFO("[IOBUF_POOL] iobuf pool uninitialized");
}

void FixedAllocator::UnInitInner() noexcept
{
    auto &tc_ = GetTC();
    tc_.UnInit();

    if (gc_ != nullptr) {
        gc_->UnInit();
        gc_ = nullptr;
    }
}

bool FixedAllocator::Allocate(uintptr_t &address) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    return GetTC().Allocate(address);
}

void FixedAllocator::Free(uintptr_t address) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return;
    }

    if (UNLIKELY(address == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Free rejected: address is 0");
        return;
    }

    GetTC().Free(address);
}

bool FixedAllocator::BatchAllocate(uint16_t batchSize, uintptr_t *&addresses) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    if (UNLIKELY(batchSize == 0 || addresses == nullptr)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] BatchAllocate rejected: batchSize=%u addresses=%p", batchSize,
                       static_cast<void *>(addresses));
        return false;
    }

    return GetTC().BatchAllocate(batchSize, addresses);
}

void FixedAllocator::BatchFree(uint16_t batchSize, uintptr_t *addresses) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return;
    }

    if (UNLIKELY(batchSize == 0 || addresses == nullptr)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] BatchFree rejected: batchSize=%u addresses=%p", batchSize,
                       static_cast<void *>(addresses));
        return;
    }

    auto &tc = GetTC();
    for (uint16_t i = 0; i < batchSize; ++i) {
        tc.Free(addresses[i]);
    }
}

bool FixedAllocator::BatchAllocateWithLinkList(uint16_t batchSize, FixedLinkedBlock *&blocks) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    FixedMiniBlock *head_block = 0;
    if (UNLIKELY(!GetTC().BatchAllocate(batchSize, head_block))) {
        return false;
    }
    blocks = reinterpret_cast<FixedLinkedBlock *>(head_block);
    return true;
}

bool FixedAllocator::InRange(uintptr_t address, uint64_t size) noexcept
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

bool FixedAllocator::BatchInRange(uint16_t batchSize, uintptr_t *addresses, uint64_t *size) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    if (UNLIKELY(batchSize == 0 || addresses == nullptr || size == nullptr)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] BatchInRange rejected: batchSize=%u addresses=%p size=%p", batchSize,
                       static_cast<void *>(addresses), static_cast<void *>(size));
        return false;
    }

    return gc_->BatchInRange(batchSize, addresses, size);
}

bool FixedAllocator::DirectAllocate(uint32_t size, uintptr_t &address) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return false;
    }

    if (UNLIKELY(size == 0)) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] DirectAllocate rejected: size is 0");
        return false;
    }

    auto aligned_size = AlignUp4K(size);
    return gc_->DirectAllocate(aligned_size, address);
}

void FixedAllocator::DirectFree(uintptr_t address) noexcept
{
    if (UNLIKELY(!EnsureInited())) {
        return;
    }

    gc_->DirectFree(address);
}

bool FixedAllocator::EnsureInited() const noexcept
{
    if (LIKELY(gc_ != nullptr)) {
        return true;
    }
    UBS_VLOG_ERR("[IOBUF_POOL] Not initialized");
    return false;
}

FixedThreadCache2 &FixedAllocator::GetTC() noexcept
{
    /* Rebind the thread-local cache in case the pool has been reinitialized. */
    static thread_local FixedThreadCache2 tc;
    tc.Rebind(gc_.Get());
    return tc;
}

uint32_t FixedAllocator::AlignUp4K(uint32_t size) noexcept
{
    constexpr uint64_t ALIGN_4K_MASK = ~(SIZE_4K - 1UL);
    /* Round up in 64 bits so overflow cannot turn a large request into a small one. */
    const uint64_t aligned = (static_cast<uint64_t>(size) + SIZE_4K - 1UL) & ALIGN_4K_MASK;
    if (UNLIKELY(aligned > UINT32_MAX)) {
        return 0;
    }
    return static_cast<uint32_t>(aligned);
}

uintptr_t FixedAllocator::MiniBlockHead(uintptr_t address) const noexcept
{
    return address & mini_block_head_mask_;
}

FixedAllocatorStats FixedAllocator::GetStats() noexcept
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    return lock.owns_lock() && gc_ != nullptr ? gc_->GetStats() : FixedAllocatorStats{};
}

bool FixedAllocator::DfxCollectDumpData(FixedPoolDumpData &out) noexcept
{
    if (UNLIKELY(gc_ == nullptr)) {
        return false;
    }
    return shrink_allocator::DfxCollectDumpData(*gc_.Get(), out);
}

void FixedAllocator::DfxFormatDumpData(const FixedPoolDumpData &data, std::ostream &os) noexcept
{
    shrink_allocator::DfxFormatDumpData(data, os);
}

void FixedAllocator::DfxDumpToLog() noexcept
{
    if (UNLIKELY(gc_ == nullptr)) {
        UBS_VLOG_INFO("[IOBUF_POOL] [dfx dump] pool not initialized");
        return;
    }
    gc_->DfxDumpToLog();
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

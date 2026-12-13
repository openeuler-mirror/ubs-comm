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

#ifndef UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_HASH_H
#define UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_HASH_H

#include "ubsocket_alloc_static_fixed_size_types.h"

namespace ock {
namespace ubs {
namespace allocator {

class StaticHashAllocator {
public:
    StaticHashAllocator() noexcept = default;
    ~StaticHashAllocator() = default;

    Result Init(const StaticFixedAllocOptions &options) noexcept;
    void UnInit() noexcept;

    uintptr_t BaseAddress() const noexcept;
    uint32_t FreeBlockCount() const noexcept;
    uint32_t TotalBlockCount() const noexcept;

    bool Allocate(uint32_t &index, void *&address) noexcept;
    void Free(uint32_t index) noexcept;
    void *GetAddressByIndex(uint32_t index) const noexcept;

private:
    void UnInitInner() noexcept;

    Result VerifyOptions(const StaticFixedAllocOptions &options) noexcept;

    Result InitBuckets() noexcept;
    void UnInitBuckets() noexcept;

    Result MakeBuckets(const StaticFixedAllocOptions &options) noexcept;

private:
    std::atomic<uint32_t> free_blocks_{0}; /* free count of block in total */
    uint32_t block_count_ = 0;             /* total block count */
    uint32_t block_size_bytes_ = 0;        /* block size in bytes */
    uintptr_t start_address_ = 0;          /* start address */
    /* every bucket owns one cache line (64 bytes) to keep the per-bucket locks independent */
    StaticHashBucket buckets_[STATIC_HASH_BUCKET_COUNT]; /* bucket to avoid lock contention */
};

ALWAYS_INLINE uintptr_t StaticHashAllocator::BaseAddress() const noexcept
{
    return start_address_;
}

ALWAYS_INLINE uint32_t StaticHashAllocator::FreeBlockCount() const noexcept
{
    return free_blocks_.load(std::memory_order_relaxed);
}

ALWAYS_INLINE uint32_t StaticHashAllocator::TotalBlockCount() const noexcept
{
    return block_count_;
}

ALWAYS_INLINE void *StaticHashAllocator::GetAddressByIndex(uint32_t index) const noexcept
{
    /* step1: check if index > block_count_ */
    if (UNLIKELY(index >= block_count_ || start_address_ == 0 || block_size_bytes_ == 0)) {
        return nullptr;
    }

    /* step2: calc address based on start_address_ and block_size_bytes_ */
    return reinterpret_cast<void *>(start_address_ + static_cast<uintptr_t>(index) * block_size_bytes_);
}

} // namespace allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_HASH_H

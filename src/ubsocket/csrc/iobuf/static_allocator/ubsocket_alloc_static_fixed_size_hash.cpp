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
#include "ubsocket_alloc_static_fixed_size_hash.h"

#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace ock {
namespace ubs {
namespace allocator {

Result StaticHashAllocator::Init(const StaticFixedAllocOptions &options) noexcept
{
    /* step1: check if start_address_ is not 0, which already inited */
    if (start_address_ != 0) {
        UBS_VLOG_DEBUG("Static hash allocator already initialized");
        return UBS_OK;
    }

    /* step2: do verify options */
    auto result = VerifyOptions(options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to verify options of static hash allocator, result(%d)", result);
        return result;
    }

    /* step3: init buckets */
    result = InitBuckets();
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to init buckets of static hash allocator, result(%d)", result);
        return result;
    }

    /* step4: make buckets */
    result = MakeBuckets(options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to make buckets of static hash allocator, result(%d)", result);
        UnInitBuckets();
        return result;
    }

    /* step5: set member variables */
    block_count_ = options.mini_block_count;
    block_size_bytes_ = static_cast<uint32_t>(options.mini_block_size_kb) * SIZE_1K;
    free_blocks_.store(block_count_, std::memory_order_relaxed);
    start_address_ = options.gc_mem_start_address;

    UBS_VLOG_DEBUG("Static hash allocator initialized, start=0x%lx blocks=%u block_size=%u",
                   static_cast<unsigned long>(start_address_), block_count_, block_size_bytes_);
    return UBS_OK;
}

void StaticHashAllocator::UnInit() noexcept
{
    if (start_address_ == 0) {
        UBS_VLOG_DEBUG("Static hash allocator is not initialized");
        return;
    }

    UnInitInner();
}

void StaticHashAllocator::UnInitInner() noexcept
{
    /* release the cached chains of every bucket and destroy the per-bucket spin locks */
    UnInitBuckets();

    free_blocks_.store(0, std::memory_order_relaxed);
    block_count_ = 0;
    block_size_bytes_ = 0;
    start_address_ = 0;
}

bool StaticHashAllocator::Allocate(uint32_t &index, void *&address) noexcept
{
    /* step1: get id and store into thread local */
    static thread_local uint32_t TID = static_cast<uint32_t>(syscall(SYS_gettid));

    /* step2: check if free_blocks_ is zero or not */
    if (free_blocks_.load(std::memory_order_relaxed) == 0) {
        return false;
    }

    /* step3: loop get block into buckets with lock, start from TID%STATIC_HASH_BUCKET_COUNT */
    const uint16_t start = static_cast<uint16_t>(TID % STATIC_HASH_BUCKET_COUNT);
    StaticFixedMiniBlock *block = nullptr;
    for (uint16_t i = 0; i < STATIC_HASH_BUCKET_COUNT; ++i) {
        StaticHashBucket &bucket = buckets_[(start + i) % STATIC_HASH_BUCKET_COUNT];
        pthread_spin_lock(&bucket.lock);
        if (bucket.next != nullptr) {
            block = bucket.next;
            bucket.next = block->next;
            --bucket.count;
            pthread_spin_unlock(&bucket.lock);
            break;
        }
        pthread_spin_unlock(&bucket.lock);
    }

    if (UNLIKELY(block == nullptr)) {
        UBS_VLOG_ERR("Failed to allocate one block, all buckets are empty");
        return false;
    }
    free_blocks_.fetch_sub(1, std::memory_order_relaxed);

    /* step4: calc index and assign out param then return */
    index = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(block) - start_address_) / block_size_bytes_);
    address = block;
    return true;
}

void StaticHashAllocator::Free(uint32_t index) noexcept
{
    if (UNLIKELY(start_address_ == 0 || index >= block_count_)) {
        UBS_VLOG_ERR("Invalid index(%d) for free", index);
        return;
    }

    /* step1: calc address with index */
    const uintptr_t address = start_address_ + static_cast<uintptr_t>(index) * block_size_bytes_;

    /* step2: get bucket with address%STATIC_HASH_BUCKET_COUNT */
    StaticHashBucket &bucket = buckets_[address % STATIC_HASH_BUCKET_COUNT];

    /* step3: assign free_blocks_ and then add into bucket on the head */
    auto *block = reinterpret_cast<StaticFixedMiniBlock *>(address);
    pthread_spin_lock(&bucket.lock);
    block->next = bucket.next;
    bucket.next = block;
    ++bucket.count;
    pthread_spin_unlock(&bucket.lock);

    free_blocks_.fetch_add(1, std::memory_order_relaxed);
}

Result StaticHashAllocator::InitBuckets() noexcept
{
    /* step0: try init spin lock and next and count */
    uint16_t inited_bucket_count = 0;
    for (; inited_bucket_count < STATIC_HASH_BUCKET_COUNT; ++inited_bucket_count) {
        if (pthread_spin_init(&buckets_[inited_bucket_count].lock, PTHREAD_PROCESS_PRIVATE) != 0) {
            UBS_VLOG_ERR("Failed to init bucket spinlock, bucket(%d)", inited_bucket_count);
            break;
        }
        buckets_[inited_bucket_count].next = nullptr;
        buckets_[inited_bucket_count].count = 0;
    }

    /* step1: rollback if error happens */
    if (UNLIKELY(inited_bucket_count != STATIC_HASH_BUCKET_COUNT)) {
        /* roll back the spin locks already initialized */
        while (inited_bucket_count > 0) {
            --inited_bucket_count;
            pthread_spin_destroy(&buckets_[inited_bucket_count].lock);
        }
        return UBS_ERROR;
    }

    /* step2: return */
    return UBS_OK;
}

void StaticHashAllocator::UnInitBuckets() noexcept
{
    for (uint16_t i = 0; i < STATIC_HASH_BUCKET_COUNT; ++i) {
        pthread_spin_destroy(&buckets_[i].lock);
        buckets_[i].next = nullptr;
        buckets_[i].count = 0;
    }
}

Result StaticHashAllocator::VerifyOptions(const StaticFixedAllocOptions &options) noexcept
{
    /* step1: verify block size and block count */
    if (options.mini_block_size_kb == 0 || options.mini_block_count == 0) {
        UBS_VLOG_ERR("Invalid options, mini_block_size_kb(%d) mini_block_count(%d)", options.mini_block_size_kb,
                     options.mini_block_count);
        return UBS_INVALID_PARAM;
    }

    /* step2: verify the total size of the blocks matches the reserved pool size */
    const uint64_t block_size = SIZE_1K * static_cast<uint64_t>(options.mini_block_size_kb);
    const uint64_t calc_total_size = block_size * options.mini_block_count;
    const uint64_t options_size = SIZE_1M * static_cast<uint64_t>(options.gc_mem_size_mb);
    if (options_size == 0 || calc_total_size != options_size) {
        UBS_VLOG_ERR("Invalid options, reserved bytes(%lu) != blocks total bytes(%llu)",
                     static_cast<unsigned long>(options_size), static_cast<unsigned long long>(calc_total_size));
        return UBS_INVALID_PARAM;
    }

    /* step3: verify the start address of the reserved pool */
    if (options.gc_mem_start_address == 0) {
        UBS_VLOG_ERR("Invalid options, gc_mem_start_address is 0");
        return UBS_INVALID_PARAM;
    }

    return UBS_OK;
}

Result StaticHashAllocator::MakeBuckets(const StaticFixedAllocOptions &options) noexcept
{
    /* step1: get loop count */
    const uint32_t block_count = options.mini_block_count;
    const uint64_t block_size = SIZE_1K * static_cast<uint64_t>(options.mini_block_size_kb);

    /* step2: iter loop count and added into buckets without spin lock */
    /* the rule of adding to which bucket is address%STATIC_HASH_BUCKET_COUNT */
    for (uint32_t i = 0; i < block_count; ++i) {
        const uintptr_t address = options.gc_mem_start_address + static_cast<uintptr_t>(i) * block_size;
        auto *block = reinterpret_cast<StaticFixedMiniBlock *>(address);
        /* select bucket */
        StaticHashBucket &bucket = buckets_[address % STATIC_HASH_BUCKET_COUNT];
        /* insert to head */
        block->next = bucket.next;
        bucket.next = block;
        /* increase count */
        ++bucket.count;
    }

    return UBS_OK;
}

} // namespace allocator
} // namespace ubs
} // namespace ock

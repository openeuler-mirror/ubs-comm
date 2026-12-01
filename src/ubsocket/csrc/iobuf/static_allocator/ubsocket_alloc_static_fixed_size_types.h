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

#ifndef UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TYPES_H
#define UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TYPES_H

#include <ostream>

#include "common/ubsocket_common_includes.h"

namespace ock {
namespace ubs {
namespace allocator {

struct StaticFixedAllocOptions {
    uint16_t mini_block_size_kb = 4;    /* mini block size for static, for urma two sided 4KB is largest value */
    uint32_t mini_block_count = 8192;   /* how many blocks initialized at start */
    bool enable_aligned_alloc = false;  /* aligned or not */
    uintptr_t gc_mem_start_address = 0; /* start address of gc */
    uint32_t gc_mem_size_mb = 32;       /* mem size for this allocator in mb  */

    friend std::ostream &operator<<(std::ostream &os, const StaticFixedAllocOptions &o);
};

inline std::ostream &operator<<(std::ostream &os, const StaticFixedAllocOptions &o)
{
    os << "StaticFixedAllocOptions [mini_block_size_kb: " << o.mini_block_size_kb
       << ", mini_block_count: " << o.mini_block_count << ", enable_aligned_alloc: " << (o.enable_aligned_alloc ? 1 : 0)
       << ", gc_mem_start_address: " << std::hex << o.gc_mem_start_address << std::dec
       << ", gc_mem_size_mb: " << o.gc_mem_size_mb << "]";
    return os;
}

constexpr uint16_t STATIC_ALLOC_GC_BATCH_SIZE = 8;

struct StaticFixedMiniBlock {
    StaticFixedMiniBlock *next = nullptr;   /* link to next block */
    StaticFixedMiniBlock *next_n = nullptr; /* link to next n */
    uint16_t next_count = 0;                /* how many block to next n */
};

/* every bucket owns one cache line (64 bytes) so that the per-bucket spin locks never suffer
 * from false sharing with their neighbours */
struct alignas(64) StaticHashBucket {
    StaticFixedMiniBlock *next = nullptr;
    pthread_spinlock_t lock;
    uint32_t count = 0;
};
static_assert(sizeof(StaticHashBucket) == 64, "StaticHashBucket must occupy one cache line");
static_assert(alignof(StaticHashBucket) == 64, "StaticHashBucket must be cache line aligned");

constexpr uint16_t STATIC_HASH_BUCKET_COUNT = 5;

} // namespace allocator
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_UBSOCKET_ALLOC_STATIC_FIXED_SIZE_TYPES_H

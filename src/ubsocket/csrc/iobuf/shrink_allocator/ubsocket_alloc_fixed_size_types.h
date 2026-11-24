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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_TYPES_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_TYPES_H

#include <cstdint>

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_config.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Linked-list view returned to the zero-copy caller. */
struct FixedLinkedBlock {
    FixedLinkedBlock *next = nullptr;
};

/* Unused legacy fields preserve the layout. next_n_m and tail serve the batch and the full chain. */
struct FixedMiniBlock {
    FixedMiniBlock *next = nullptr;
    FixedMiniBlock *next_n = nullptr;
    FixedMiniBlock *next_n_m = nullptr; /* Tail of this batch, prepared by GC or TC promotion. */
    uint16_t next_n_count = 0;
    uint16_t next_n_m_count = 0;
    uint32_t size_kb = 0;
    FixedMiniBlock *tail = nullptr;     /* Tail of the complete chain returned by GC. */
};

enum class BlockState : uint8_t
{
    RESERVED = 0, /* VA reserved. */
    ACTIVE,       /* Registered and allocatable. */
    FULL_FREE,    /* Fully free and eligible for retirement after decay. */
    RETIRING,     /* Unlinked and being unregistered. */
    RETIRED,      /* VA available for reuse. */
    REGISTERING,  /* Registration in progress. */
    ERROR,        /* Quarantined. */
};

enum class ExpandWait : bool
{
    Async = false,
    Sync = true,
};

enum class BatchFill : bool
{
    RequireFull = false,
    AllowPartial = true,
};

/* Hot and cold fields occupy separate cache lines. Mutable state is guarded by spinlock_aligned_. */
struct alignas(CACHE_LINE_ALIGNMENT) BlockMeta {
    /* Hot fields. */
    FixedMiniBlock *freeHead = nullptr; /* Block-local free list. */
    BlockMeta *activePrev = nullptr;
    BlockMeta *activeNext = nullptr;
    BlockMeta *candNext = nullptr;      /* Next retirement candidate. */
    uintptr_t address = 0;
    uint32_t blockIndex = 0;
    uint32_t freeMinis = 0;             /* Free mini count, including any partial batch. */
    uint32_t sizeKb = 0;
    uint32_t hotPad[3] = {};

    /* Cold fields. */
    uint64_t fullFreeSinceMs = 0;            /* Time the block became fully free. */
    uint32_t allocatedBytes = 0;             /* Live bytes in a direct block. */
    BlockState state = BlockState::RESERVED;
    bool isDirect = false;
    bool registered = false; /* Successful ADD without a successful REMOVE. */
    uint8_t coldPad[47] = {};
};

static_assert(sizeof(BlockMeta) == 2 * CACHE_LINE_ALIGNMENT, "BlockMeta must span two cache lines");
static_assert(alignof(BlockMeta) == CACHE_LINE_ALIGNMENT, "BlockMeta must be cache-line aligned");
static_assert(offsetof(BlockMeta, fullFreeSinceMs) == CACHE_LINE_ALIGNMENT, "Cold fields must start on a new line");

/* Store per-block range lengths in bytes to preserve the exact request size. */
struct BlockRange {
    uintptr_t address = 0;
    uint32_t size_bytes = 0;
};

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_TYPES_H

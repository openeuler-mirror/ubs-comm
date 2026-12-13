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

#ifndef UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_CONFIG_H
#define UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_CONFIG_H

#include <functional>

#include "common/ubsocket_common_includes.h"

namespace ock {
namespace ubs {
namespace shrink_allocator {

/* Register blocks on ADD and unregister them on REMOVE. */
enum BlockExpandFlag : uint32_t
{
    ADD = 0,
    REMOVE
};

using BlockExpandCallback = std::function<Result(uintptr_t address, uint64_t size, uint32_t flags)>;

constexpr uint32_t PERCENT_BASE = 100;
constexpr uint32_t SHRINK_TIME_MAX_MS = 60000;

/* Use a base outside the ASan shadow range. */
constexpr uint32_t DEFAULT_POOL_SPACE_START_TB = 2;
constexpr uint32_t ASAN_SAFE_POOL_SPACE_START_TB = 96;
constexpr uint64_t POOL_RESERVE_MAX_ATTEMPTS = 128;

constexpr uint32_t POOL_START_TB_LIMIT = 128;
constexpr uint32_t POOL_SIZE_GB_MIN = 2;
constexpr uint32_t POOL_SIZE_GB_MAX = 128;
constexpr uint32_t POOL_SIZE_GB_FALLBACK = 32;
constexpr uint32_t BLOCK_SIZE_MB_MIN = 2;
constexpr uint32_t BLOCK_SIZE_MB_MAX = 128;
constexpr uint32_t BLOCK_SIZE_MB_FALLBACK = 8;
constexpr uint32_t MINI_BLOCK_SIZE_KB_MIN = 2;
constexpr uint32_t MINI_BLOCK_SIZE_KB_MAX = 256;
constexpr uint32_t MINI_BLOCK_SIZE_KB_FALLBACK = 8;
constexpr uint32_t BATCH_SIZE_MIN = 2;
constexpr uint32_t BATCH_SIZE_MAX = 256;
constexpr uint16_t DEFAULT_BATCH_SIZE = 16;
/* Bound retries while asynchronous expansion catches up. */
constexpr uint32_t ASYNC_EXPAND_MAX_RETRIES = 64;

struct FixedAllocatorOptions {
    uint32_t pool_space_start_tb = DEFAULT_POOL_SPACE_START_TB; /* Preferred VA base in TiB. */
    uint32_t pool_space_size_gb = 4;
    uint16_t block_size_mb = BLOCK_SIZE_MB_FALLBACK;
    uint32_t init_size_mb = 256; /* Startup mini capacity, rounded up to whole blocks. */
    uint32_t init_direct_size_mb = 64; /* Startup direct capacity, rounded up to whole blocks. */
    uint16_t mini_block_size_kb = MINI_BLOCK_SIZE_KB_FALLBACK; /* Power of two. */
    uint16_t batch_size = DEFAULT_BATCH_SIZE; /* Power of two. */
    bool async_expand = false;
    bool direct_async_expand = true;    /* Direct pool only; false = expand on demand (sync), never by threshold. */
    float async_expand_threshold = 0.8f; /* Usage threshold for async expansion. */
    BlockExpandCallback expanded_callback = nullptr;

    /* Retirement policy. */
    uint32_t shrink_free_ratio = 80; /* Minimum free percentage after retirement. */
    uint32_t shrink_min_free_blocks = 0;
    uint32_t shrink_min_resident_mini_blocks = 0; /* Zero uses the startup mini block count. */
    uint32_t shrink_min_resident_direct_blocks = 0; /* Zero uses the startup direct block count. */
    uint32_t shrink_decay_ms = SHRINK_TIME_MAX_MS; /* Minimum time a block must stay fully free. */
    uint32_t shrink_tick_ms = 1000;
    uint32_t shrink_cooldown_ms = 200;

    /* Derived by ValidateOptions. */
    uint16_t init_block_count = 0;
    uint16_t init_direct_block_count = 0;

    friend std::ostream &operator<<(std::ostream &os, const FixedAllocatorOptions &o);
};

inline std::ostream &operator<<(std::ostream &os, const FixedAllocatorOptions &o)
{
    os << "FixedAllocatorOptions [pool_space_start_tb: " << o.pool_space_start_tb
       << ", pool_space_size_gb: " << o.pool_space_size_gb << ", block_size_mb: " << o.block_size_mb
       << ", init_size_mb: " << o.init_size_mb << ", init_direct_size_mb: " << o.init_direct_size_mb
       << ", init_block_count: " << o.init_block_count << ", init_direct_block_count: " << o.init_direct_block_count
       << ", mini_block_size_kb: " << o.mini_block_size_kb << ", batch_size: " << o.batch_size
       << ", async_expand: " << (o.async_expand ? 1 : 0) << ", direct_async_expand: " << (o.direct_async_expand ? 1 : 0)
       << ", async_expand_threshold: " << o.async_expand_threshold
       << ", expanded_callback: " << (o.expanded_callback == nullptr ? 0 : 1)
       << ", shrink_free_ratio: " << o.shrink_free_ratio << ", shrink_min_free_blocks: " << o.shrink_min_free_blocks
       << ", shrink_min_resident_mini_blocks: " << o.shrink_min_resident_mini_blocks
       << ", shrink_min_resident_direct_blocks: " << o.shrink_min_resident_direct_blocks
       << ", shrink_decay_ms: " << o.shrink_decay_ms << ", shrink_tick_ms: " << o.shrink_tick_ms
       << ", shrink_cooldown_ms: " << o.shrink_cooldown_ms << "]";
    return os;
}

ALWAYS_INLINE void NormalizeOptionRanges(FixedAllocatorOptions &options) noexcept
{
    if (options.pool_space_start_tb >= POOL_START_TB_LIMIT) {
        UBS_VLOG_INFO("[IOBUF_POOL] Option 'pool_space_start_tb':%u is invalid, set to default value %u",
                      options.pool_space_start_tb, DEFAULT_POOL_SPACE_START_TB);
        options.pool_space_start_tb = DEFAULT_POOL_SPACE_START_TB;
    }

#ifdef UBS_BUILD_WITH_ASAN
    /* Use ASan high memory so NIC registration can pin the pages. */
    if (options.pool_space_start_tb < ASAN_SAFE_POOL_SPACE_START_TB) {
        UBS_VLOG_DEBUG("[IOBUF_POOL] Build with ASAN, relocate pool_space_start_tb from %u to %u",
                       options.pool_space_start_tb, ASAN_SAFE_POOL_SPACE_START_TB);
        options.pool_space_start_tb = ASAN_SAFE_POOL_SPACE_START_TB;
    }
#endif

    if (options.pool_space_size_gb > POOL_SIZE_GB_MAX || options.pool_space_size_gb < POOL_SIZE_GB_MIN) {
        UBS_VLOG_INFO("[IOBUF_POOL] Option 'pool_space_size_gb':%u is invalid, set to default value %u",
                      options.pool_space_size_gb, POOL_SIZE_GB_FALLBACK);
        options.pool_space_size_gb = POOL_SIZE_GB_FALLBACK;
    }

    if (options.block_size_mb > BLOCK_SIZE_MB_MAX || options.block_size_mb < BLOCK_SIZE_MB_MIN) {
        UBS_VLOG_INFO("[IOBUF_POOL] Option 'block_size_mb':%u is invalid, set to default value %u",
                      options.block_size_mb, BLOCK_SIZE_MB_FALLBACK);
        options.block_size_mb = BLOCK_SIZE_MB_FALLBACK;
    }

    if (options.mini_block_size_kb > MINI_BLOCK_SIZE_KB_MAX || options.mini_block_size_kb < MINI_BLOCK_SIZE_KB_MIN) {
        UBS_VLOG_INFO("[IOBUF_POOL] Option 'mini_block_size_kb':%u is invalid, set to default value %u",
                      options.mini_block_size_kb, MINI_BLOCK_SIZE_KB_FALLBACK);
        options.mini_block_size_kb = MINI_BLOCK_SIZE_KB_FALLBACK;
    }

    if (options.batch_size > BATCH_SIZE_MAX || options.batch_size < BATCH_SIZE_MIN) {
        UBS_VLOG_INFO("[IOBUF_POOL] Option 'batch_size':%u is invalid, set to default value %u", options.batch_size,
                      DEFAULT_BATCH_SIZE);
        options.batch_size = DEFAULT_BATCH_SIZE;
    }
}

ALWAYS_INLINE Result ValidateGeometry(const FixedAllocatorOptions &options) noexcept
{
    /* MiniBlockHead uses a power-of-two mask. */
    if ((options.mini_block_size_kb & (options.mini_block_size_kb - 1)) != 0) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'mini_block_size_kb':%u is not power of two", options.mini_block_size_kb);
        return UBS_ERROR;
    }
    if ((options.batch_size & (options.batch_size - 1)) != 0) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'batch_size':%u is not power of two", options.batch_size);
        return UBS_ERROR;
    }

    const uint64_t blockBytes = static_cast<uint64_t>(options.block_size_mb) * SIZE_1M;
    const uint64_t miniBytes = static_cast<uint64_t>(options.mini_block_size_kb) * SIZE_1K;
    if (blockBytes % miniBytes != 0 || (blockBytes / miniBytes) % options.batch_size != 0) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'block_size_mb':%u and 'mini_block_size_kb':%u/'batch_size':%u is invalid",
                     options.block_size_mb, options.mini_block_size_kb, options.batch_size);
        return UBS_ERROR;
    }
    return UBS_OK;
}

/* Round up to whole blocks and keep at least one block. */
ALWAYS_INLINE uint16_t DeriveBlockCount(uint32_t totalSizeMb, uint16_t blockSizeMb) noexcept
{
    const uint64_t count = (static_cast<uint64_t>(totalSizeMb) + blockSizeMb - 1) / blockSizeMb;
    return static_cast<uint16_t>(count == 0 ? 1 : count);
}

ALWAYS_INLINE Result ValidateInitialCapacity(FixedAllocatorOptions &options) noexcept
{
    const uint64_t miniBlocks =
        (static_cast<uint64_t>(options.init_size_mb) + options.block_size_mb - 1) / options.block_size_mb;
    const uint64_t directBlocks =
        (static_cast<uint64_t>(options.init_direct_size_mb) + options.block_size_mb - 1) / options.block_size_mb;
    if (miniBlocks > UINT16_MAX || directBlocks > UINT16_MAX) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'init_size_mb':%u/'init_direct_size_mb':%u is too large",
                     options.init_size_mb, options.init_direct_size_mb);
        return UBS_ERROR;
    }
    options.init_block_count = DeriveBlockCount(options.init_size_mb, options.block_size_mb);
    options.init_direct_block_count = DeriveBlockCount(options.init_direct_size_mb, options.block_size_mb);

    const uint64_t initMemSize = SIZE_1M * static_cast<uint64_t>(options.block_size_mb) *
                                 (static_cast<uint64_t>(options.init_block_count) + options.init_direct_block_count);
    if (initMemSize > SIZE_1G * options.pool_space_size_gb) {
        UBS_VLOG_ERR(
            "[IOBUF_POOL] Option 'init_size_mb':%u and 'init_direct_size_mb':%u is too large, result in total init "
            "cache size %llu exceed space size %uGB",
            options.init_size_mb, options.init_direct_size_mb, static_cast<unsigned long long>(initMemSize),
            options.pool_space_size_gb);
        return UBS_ERROR;
    }
    return UBS_OK;
}

ALWAYS_INLINE Result ValidateCallbacks(const FixedAllocatorOptions &options) noexcept
{
    if (options.expanded_callback == nullptr) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'expanded_callback' is nullptr");
        return UBS_ERROR;
    }

    /* Reject NaN as well as out-of-range thresholds. */
    if (!(options.async_expand_threshold >= 0.0f && options.async_expand_threshold <= 1.0f)) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'async_expand_threshold':%f is invalid", options.async_expand_threshold);
        return UBS_ERROR;
    }
    return UBS_OK;
}

ALWAYS_INLINE Result ValidateShrinkOptions(const FixedAllocatorOptions &options) noexcept
{
    if (options.shrink_free_ratio > PERCENT_BASE) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'shrink_free_ratio':%u is invalid", options.shrink_free_ratio);
        return UBS_ERROR;
    }
    const uint32_t blockCount =
        static_cast<uint32_t>(static_cast<uint64_t>(options.pool_space_size_gb) * SIZE_1K / options.block_size_mb);
    if (options.shrink_min_free_blocks > blockCount) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'shrink_min_free_blocks':%u exceeds block count %u",
                     options.shrink_min_free_blocks, blockCount);
        return UBS_ERROR;
    }
    if (options.shrink_min_resident_mini_blocks > blockCount ||
        options.shrink_min_resident_direct_blocks > blockCount) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'shrink_min_resident_mini_blocks':%u/"
                     "'shrink_min_resident_direct_blocks':%u exceeds block count %u",
                     options.shrink_min_resident_mini_blocks, options.shrink_min_resident_direct_blocks, blockCount);
        return UBS_ERROR;
    }
    const uint64_t miniFloor = std::max<uint32_t>(options.init_block_count, options.shrink_min_resident_mini_blocks);
    const uint64_t directFloor =
        std::max<uint32_t>(options.init_direct_block_count, options.shrink_min_resident_direct_blocks);
    if (miniFloor + directFloor > blockCount) {
        UBS_VLOG_ERR("[IOBUF_POOL] Combined resident floors exceed pool capacity");
        return UBS_ERROR;
    }
    if (options.shrink_decay_ms > SHRINK_TIME_MAX_MS || options.shrink_tick_ms == 0 ||
        options.shrink_tick_ms > SHRINK_TIME_MAX_MS || options.shrink_cooldown_ms > SHRINK_TIME_MAX_MS) {
        UBS_VLOG_ERR("[IOBUF_POOL] Option 'shrink_decay_ms'/'shrink_tick_ms'/'shrink_cooldown_ms' is invalid");
        return UBS_ERROR;
    }
    return UBS_OK;
}

ALWAYS_INLINE Result ValidateOptions(FixedAllocatorOptions &options) noexcept
{
    NormalizeOptionRanges(options);

    Result result = ValidateGeometry(options);
    if (result != UBS_OK) {
        return result;
    }
    result = ValidateInitialCapacity(options);
    if (result != UBS_OK) {
        return result;
    }
    result = ValidateCallbacks(options);
    if (result != UBS_OK) {
        return result;
    }
    return ValidateShrinkOptions(options);
}

} // namespace shrink_allocator
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UBSOCKET_SHRINK_ALLOC_FIXED_CONFIG_H

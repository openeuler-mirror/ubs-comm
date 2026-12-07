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
#include "urma_inter_buf_pool.h"

#include <algorithm>

#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
/* direct_allocate rejects a single request larger than one block, so an arena bigger than a
 * block is carved from several consecutive blocks. The flat base + index * page_size addressing
 * used by this pool needs one continuous region, so verify each chunk is adjacent to the
 * previous one and fail otherwise. */
bool AllocateContiguousArena(const UrmaIoBufferPoolPtr &io_pool, uint64_t bytes, void *&base,
                             uint64_t &reserved) noexcept
{
    const uint64_t block = io_pool->get_block_size();
    if (UNLIKELY(block == 0)) {
        UBS_VLOG_ERR("Invalid io buffer block size");
        return false;
    }
    const uint64_t chunks = (bytes + block - 1) / block;
    uintptr_t first = 0;
    for (uint64_t i = 0; i < chunks; ++i) {
        void *addr = io_pool->direct_allocate(static_cast<uint32_t>(block));
        if (UNLIKELY(addr == nullptr)) {
            for (uint64_t j = 0; j < i; ++j) {
                io_pool->direct_release(reinterpret_cast<void *>(first + j * block));
            }
            return false;
        }
        const uintptr_t cur = reinterpret_cast<uintptr_t>(addr);
        if (i == 0) {
            first = cur;
        } else if (UNLIKELY(cur != first + i * block)) {
            UBS_VLOG_ERR("Arena chunks are not contiguous, expect=0x%lx actual=0x%lx",
                         static_cast<unsigned long>(first + i * block), static_cast<unsigned long>(cur));
            for (uint64_t j = 0; j < i; ++j) {
                io_pool->direct_release(reinterpret_cast<void *>(first + j * block));
            }
            io_pool->direct_release(addr);
            return false;
        }
    }
    base = reinterpret_cast<void *>(first);
    reserved = chunks * block;
    return true;
}

void ReleaseContiguousArena(const UrmaIoBufferPoolPtr &io_pool, uintptr_t base, uint64_t reserved) noexcept
{
    const uint64_t block = io_pool->get_block_size();
    if (base == 0 || block == 0) {
        return;
    }
    for (uint64_t offset = 0; offset < reserved; offset += block) {
        io_pool->direct_release(reinterpret_cast<void *>(base + offset));
    }
}
} // namespace

Result IntermediateBufPool::Init(uint16_t page_size_kb, uint32_t total_page_count,
                                 const UrmaIoBufferPoolPtr &io_buffer_pool) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Intermediate buf pool already initialized");
        return UBS_OK;
    }

    /* The send path stamps the page index into the 17-bit wire buffer_offset, so the combined
     * page count must stay addressable in 17 bits. */
    if (UNLIKELY(page_size_kb == 0 || total_page_count == 0 || io_buffer_pool == nullptr ||
                 total_page_count > (1U << URMA_CONN_BUF_PAGE_INDEX_BITS))) {
        UBS_VLOG_ERR("Invalid params, page_size_kb=%u total_page_count=%u", page_size_kb, total_page_count);
        return UBS_INVALID_PARAM;
    }

    /* The aligned static allocator requires whole batches and an exact MiB-sized arena. */
    const uint64_t page_size = static_cast<uint64_t>(page_size_kb) * SIZE_1K;
    const uint64_t total_bytes = page_size * total_page_count;
    if (UNLIKELY((total_page_count % allocator::STATIC_ALLOC_GC_BATCH_SIZE) != 0 || (total_bytes % SIZE_1M) != 0)) {
        UBS_VLOG_ERR("Invalid geometry, total_page_count=%u total_bytes=%llu", total_page_count,
                     static_cast<unsigned long long>(total_bytes));
        return UBS_INVALID_PARAM;
    }

    void *base = nullptr;
    uint64_t reserved = 0;
    if (UNLIKELY(!AllocateContiguousArena(io_buffer_pool, total_bytes, base, reserved))) {
        UBS_VLOG_ERR("Failed to allocate conn-buf arena, bytes=%llu", static_cast<unsigned long long>(total_bytes));
        return UBS_MALLOC_FAILED;
    }

    allocator::StaticFixedAllocOptions options;
    options.mini_block_size_kb = page_size_kb;
    options.mini_block_count = total_page_count;
    options.enable_aligned_alloc = true;
    options.gc_mem_start_address = reinterpret_cast<uintptr_t>(base);
    options.gc_mem_size_mb = static_cast<uint32_t>(total_bytes / SIZE_1M);

    auto result = buf_allocator_.Init(options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to initialize conn-buf allocator, result=%d", result);
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(base), reserved);
        return result;
    }

    page_size_ = page_size;
    buf_base_addr_ = reinterpret_cast<uintptr_t>(base);
    arena_reserved_ = reserved;
    io_buf_pool_ = io_buffer_pool;
    send_limit_ = total_page_count - CalcConnBufRxPageCount(total_page_count);
    send_in_use_.store(0, std::memory_order_relaxed);
    inited_ = true;

    UBS_VLOG_INFO("Intermediate buf pool initialized, page_size=%llu pages=%u send_limit=%u",
                  static_cast<unsigned long long>(page_size), total_page_count, send_limit_);
    return UBS_OK;
}

void IntermediateBufPool::UnInitInner() noexcept
{
    uintptr_t address = 0;
    if (buf_allocator_.GetMemStartAddress(address)) {
        buf_allocator_.UnInit();
    }
    if (io_buf_pool_ != nullptr && address != 0) {
        ReleaseContiguousArena(io_buf_pool_, address, arena_reserved_);
    }
    io_buf_pool_ = nullptr;

    page_size_ = 0;
    buf_base_addr_ = 0;
    arena_reserved_ = 0;
    send_limit_ = 0;
    send_in_use_.store(0, std::memory_order_relaxed);
}

bool IntermediateBufPool::AllocateBuf(BufDirection dir, uint32_t &index, void *&page) noexcept
{
    /* While a waiter is queued, acquires must not bypass the FIFO - a direct allocation could
     * steal the very page the head's next grant would hand over. Callers register a waiter
     * instead; RegisterWaiter's anti-stall pump hands a free page over immediately when one
     * exists. The grant path goes through AllocateBufQuiet, which intentionally does NOT gate on
     * the queue (it IS the queue's grant). */
    if (UNLIKELY(wait_queue_.HasWaiters())) {
        return false;
    }
    if (UNLIKELY(page_size_ == 0)) {
        UBS_VLOG_ERR("Invalid page size");
        return false;
    }
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return false;
    }

    if (dir == BufDirection::SEND && UNLIKELY(!TryAccqureSendQuota())) {
        return false;
    }

    uintptr_t address = 0;
    if (UNLIKELY(!buf_allocator_.TcAllocate(address) || address == 0)) {
        if (dir == BufDirection::SEND) {
            ReleaseSendQuota();
        }
        UBS_VLOG_ERR("Failed to allocate one conn buffer");
        return false;
    }
    index = static_cast<uint32_t>((address - buf_base_addr_) / page_size_);
    page = reinterpret_cast<void *>(address);
    return true;
}

uint32_t IntermediateBufPool::AllocateBufs(BufDirection dir, uint32_t indices[], void *pages[], uint32_t count) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return 0;
    }
    if (UNLIKELY(indices == nullptr || pages == nullptr || count == 0)) {
        UBS_VLOG_ERR("Invalid params, indices=%p pages=%p count=%u", indices, pages, count);
        return 0;
    }

    uint32_t allocated = 0;
    for (; allocated < count; ++allocated) {
        if (!AllocateBuf(dir, indices[allocated], pages[allocated])) {
            break;
        }
    }
    return allocated;
}

bool IntermediateBufPool::RegisterWaiter(WaitNode *node) noexcept
{
    if (UNLIKELY(node == nullptr || node->grant_sink == nullptr)) {
        /* A grant must have somewhere to publish the page index; without a sink the grant path
         * would dereference null under the queue spinlock. */
        UBS_VLOG_ERR("Reject waiter without grant sink");
        return false;
    }
    if (UNLIKELY(!wait_queue_.Enqueue(node))) {
        /* Already queued (caller raced its own in_queue check): nothing enqueued and no pump. */
        return false;
    }
    /* Anti-stall: pages may sit free with no release event in flight; the enqueuer pumps so free
     * pages and queued waiters never linger together. */
    BufGrantPolicy grant_policy{this};
    wait_queue_.OnRelease(grant_policy);
    return true;
}

} // namespace urma
} // namespace ubs
} // namespace ock

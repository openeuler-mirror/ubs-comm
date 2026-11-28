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

namespace ock {
namespace ubs {
namespace urma {

namespace {
constexpr uint32_t CONN_BUF_POOL_SPACE_GB = 2;
constexpr uint32_t CONN_BUF_DIRECT_BLOCKS = 2; /* one for the send arena, one for the recv arena */
constexpr uint32_t CONN_BUF_MAX_BLOCK_MB = 128;

uint32_t BytesToBlockMb(uint64_t bytes) noexcept
{
    const uint64_t mb = (bytes + SIZE_1M - 1) / SIZE_1M;
    if (mb < 2) {
        return 2;
    }
    if (mb > CONN_BUF_MAX_BLOCK_MB) {
        return CONN_BUF_MAX_BLOCK_MB;
    }
    return static_cast<uint32_t>(mb);
}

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

/* Handoff grant policy for the send-waiter queue: allocates one send page on behalf of
 * the queue head and publishes its index into the head's grant sink. The granted owner
 * physically holds the page, so the woken retry cannot lose it to re-contention.
 * Runs under the queue spinlock: lock order is queue spinlock -> allocator internals
 * (I1), and this code must never take the queue lock again (non-recursive spinlock). */
Result IntermediateBufPool::Init(uint16_t page_size_kb, uint32_t send_page_count, uint32_t recv_page_count,
                                 const UrmaIoBufferPoolPtr &io_buffer_pool) noexcept
{
    /* step1: check init with lock */
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Intermediate buf pool already initialized");
        return UBS_OK;
    }

    /* step2: check params */
    if (page_size_kb == 0 || send_page_count == 0 || recv_page_count == 0 || io_buffer_pool == nullptr) {
        UBS_VLOG_ERR("Invalid params, page_size_kb=%u send_page_count=%u recv_page_count=%u", page_size_kb,
                     send_page_count, recv_page_count);
        return UBS_INVALID_PARAM;
    }

    if (io_buffer_pool == nullptr) {
        UBS_VLOG_ERR("Invalid params, io buffer pool is null");
        return UBS_INVALID_PARAM;
    }

    /* step3: allocate two buffer from ctx pool, the sizes are page_size_kb*send_page_count and
     * page_size_kb*recv_page_count */
    const uint64_t page_size = static_cast<uint64_t>(page_size_kb) * SIZE_1K;
    const uint64_t send_bytes = page_size * send_page_count;
    const uint64_t recv_bytes = page_size * recv_page_count;

    void *send_base = nullptr;
    uint64_t send_reserved = 0;
    if (UNLIKELY(!AllocateContiguousArena(io_buffer_pool, send_bytes, send_base, send_reserved))) {
        UBS_VLOG_ERR("Failed to allocate send arena, bytes=%llu", static_cast<unsigned long long>(send_bytes));
        return UBS_MALLOC_FAILED;
    }

    void *recv_base = nullptr;
    uint64_t recv_reserved = 0;
    if (UNLIKELY(!AllocateContiguousArena(io_buffer_pool, recv_bytes, recv_base, recv_reserved))) {
        UBS_VLOG_ERR("Failed to allocate recv arena, bytes=%llu", static_cast<unsigned long long>(recv_bytes));
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(send_base), send_reserved);
        return UBS_MALLOC_FAILED;
    }

    /* step4: init send_buf_allocator_ with aligned allocation enabled */
    allocator::StaticFixedAllocOptions send_options;
    send_options.mini_block_size_kb = page_size_kb;
    send_options.mini_block_count = send_page_count;
    send_options.enable_aligned_alloc = true;
    send_options.gc_mem_start_address = reinterpret_cast<uintptr_t>(send_base);
    send_options.gc_mem_size_mb = static_cast<uint32_t>(send_bytes / SIZE_1M);

    auto result = send_buf_allocator_.Init(send_options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to initialize send buf allocator, result=%d", result);
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(recv_base), recv_reserved);
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(send_base), send_reserved);
        return result;
    }

    /* step5: init recv_buf_allocator_ with aligned allocation disabled */
    allocator::StaticFixedAllocOptions recv_options;
    recv_options.mini_block_size_kb = page_size_kb;
    recv_options.mini_block_count = recv_page_count;
    recv_options.enable_aligned_alloc = false;
    recv_options.gc_mem_start_address = reinterpret_cast<uintptr_t>(recv_base);
    recv_options.gc_mem_size_mb = static_cast<uint32_t>(recv_bytes / SIZE_1M);

    result = recv_buf_allocator_.Init(recv_options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to initialize recv buf allocator, result=%d", result);
        send_buf_allocator_.UnInit();
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(recv_base), recv_reserved);
        ReleaseContiguousArena(io_buffer_pool, reinterpret_cast<uintptr_t>(send_base), send_reserved);
        return result;
    }

    /* step6: assign variables */
    page_size_ = page_size;
    send_buf_base_addr_ = reinterpret_cast<uintptr_t>(send_base);
    recv_buf_base_addr_ = reinterpret_cast<uintptr_t>(recv_base);
    send_arena_reserved_ = send_reserved;
    recv_arena_reserved_ = recv_reserved;
    io_buf_pool_ = io_buffer_pool;
    /* send arena free count is tracked by send_buf_allocator_ (FreeBlockCount), which is
     * the authoritative source behind GetFreeSendBufCount; only the recv arena still
     * keeps a manual counter (GcAllocate/GcFree take bulk counts). */
    free_recv_count_.store(recv_page_count, std::memory_order_relaxed);
    inited_ = true;

    UBS_VLOG_INFO("Intermediate buf pool initialized, page_size=%llu send=%u recv=%u",
                  static_cast<unsigned long long>(page_size), send_page_count, recv_page_count);
    return UBS_OK;
}

void IntermediateBufPool::UnInitInner() noexcept
{
    /* step1: get start address of recv_buf_allocator_ then uninit recv_buf_allocator_ */
    uintptr_t recv_address = 0;
    if (recv_buf_allocator_.GetMemStartAddress(recv_address)) {
        recv_buf_allocator_.UnInit();
    }

    /* step2: get start address of send_buf_allocator_ then uninit send_buf_allocator_ */
    const uintptr_t send_address = send_buf_allocator_.BaseAddress();
    if (send_address != 0) {
        send_buf_allocator_.UnInit();
    }

    /* step3: free memory io buf pool; each arena may span several contiguous blocks */
    if (io_buf_pool_ != nullptr) {
        if (recv_address != 0) {
            ReleaseContiguousArena(io_buf_pool_, recv_address, recv_arena_reserved_);
        }
        if (send_address != 0) {
            ReleaseContiguousArena(io_buf_pool_, send_address, send_arena_reserved_);
        }
        io_buf_pool_ = nullptr;
    }

    page_size_ = 0;
    send_buf_base_addr_ = 0;
    recv_buf_base_addr_ = 0;
    send_arena_reserved_ = 0;
    recv_arena_reserved_ = 0;
    free_recv_count_.store(0, std::memory_order_relaxed);
}

bool IntermediateBufPool::AllocateSendBuf(uint32_t &index, void *&page) noexcept
{
    /* Q2 arbitration (the queue is the single arbitration point): while a waiter is
     * queued, acquires must not bypass the FIFO - a direct allocation could steal the
     * very page the head's next grant would hand over (e.g. in the I4 lost-race window
     * where freed pages sit in the arena while the head waits). Callers register a
     * waiter instead; RegisterSendWaiter's anti-stall pump hands a free page over
     * immediately when one exists. The grant path goes through AllocateSendBufQuiet,
     * which intentionally does NOT gate on the queue (it IS the queue's grant). */
    if (UNLIKELY(send_wait_queue_.HasWaiters())) {
        return false;
    }

    /* step1: check param */
    if (UNLIKELY(page_size_ == 0)) {
        UBS_VLOG_ERR("Invalid page size");
        return false;
    }

    /* step2: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return false;
    }

    /* step3: call send_buf_allocator_ to allocate one block with its index */
    if (UNLIKELY(!send_buf_allocator_.Allocate(index, page))) {
        UBS_VLOG_ERR("Failed to allocate one send buffer");
        return false;
    }

    return true;
}

bool IntermediateBufPool::RegisterSendWaiter(WaitNode *node) noexcept
{
    if (UNLIKELY(node == nullptr || node->grant_sink == nullptr)) {
        /* A grant must have somewhere to publish the page index; without a sink the
         * grant path would dereference null under the queue spinlock. */
        UBS_VLOG_ERR("Reject send waiter without grant sink");
        return false;
    }
    if (UNLIKELY(!send_wait_queue_.Enqueue(node))) {
        /* Already queued (caller raced its own in_queue check): nothing enqueued and no
         * pump - the caller keeps ownership of any wake state. */
        return false;
    }
    /* Trigger point 2 (anti-stall): pages may sit free with no release event in flight;
     * the enqueuer pumps so free pages and queued waiters never linger together. */
    SendBufGrantPolicy grant_policy{this};
    send_wait_queue_.OnRelease(grant_policy);
    return true;
}

bool IntermediateBufPool::AllocateRecvBuf(uint32_t &index, void *&page) noexcept
{
    /* step1: check param */
    if (UNLIKELY(page_size_ == 0)) {
        UBS_VLOG_ERR("Invalid page size");
        return false;
    }

    /* step2: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return false;
    }

    /* step3: call recv_buf_allocator_ to allocate with gc */
    uintptr_t addresses[1] = {0};
    uintptr_t *out = addresses;
    if (UNLIKELY(recv_buf_allocator_.GcAllocate(out, 1) == 0 || addresses[0] == 0)) {
        UBS_VLOG_ERR("Failed to allocate one recv buffer");
        return false;
    }

    index = static_cast<uint32_t>((addresses[0] - recv_buf_base_addr_) / page_size_);
    page = reinterpret_cast<void *>(addresses[0]);
    free_recv_count_.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

uint32_t IntermediateBufPool::AllocateRecvBufs(uint32_t indices[], void *pages[], uint32_t count) noexcept
{
    /* step1: check init without lock */
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return 0;
    }

    /* step2: check params */
    if (UNLIKELY(indices == nullptr || pages == nullptr || count == 0)) {
        UBS_VLOG_ERR("Invalid params, indices=%p pages=%p count=%u", indices, pages, count);
        return 0;
    }

    /* the gc api takes a 16-bit demand */
    if (UNLIKELY(count > UINT16_MAX)) {
        UBS_VLOG_ERR("Invalid params, count=%u is larger than %u", count, UINT16_MAX);
        return 0;
    }

    /* step3: call recv_buf_allocator_ to allocate with gc */
    std::vector<uintptr_t> addresses(count, 0);
    uintptr_t *out = addresses.data();
    const uint32_t allocated = recv_buf_allocator_.GcAllocate(out, static_cast<uint16_t>(count));
    for (uint32_t i = 0; i < allocated; ++i) {
        indices[i] = static_cast<uint32_t>((addresses[i] - recv_buf_base_addr_) / page_size_);
        pages[i] = reinterpret_cast<void *>(addresses[i]);
    }
    free_recv_count_.fetch_sub(allocated, std::memory_order_relaxed);
    return allocated;
}

} // namespace urma
} // namespace ubs
} // namespace ock

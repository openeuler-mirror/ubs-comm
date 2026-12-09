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
#ifndef UBS_COMM_URMA_INTER_BUF_POOL_H
#define UBS_COMM_URMA_INTER_BUF_POOL_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <vector>

#include "iobuf/static_allocator/ubsocket_alloc_static_fixed_size.h"
#include "urma_io_buf_pool.h"
#include "urma_wait_queue.h"

namespace ock {
namespace ubs {
namespace urma {

/* Whether a conn-buf page is acquired for the TX (send) or RX (receive) path. Pages stay
 * fungible: a page released by one direction can be granted to a waiter of the other. */
enum class BufDirection : uint8_t {
    RECV = 0,
    SEND = 1,
};

/*
 * Global shared conn-buf page pool. A single contiguous arena backs one fixed-size page type
 * used by both the send and receive paths (they are fungible: a page acquired as a send buffer
 * can later be released and reused as a receive page, and vice versa). The allocator follows the
 * send-side model (aligned allocation, thread-cache acquire/free).
 *
 * Index space: page index = (address - GetBufStartAddr()) / page_size. The send path stamps this
 * index into the wire buffer_offset (17-bit) and the receive path keeps it in the imm fd field, so
 * the total page count is bounded by 2^17.
 */
class IntermediateBufPool : public Referable {
public:
    IntermediateBufPool() noexcept = default;
    ~IntermediateBufPool() override = default;

    /* total_page_count is the combined capacity (former send + recv page counts). */
    Result Init(uint16_t page_size_kb, uint32_t total_page_count, const UrmaIoBufferPoolPtr &io_buffer_pool) noexcept;
    void UnInit() noexcept;

    /* Unified page acquire/release/address helpers. Returns the global page index and its address. */
    bool AllocateBuf(BufDirection dir, uint32_t &index, void *&page) noexcept;
    /* Batch acquire: loops the unified single-page path; returns the number allocated. */
    uint32_t AllocateBufs(BufDirection dir, uint32_t indices[], void *pages[], uint32_t count) noexcept;
    void FreeBuf(BufDirection dir, uint32_t index) noexcept;
    /* Release a page identified by its arena address (Block::DecRef passes the page head).
     * Returns false without side effects when the address is not an aligned page inside the
     * arena, so the caller can fall back to another allocator. */
    bool FreeBufByAddr(BufDirection dir, const void *addr) noexcept;
    void *ResolveBuf(uint32_t index) const noexcept;
    uint32_t GetBufCount() const noexcept;
    uint32_t GetFreeBufCount() const noexcept;
    /* True while the SEND outstanding count is below its 1/4 cap. */
    bool SendQuotaAvailable() const noexcept;
    uint32_t GetSendInUse() const noexcept;
    uint32_t GetSendLimit() const noexcept;

    /* Waiter registry for the shared conn-buf backpressure path (see urma_wait_queue.h). A failing
     * AllocateBuf registers the socket's WaitNode and returns false; every freed page is granted to
     * the queue head - its index is CAS-published into node->grant_sink, the node is unlinked and
     * woken outside the queue spinlock via node->wake_cb.
     * - Register includes the mandatory anti-stall pump: pages free with waiters queued are granted
     *   immediately, even without a release event. Returns false if the node was already queued
     *   (nothing enqueued, no pump) - the caller owns any per-registration wake state it attached.
     * - The node, its grant_sink storage and wake_ctx must stay valid while queued; owners must
     *   Unregister on teardown BEFORE freeing their in-flight pages (urma_wait_queue.h invariants).
     * - Grant failures keep the head queued; the next freed page retries it. */
    bool RegisterWaiter(WaitNode *node) noexcept;
    bool UnregisterWaiter(WaitNode *node) noexcept;
    /* True while any waiter is queued: acquires are gated (see AllocateBuf) and free pages are
     * reserved for the queue head until granted. */
    bool HasWaiters() const noexcept
    {
        return wait_queue_.HasWaiters();
    }

    uint32_t GetPageSize() const noexcept;
    void *GetBufStartAddr() const noexcept;
    const UrmaIoBufferPoolPtr &GetIoBufPool() const noexcept;

    friend std::ostream &operator<<(std::ostream &os, const IntermediateBufPool &pool);

private:
    void UnInitInner() noexcept;

    /* Waiter grant plumbing (defined in the cpp; touches the private allocator below). */
    struct BufGrantPolicy;
    /* Allocate/Free twins of the public path without the ERR log (a lost grant race is expected
     * contention, not an error) and without the waiter pump (the caller already holds the queue
     * spinlock - pumping would self-deadlock on the non-recursive lock). */
    bool AllocateBufQuiet(BufDirection dir, uint32_t &index, void *&page) noexcept;
    void ReturnBufQuiet(BufDirection dir, uint32_t index) noexcept;
    /* SEND quota: at most send_limit_ pages may be outstanding for the TX path. */
    bool TryAccqureSendQuota() noexcept;
    void ReleaseSendQuota() noexcept;

private:
    UrmaIoBufferPoolPtr io_buf_pool_{nullptr};
    uint64_t page_size_{0};
    uintptr_t buf_base_addr_{0};
    uint64_t arena_reserved_{0};
    allocator::StaticFixedAllocator buf_allocator_;
    uint32_t send_limit_{0};
    std::atomic<uint32_t> send_in_use_{0};
    mutable std::mutex mutex_;
    bool inited_{false};
    /* Waiter queue of the shared conn-buf backpressure path. Nodes belong to sockets (teardown
     * unlinks them). */
    WaitQueue wait_queue_;
};

struct IntermediateBufPool::BufGrantPolicy {
    IntermediateBufPool *pool;

    bool TryGrant(WaitNode *head)
    {
        uint32_t index = 0;
        void *page = nullptr;
        if (UNLIKELY(!pool->AllocateBufQuiet(BufDirection::SEND, index, page))) {
            /* I4 grant race lost: the page was taken by a concurrent acquire between the release
             * and this grant. Keep the head queued; the next freed page retries it first. */
            UBS_VLOG_TRACE("wait grant race lost, freed page taken by a concurrent acquire");
            return false;
        }
        uint32_t expected = WAIT_QUEUE_SINK_EMPTY;
        if (UNLIKELY(!head->grant_sink->compare_exchange_strong(expected, index, std::memory_order_release,
                                                                std::memory_order_relaxed))) {
            /* Defensive: a queued head must own an empty sink. Return the page WITHOUT pumping -
             * pumping from here re-enters the queue spinlock and self-deadlocks. */
            pool->ReturnBufQuiet(BufDirection::SEND, index);
            return false;
        }
        return true;
    }
};

ALWAYS_INLINE bool IntermediateBufPool::AllocateBufQuiet(BufDirection dir, uint32_t &index, void *&page) noexcept
{
    if (UNLIKELY(page_size_ == 0) || UNLIKELY(!inited_)) {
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
        return false;
    }
    index = static_cast<uint32_t>((address - buf_base_addr_) / page_size_);
    page = reinterpret_cast<void *>(address);
    return true;
}

ALWAYS_INLINE void IntermediateBufPool::ReturnBufQuiet(BufDirection dir, uint32_t index) noexcept
{
    if (UNLIKELY(!inited_ || index >= GetBufCount())) {
        return;
    }
    if (dir == BufDirection::SEND) {
        ReleaseSendQuota();
    }
    const uintptr_t address = buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_;
    buf_allocator_.TcFree(address);
}

ALWAYS_INLINE void IntermediateBufPool::FreeBuf(BufDirection dir, uint32_t index) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return;
    }
    if (UNLIKELY(index >= GetBufCount())) {
        UBS_VLOG_ERR("Invalid buf index(%u) for free", index);
        return;
    }
    /* Release the SEND quota before the page becomes grantable through OnRelease; a SEND page
     * freed here can then be handed to the queue head without exceeding the 1/4 cap. */
    if (dir == BufDirection::SEND) {
        ReleaseSendQuota();
    }
    const uintptr_t address = buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_;
    buf_allocator_.TcFree(address);
    /* Release-event trigger: grant the freed page to the queue head. */
    BufGrantPolicy grant_policy{this};
    wait_queue_.OnRelease(grant_policy);
}

ALWAYS_INLINE bool IntermediateBufPool::FreeBufByAddr(BufDirection dir, const void *addr) noexcept
{
    if (UNLIKELY(addr == nullptr || !inited_ || page_size_ == 0)) {
        return false;
    }
    const uintptr_t address = reinterpret_cast<uintptr_t>(addr);
    if (UNLIKELY(address < buf_base_addr_)) {
        return false;
    }
    const uint64_t offset = address - buf_base_addr_;
    if (UNLIKELY(offset >= page_size_ * static_cast<uint64_t>(GetBufCount()) || (offset % page_size_) != 0)) {
        return false;
    }
    FreeBuf(dir, static_cast<uint32_t>(offset / page_size_));
    return true;
}

ALWAYS_INLINE bool IntermediateBufPool::TryAccqureSendQuota() noexcept
{
    uint32_t cur = send_in_use_.load(std::memory_order_relaxed);
    while (cur < send_limit_) {
        if (send_in_use_.compare_exchange_weak(cur, cur + 1U, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

ALWAYS_INLINE void IntermediateBufPool::ReleaseSendQuota() noexcept
{
    send_in_use_.fetch_sub(1U, std::memory_order_acq_rel);
}

ALWAYS_INLINE bool IntermediateBufPool::SendQuotaAvailable() const noexcept
{
    return send_in_use_.load(std::memory_order_relaxed) < send_limit_;
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetSendInUse() const noexcept
{
    return send_in_use_.load(std::memory_order_relaxed);
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetSendLimit() const noexcept
{
    return send_limit_;
}

ALWAYS_INLINE bool IntermediateBufPool::UnregisterWaiter(WaitNode *node) noexcept
{
    /* Idempotent: a concurrently completed grant has already unlinked the node. */
    return wait_queue_.Unlink(node);
}

ALWAYS_INLINE void *IntermediateBufPool::ResolveBuf(uint32_t index) const noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return nullptr;
    }
    if (UNLIKELY(index >= GetBufCount())) {
        UBS_VLOG_ERR("Invalid buf index(%u) for resolve, buf count(%u)", index, GetBufCount());
        return nullptr;
    }
    return reinterpret_cast<void *>(buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_);
}

ALWAYS_INLINE void IntermediateBufPool::UnInit() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("Intermediate buf pool is not initialized");
        return;
    }
    UnInitInner();
    inited_ = false;
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetBufCount() const noexcept
{
    return buf_allocator_.GetBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetFreeBufCount() const noexcept
{
    return buf_allocator_.FreeBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetPageSize() const noexcept
{
    return static_cast<uint32_t>(page_size_);
}

ALWAYS_INLINE void *IntermediateBufPool::GetBufStartAddr() const noexcept
{
    return reinterpret_cast<void *>(buf_base_addr_);
}

ALWAYS_INLINE const UrmaIoBufferPoolPtr &IntermediateBufPool::GetIoBufPool() const noexcept
{
    return io_buf_pool_;
}

ALWAYS_INLINE std::ostream &operator<<(std::ostream &os, const IntermediateBufPool &pool)
{
    os << "IntermediateBufPool [inited: " << (pool.inited_ ? 1 : 0) << ", page_size: " << pool.page_size_
       << ", base: " << std::hex << pool.buf_base_addr_ << std::dec
       << ", io_buf_pool: " << (pool.io_buf_pool_.Get() == nullptr ? 0 : 1) << "]";
    return os;
}

using IntermediateBufPoolPtr = Ref<IntermediateBufPool>;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_INTER_BUF_POOL_H

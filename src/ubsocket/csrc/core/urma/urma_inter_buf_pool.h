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

class IntermediateBufPool : public Referable {
public:
    IntermediateBufPool() noexcept = default;
    ~IntermediateBufPool() override = default;

    Result Init(uint16_t page_size_kb, uint32_t send_page_count, uint32_t recv_page_count,
                const UrmaIoBufferPoolPtr &io_buffer_pool) noexcept;
    void UnInit() noexcept;

    /* Send arena. Returns the global send page index and its page address. */
    bool AllocateSendBuf(uint32_t &index, void *&page) noexcept;
    void FreeSendBuf(uint32_t index) noexcept;
    void *ResolveSendBuf(uint32_t index) const noexcept;
    uint32_t GetSendBufCount() const noexcept;
    uint32_t GetFreeSendBufCount() const noexcept;

    /* Send-waiter registry for the shared conn-buf backpressure path (grant/handoff
     * wakeup, see urma_wait_queue.h). A failing AllocateSendBuf path registers the
     * socket's WaitNode and returns EAGAIN; every freed send page is granted to the
     * queue head - its index is CAS-published into node->grant_sink, the node is
     * unlinked and woken outside the queue spinlock via node->wake_cb.
     * - Register includes the mandatory anti-stall pump: pages free with waiters queued
     *   are granted immediately, even without a release event. Returns false if the
     *   node was already queued (nothing enqueued, no pump) - the caller owns any
     *   per-registration wake state it attached to the node and must release it.
     * - The node, its grant_sink storage and wake_ctx must stay valid while queued;
     *   owners must Unregister on teardown BEFORE freeing their in-flight pages
     *   (urma_wait_queue.h invariants I3/I6 - wake_cb should hold a reference to the
     *   socket, never a bare this pointer).
     * - Grant failures (I4 race) keep the head queued; the next freed page retries it. */
    bool RegisterSendWaiter(WaitNode *node) noexcept;
    bool UnregisterSendWaiter(WaitNode *node) noexcept;
    /* True while any send-waiter is queued: acquires are gated (Q2 - see
     * AllocateSendBuf) and free pages are reserved for the queue head until granted. */
    bool HasSendWaiters() const noexcept
    {
        return send_wait_queue_.HasWaiters();
    }

    /* Recv arena. Returns the global recv page index and its page address. */
    bool AllocateRecvBuf(uint32_t &index, void *&page) noexcept;
    uint32_t AllocateRecvBufs(uint32_t indices[], void *pages[], uint32_t count) noexcept;
    void FreeRecvBuf(uint32_t index) noexcept;
    void *ResolveRecvBuf(uint32_t index) const noexcept;
    uint32_t GetRecvBufCount() const noexcept;
    uint32_t GetFreeRecvBufCount() const noexcept;

    uint32_t GetPageSize() const noexcept;
    void *GetSendBufStartAddr() const noexcept;
    void *GetRecvBufStartAddr() const noexcept;
    const UrmaIoBufferPoolPtr &GetIoBufPool() const noexcept;

    friend std::ostream &operator<<(std::ostream &os, const IntermediateBufPool &pool);

private:
    void UnInitInner() noexcept;

    /* Send-waiter grant plumbing (defined in the cpp; as a nested struct it may touch
     * the private allocator below). */
    struct SendBufGrantPolicy;
    /* Allocate/Free twins of the public path without the ERR log (a lost grant race is
     * expected contention, not an error) and without the waiter pump (the caller already
     * holds the queue spinlock - pumping would self-deadlock on the non-recursive lock). */
    bool AllocateSendBufQuiet(uint32_t &index, void *&page) noexcept;
    void ReturnSendBufQuiet(uint32_t index) noexcept;

private:
    UrmaIoBufferPoolPtr io_buf_pool_{nullptr};
    uint64_t page_size_{0};
    uintptr_t send_buf_base_addr_{0};
    uintptr_t recv_buf_base_addr_{0};
    uint64_t send_arena_reserved_{0};
    uint64_t recv_arena_reserved_{0};
    allocator::StaticFixedAllocator send_buf_allocator_;
    allocator::StaticFixedAllocator recv_buf_allocator_;
    mutable std::mutex mutex_;
    bool inited_{false};
    /* Send-waiter queue of the shared conn-buf backpressure path. Never touched by the
     * recv arena; nodes belong to sockets (teardown unlinks them). */
    WaitQueue send_wait_queue_;
};

struct IntermediateBufPool::SendBufGrantPolicy {
    IntermediateBufPool *pool;

    bool TryGrant(WaitNode *head)
    {
        uint32_t index = 0;
        void *page = nullptr;
        if (UNLIKELY(!pool->AllocateSendBufQuiet(index, page))) {
            /* I4 grant race lost: the page was taken by a concurrent acquire between the
             * release and this grant. Keep the head queued; the next freed page retries
             * it first (head-of-line priority). */
            UBS_VLOG_TRACE("send wait grant race lost, freed page taken by a concurrent acquire");
            return false;
        }
        uint32_t expected = WAIT_QUEUE_SINK_EMPTY;
        if (UNLIKELY(!head->grant_sink->compare_exchange_strong(expected, index, std::memory_order_release,
                                                                std::memory_order_relaxed))) {
            /* Defensive: a queued head must own an empty sink. An occupied sink means a
             * protocol violation (double grant or unconsumed re-registration). Return the
             * page WITHOUT pumping - pumping from here re-enters the queue spinlock and
             * self-deadlocks; the next release event pumps anyway. */
            pool->ReturnSendBufQuiet(index);
            return false;
        }
        return true;
    }
};

ALWAYS_INLINE bool IntermediateBufPool::AllocateSendBufQuiet(uint32_t &index, void *&page) noexcept
{
    if (UNLIKELY(page_size_ == 0) || UNLIKELY(!inited_)) {
        return false;
    }
    uintptr_t address = 0;
    if (UNLIKELY(!send_buf_allocator_.TcAllocate(address) || address == 0)) {
        return false;
    }
    index = static_cast<uint32_t>((address - send_buf_base_addr_) / page_size_);
    page = reinterpret_cast<void *>(address);
    return true;
}

ALWAYS_INLINE void IntermediateBufPool::ReturnSendBufQuiet(uint32_t index) noexcept
{
    if (UNLIKELY(!inited_ || index >= GetSendBufCount())) {
        return;
    }
    const uintptr_t address = send_buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_;
    send_buf_allocator_.TcFree(address);
}

ALWAYS_INLINE void IntermediateBufPool::FreeSendBuf(uint32_t index) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return;
    }
    if (UNLIKELY(index >= GetSendBufCount())) {
        UBS_VLOG_ERR("Invalid send buf index(%u) for free", index);
        return;
    }
    const uintptr_t address = send_buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_;
    send_buf_allocator_.TcFree(address);
    /* Release-event trigger (trigger point 1): grant the freed page to the queue head.
     * No waiters -> HasWaiters fast path, zero cost. */
    SendBufGrantPolicy grant_policy{this};
    send_wait_queue_.OnRelease(grant_policy);
}

ALWAYS_INLINE bool IntermediateBufPool::UnregisterSendWaiter(WaitNode *node) noexcept
{
    /* Idempotent: a concurrently completed grant has already unlinked the node. */
    return send_wait_queue_.Unlink(node);
}

ALWAYS_INLINE void *IntermediateBufPool::ResolveSendBuf(uint32_t index) const noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return nullptr;
    }
    return reinterpret_cast<void *>(send_buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_);
}

ALWAYS_INLINE void *IntermediateBufPool::ResolveRecvBuf(uint32_t index) const noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return nullptr;
    }
    return reinterpret_cast<void *>(recv_buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_);
}

ALWAYS_INLINE void IntermediateBufPool::FreeRecvBuf(uint32_t index) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Intermediate buf pool is not initialized");
        return;
    }
    uintptr_t address = recv_buf_base_addr_ + static_cast<uintptr_t>(index) * page_size_;
    recv_buf_allocator_.GcFree(&address, 1);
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

ALWAYS_INLINE uint32_t IntermediateBufPool::GetSendBufCount() const noexcept
{
    return send_buf_allocator_.GetBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetFreeSendBufCount() const noexcept
{
    return send_buf_allocator_.FreeBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetRecvBufCount() const noexcept
{
    return recv_buf_allocator_.GetBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetFreeRecvBufCount() const noexcept
{
    return recv_buf_allocator_.FreeBlockCount();
}

ALWAYS_INLINE uint32_t IntermediateBufPool::GetPageSize() const noexcept
{
    return page_size_;
}

ALWAYS_INLINE void *IntermediateBufPool::GetSendBufStartAddr() const noexcept
{
    return reinterpret_cast<void *>(send_buf_base_addr_);
}

ALWAYS_INLINE void *IntermediateBufPool::GetRecvBufStartAddr() const noexcept
{
    return reinterpret_cast<void *>(recv_buf_base_addr_);
}

ALWAYS_INLINE const UrmaIoBufferPoolPtr &IntermediateBufPool::GetIoBufPool() const noexcept
{
    return io_buf_pool_;
}

ALWAYS_INLINE std::ostream &operator<<(std::ostream &os, const IntermediateBufPool &pool)
{
    os << "IntermediateBufPool [inited: " << (pool.inited_ ? 1 : 0) << ", page_size: " << pool.page_size_
       << ", send_base: " << std::hex << pool.send_buf_base_addr_ << ", recv_base: " << pool.recv_buf_base_addr_
       << std::dec << ", io_buf_pool: " << (pool.io_buf_pool_.Get() == nullptr ? 0 : 1) << "]";
    return os;
}

using IntermediateBufPoolPtr = Ref<IntermediateBufPool>;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_INTER_BUF_POOL_H

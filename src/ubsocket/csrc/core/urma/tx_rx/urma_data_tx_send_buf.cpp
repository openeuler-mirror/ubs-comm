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
#include "urma_data_tx_send_buf.h"

#include <new>
#include <unordered_set>
#include <vector>

#include "csrc/common/ubsocket_spin_lock.h"
#include "urma_inter_buf_pool.h"
#include "urma_setting.h"
#include "urma_socket.h"
#include "urma_wait_queue.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

/* Dedicated send buffer provider (dedicate conn-buf mode). The socket owns the send ring. */
class DedicatedSendBufProvider : public SendBufProvider {
public:
    explicit DedicatedSendBufProvider(UrmaSocket &sock) noexcept : sock_(&sock) {}

    bool Acquire(uint32_t minSize, uint32_t maxSize, SendBufRef &ref) noexcept override
    {
        if (UNLIKELY(sock_ == nullptr || minSize == 0 || maxSize < minSize)) {
            return false;
        }

        if (UNLIKELY(sock_->SendBuf() == nullptr)) {
            return false;
        }

        uint64_t offset = 0;
        uint64_t size = 0;
        if (minSize == maxSize) {
            if (UNLIKELY(!sock_->SendBuf()->Allocate(minSize, offset))) {
                return false;
            }
            size = minSize;
        } else {
            size = sock_->SendBuf()->Allocate(minSize, maxSize, offset);
            if (UNLIKELY(size < minSize)) {
                return false;
            }
        }

        ref.addr = reinterpret_cast<uint8_t *>(sock_->SendBufAddr() + offset);
        ref.seg = sock_->SendSeg();
        ref.buf_id = offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
        ref.size = static_cast<uint32_t>(size);
        return true;
    }

    void Release(uint64_t buf_id, uint32_t size) noexcept override
    {
        if (UNLIKELY(sock_ == nullptr)) {
            return;
        }

        if (UNLIKELY(sock_->SendBuf() == nullptr)) {
            return;
        }
        sock_->SendBuf()->DeferRelease(buf_id * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT, size);
    }

    AckSlot ResolveAck(uint64_t buf_id) noexcept override
    {
        AckSlot slot;
        if (UNLIKELY(sock_ == nullptr)) {
            return slot;
        }

        if (UNLIKELY(sock_->SendBuf() == nullptr || sock_->SendBufAddr() == 0)) {
            return slot;
        }

        const uint64_t offset = buf_id * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
        if (UNLIKELY(offset + sizeof(UrmaCtrlMessage) > sock_->SendBuf()->Capacity())) {
            return slot;
        }

        auto *head = reinterpret_cast<UrmaMessageHead *>(sock_->SendBufAddr() + offset);
        slot.head = head;
        slot.buf_id = buf_id;
        slot.message_size = head->message_size;
        return slot;
    }

    void ReleaseOnAck(const AckSlot &slot) noexcept override
    {
        if (UNLIKELY(sock_ == nullptr || slot.message_size == 0)) {
            return;
        }

        if (UNLIKELY(sock_->SendBuf() == nullptr)) {
            return;
        }
        sock_->SendBuf()->Release(slot.buf_id * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT, slot.message_size);
    }

    bool Writable() const noexcept override
    {
        if (UNLIKELY(sock_ == nullptr)) {
            return false;
        }

        if (UNLIKELY(sock_->SendBuf() == nullptr)) {
            return false;
        }
        return sock_->SendBuf()->Available() >= UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    }

    void OnSocketClose(InFlightReleaseSink &sink) noexcept override
    {
        (void)sink;
        /* The socket teardown path already walks the ring in-flight window; nothing to do here. */
    }

private:
    UrmaSocket *sock_{nullptr};
};

struct SocketWakeRef {
    UrmaSocketPtr sock;

    explicit SocketWakeRef(UrmaSocket *s) noexcept : sock(s) {}

    static void Thunk(void *p) noexcept
    {
        auto *holder = static_cast<SocketWakeRef *>(p);
        holder->sock->NotifyWritable();
        delete holder;
    }
};

/* Shared conn-buf send buffer backed by the global arena. */
class SharedConnBufSendBufProvider : public SendBufProvider {
public:
    SharedConnBufSendBufProvider(UrmaSocket &sock, IntermediateBufPool &pool) noexcept : sock_(&sock), pool_(&pool)
    {
        /* The queue publishes granted page indices through node.grant_sink. Without this
         * wiring the first grant after a send-arena exhaustion dereferences a null sink. */
        node.grant_sink = &sink;
    }

    bool Acquire(uint32_t minSize, uint32_t maxSize, SendBufRef &ref) noexcept override
    {
        if (UNLIKELY(sock_ == nullptr || pool_ == nullptr || minSize == 0 || maxSize < minSize)) {
            return false;
        }
        /* Shared conn-buf always hands out one full conn-buf page. */
        if (UNLIKELY(minSize > pool_->GetPageSize() || maxSize < pool_->GetPageSize())) {
            return false;
        }

        const uint32_t sink_value = sink.load(std::memory_order_acquire);
        if (UNLIKELY(sink_value != WAIT_QUEUE_SINK_EMPTY)) {
            const uint32_t granted = sink.exchange(WAIT_QUEUE_SINK_EMPTY, std::memory_order_acq_rel);
            if (granted != WAIT_QUEUE_SINK_EMPTY) {
                return FillSendBufRef(granted, ref);
            }
        }

        if (UNLIKELY(node.in_queue.load(std::memory_order_relaxed))) {
            return false;
        }

        uint32_t index = 0;
        void *page = nullptr;
        if (LIKELY(pool_->AllocateBuf(BufDirection::SEND, index, page))) {
            return FillSendBufRef(index, ref);
        }

        node.wake_cb = &SocketWakeRef::Thunk;
        auto *holder = new (std::nothrow) SocketWakeRef(sock_);
        if (UNLIKELY(holder == nullptr)) {
            return false;
        }
        node.wake_ctx = holder;
        if (UNLIKELY(!pool_->RegisterWaiter(&node))) {
            delete holder;
            node.wake_ctx = nullptr;
            node.wake_cb = nullptr;
        }
        return false;
    }

    void Release(uint64_t buf_id, uint32_t size) noexcept override
    {
        (void)size;
        if (UNLIKELY(pool_ == nullptr)) {
            return;
        }
        bool released = false;
        {
            SpinLockGuard guard(in_flight_lock_);
            released = in_flight_.erase(static_cast<uint32_t>(buf_id)) != 0;
        }
        if (released) {
            pool_->FreeBuf(BufDirection::SEND, static_cast<uint32_t>(buf_id));
        }
    }

    AckSlot ResolveAck(uint64_t buf_id) noexcept override
    {
        AckSlot slot;
        if (UNLIKELY(pool_ == nullptr)) {
            UBS_VLOG_ERR("Cannot resolve shared conn-buf ACK: invalid provider context, buf_id=%llu",
                         static_cast<unsigned long long>(buf_id));
            return slot;
        }
        const uint32_t page_count = pool_->GetBufCount();
        if (UNLIKELY(buf_id >= page_count)) {
            UBS_VLOG_ERR("Shared conn-buf ACK index(%llu) is out of range (send page count=%u)",
                         static_cast<unsigned long long>(buf_id), page_count);
            return slot;
        }
        auto *head = static_cast<UrmaMessageHead *>(pool_->ResolveBuf(static_cast<uint32_t>(buf_id)));
        if (UNLIKELY(head == nullptr)) {
            return slot;
        }
        slot.head = head;
        slot.buf_id = buf_id;
        slot.message_size = head->message_size;
        return slot;
    }

    void ReleaseOnAck(const AckSlot &slot) noexcept override
    {
        if (UNLIKELY(pool_ == nullptr)) {
            return;
        }
        bool released = false;
        {
            SpinLockGuard guard(in_flight_lock_);
            released = in_flight_.erase(static_cast<uint32_t>(slot.buf_id)) != 0;
        }
        if (released) {
            pool_->FreeBuf(BufDirection::SEND, static_cast<uint32_t>(slot.buf_id));
        }
    }

    bool Writable() const noexcept override
    {
        if (UNLIKELY(pool_ == nullptr)) {
            return false;
        }
        if (sink.load(std::memory_order_relaxed) != WAIT_QUEUE_SINK_EMPTY) {
            return true;
        }
        return !pool_->HasWaiters() && pool_->GetFreeBufCount() > 0 && pool_->SendQuotaAvailable();
    }

    void OnSocketClose(InFlightReleaseSink &sinkRef) noexcept override
    {
        if (UNLIKELY(pool_ == nullptr)) {
            return;
        }
        if (pool_->UnregisterWaiter(&node)) {
            delete static_cast<SocketWakeRef *>(node.wake_ctx);
            node.wake_ctx = nullptr;
            node.wake_cb = nullptr;
        }
        const uint32_t granted = sink.exchange(WAIT_QUEUE_SINK_EMPTY, std::memory_order_acq_rel);
        if (granted != WAIT_QUEUE_SINK_EMPTY) {
            pool_->FreeBuf(BufDirection::SEND, granted);
        }
        std::vector<uint32_t> pending;
        {
            SpinLockGuard guard(in_flight_lock_);
            pending.assign(in_flight_.begin(), in_flight_.end());
            in_flight_.clear();
        }
        for (auto index : pending) {
            auto *head = static_cast<UrmaMessageHead *>(pool_->ResolveBuf(index));
            if (head != nullptr && sinkRef.release != nullptr) {
                sinkRef.release(sinkRef.ctx, head);
            }
            pool_->FreeBuf(BufDirection::SEND, index);
        }
    }

    void CancelWait() noexcept override
    {
        if (UNLIKELY(pool_ == nullptr)) {
            return;
        }
        /* Unlink true: we removed a queued node, so no grant will fire and the holder is ours.
         * Unlink false: never queued, or the grant path already unlinked it and its thunk owns
         * the holder (wake + delete outside the queue lock) - do not double free. */
        if (pool_->UnregisterWaiter(&node)) {
            delete static_cast<SocketWakeRef *>(node.wake_ctx);
            node.wake_ctx = nullptr;
            node.wake_cb = nullptr;
        }
    }

private:
    ALWAYS_INLINE bool FillSendBufRef(uint32_t index, SendBufRef &ref) noexcept
    {
        auto *page = pool_->ResolveBuf(index);
        auto *seg = pool_->GetIoBufPool()->get_local_target_seg(sock_->GetContext(), reinterpret_cast<uintptr_t>(page));
        if (UNLIKELY(seg == nullptr)) {
            pool_->FreeBuf(BufDirection::SEND, index);
            return false;
        }
        {
            SpinLockGuard guard(in_flight_lock_);
            in_flight_.insert(index);
        }
        ref.addr = static_cast<uint8_t *>(page);
        ref.seg = seg;
        ref.buf_id = index;
        ref.size = pool_->GetPageSize();
        return true;
    }

    UrmaSocket *sock_{nullptr};
    IntermediateBufPool *pool_{nullptr};
    /* in_flight_ is written on every shared conn-buf acquire (sender side) and erased on every
     * ACK release (poller side). Critical sections hold only a single hash insert/erase with no
     * blocking call inside, so a userspace TAS spinlock avoids the mutex futex-wait detour. */
    SpinLock in_flight_lock_;
    std::unordered_set<uint32_t> in_flight_;
    WaitNode node;
    std::atomic<uint32_t> sink{WAIT_QUEUE_SINK_EMPTY};
};

} // namespace

std::unique_ptr<SendBufProvider> CreateDedicatedSendBufProvider(UrmaSocket &sock) noexcept
{
    return std::unique_ptr<SendBufProvider>(new (std::nothrow) DedicatedSendBufProvider(sock));
}

std::unique_ptr<SendBufProvider> CreateSharedConnBufSendBufProvider(UrmaSocket &sock,
                                                                    IntermediateBufPool &pool) noexcept
{
    return std::unique_ptr<SendBufProvider>(new (std::nothrow) SharedConnBufSendBufProvider(sock, pool));
}

} // namespace urma
} // namespace ubs
} // namespace ock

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
#include "urma_data_rx_slot.h"

#include <cstdlib>
#include <new>

#include "urma_data_rx_ops.h"
#include "urma_setting.h"

namespace ock {
namespace ubs {
namespace urma {

SlotQueue *SlotQueue::Create() noexcept
{
    if (UrmaSetting::UBS_RX_QUEUE_TYPE == RxQueueType::ARRAY) {
        return new (std::nothrow) ArraySlotQueue();
    }
    return new (std::nothrow) ListSlotQueue();
}

/* ---- SlotQueue: slot content helpers and teardown shared by both layouts ---- */

void SlotQueue::ReleaseBlockInSlot(DataSlot &slot) noexcept
{
    auto block = slot.data_block;
    slot.data_block = nullptr;

    while (block != nullptr) {
        auto next = block->GetNext();
        block->DecRef();
        block = next;
    }
}

void SlotQueue::FcReleaseSlotChargeAndCtx(DataSlot &slot) noexcept
{
    /* Fast path: no charge booked (small in-band message) skips both RMWs. Plain loads suffice
     * because only retired slots get here and a racing batch-tail CQE claims with exchange(0). */
    if (slot.held.load(std::memory_order_relaxed) != 0 || slot.held_bytes.load(std::memory_order_relaxed) != 0) {
        const uint32_t held = slot.held.exchange(0, std::memory_order_acq_rel);
        const uint32_t heldBytes = slot.held_bytes.exchange(0, std::memory_order_acq_rel);
        /* COMPOSE chains carry a held marker but no charge (gated off at post time), so teardown
         * must not return RX credit for them. */
        if ((held > 0 || heldBytes > 0) && WriteImmData{slot.write_imm}.ubsocket.opcode != PRE_WRITE_COMPOSE) {
            UrmaFcRxCreditLimiter::Instance().ReleaseCredit(held, heldBytes);
        }
    }
    delete slot.wr_ctx;
    slot.wr_ctx = nullptr;
}

void SlotQueue::ReleaseSlot(DataSlot &slot) noexcept
{
    /* Already vacant. Also keeps write_imm == 0 (a claimed but never published slot) from being
     * mistaken for a shared page id. */
    if (slot.seq_no == INVALID_SEQ) {
        return;
    }
    const uint64_t write_imm = slot.write_imm;
    ReleaseBlockInSlot(slot);
    /* Failure-path teardown fallback: the slot may still hold SQ batch credits and an unposted WR chain. */
    FcReleaseSlotChargeAndCtx(slot);
    /* Back to the defaults of a freshly claimed slot. */
    slot.write_imm = 0;
    slot.start_read_time = 0;
    slot.next_post = 0;
    slot.seq_no = INVALID_SEQ;
    /* Publishes the reset fields: from here on the slot may be claimed for another sequence. */
    slot.rx_state.store(URMA_RX_STS_IDLE, std::memory_order_release);
    if (write_imm != 0) {
        owner_->ReleaseSharedInlinePage(write_imm);
    }
}

/* ---- ArraySlotQueue: entries are claimed and vacated in place ---- */

int ArraySlotQueue::Init() noexcept
{
    /* Entry count: the smallest power of two that covers the in-flight window. Delivery caps the
     * window at count_, so a setting raised after this connection was created can never map two
     * in-flight sequences onto one entry. */
    uint64_t count = 1;
    while (count < static_cast<uint64_t>(UrmaSetting::UBS_RX_MAX_IN_FLIGHT)) {
        count <<= 1;
    }
    void *raw = nullptr;
    const int ret = posix_memalign(&raw, 64, static_cast<size_t>(count) * sizeof(DataSlot));
    if (UNLIKELY(ret != 0)) {
        return ret;
    }
    slots_ = static_cast<DataSlot *>(raw);
    count_ = count;
    mask_ = count - 1;
    for (uint64_t i = 0; i < count_; ++i) {
        new (static_cast<void *>(slots_ + i)) DataSlot();
    }
    return 0;
}

ArraySlotQueue::~ArraySlotQueue()
{
    /* ReleaseAllSlots() has already vacated every slot, so only the storage is left. */
    if (slots_ != nullptr) {
        std::free(slots_);
    }
}

DataSlot *ArraySlotQueue::Find(uint64_t seq_no) noexcept
{
    if (UNLIKELY(slots_ == nullptr)) {
        return nullptr;
    }
    DataSlot &slot = slots_[seq_no & mask_];
    /* The state is loaded first: its release store publishes seq_no and the rest of the slot. */
    if (slot.rx_state.load(std::memory_order_acquire) == URMA_RX_STS_IDLE || slot.seq_no != seq_no) {
        return nullptr;
    }
    return &slot;
}

DataSlot *ArraySlotQueue::Insert(uint64_t seq_no) noexcept
{
    if (UNLIKELY(slots_ == nullptr)) {
        return nullptr;
    }
    DataSlot &slot = slots_[seq_no & mask_];
    if (slot.rx_state.load(std::memory_order_acquire) != URMA_RX_STS_IDLE) {
        /* Either a duplicate delivery of this sequence (handed back as is, the caller reports it)
         * or an entry the window bound should have kept free for its own sequence. */
        return slot.seq_no == seq_no ? &slot : nullptr;
    }
    /* A vacated entry is already back to its defaults, so only the sequence needs to be set. */
    slot.seq_no = seq_no;
    return &slot;
}

DataSlot *ArraySlotQueue::FindParked(uint64_t from_seq) noexcept
{
    for (uint64_t k = 0; k < count_; ++k) {
        DataSlot &slot = slots_[(from_seq + k) & mask_];
        if (slot.rx_state.load(std::memory_order_acquire) == URMA_RX_STS_PARKED) {
            return &slot;
        }
    }
    return nullptr;
}

bool ArraySlotQueue::Retire(DataSlot &slot) noexcept
{
    /* An entry is vacated in place, so there is no head to check: the caller has already made sure
     * that the slot is the one at the consume cursor. */
    ReleaseSlot(slot);
    return true;
}

void ArraySlotQueue::Remove(DataSlot &slot) noexcept
{
    ReleaseSlot(slot);
}

void ArraySlotQueue::ReleaseAll() noexcept
{
    for (uint64_t i = 0; i < count_; ++i) {
        ReleaseSlot(slots_[i]);
    }
}

/* ---- ListSlotQueue: pooled nodes kept in ascending seq_no order ---- */

int ListSlotQueue::Init() noexcept
{
    (void)pthread_spin_init(&lock_, PTHREAD_PROCESS_PRIVATE);
    return 0;
}

ListSlotQueue::~ListSlotQueue()
{
    (void)pthread_spin_destroy(&lock_);
}

/* Every operation below holds the lock only while it reads or modifies the chains. ReleaseSlot() is
 * always called with the lock released, so it never runs under the spinlock. */

DataSlot *ListSlotQueue::Find(uint64_t seq_no) noexcept
{
    LockGuard guard(lock_);
    DataSlot *node = FindOnChain(seq_no);
    /* A claimed node (inserted, not published yet) is invisible, as in the array layout. */
    if (node == nullptr || node->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_IDLE) {
        return nullptr;
    }
    return node;
}

DataSlot *ListSlotQueue::Insert(uint64_t seq_no) noexcept
{
    /* Lookup and insert share one critical section, so a sequence is never put on the chain twice
     * and a vacated node is handed out to one caller only. */
    LockGuard guard(lock_);
    DataSlot *node = FindOnChain(seq_no);
    if (node != nullptr) {
        return node;
    }
    node = free_head_;
    if (node != nullptr) {
        free_head_ = node->next;
        if (free_head_ == nullptr) {
            free_tail_ = nullptr;
        }
    } else {
        /* Allocating under the lock keeps the insert atomic. This only runs while the number of
         * sequences in flight at the same time reaches a new peak for the connection. */
        void *mem = UrmaDataSlotPool::Instance().Allocate();
        if (UNLIKELY(mem == nullptr)) {
            return nullptr;
        }
        node = new (mem) DataSlot();
    }
    /* A vacated node is already back to its defaults, as a vacated array entry is, so only the
     * sequence needs to be set. */
    node->seq_no = seq_no;
    InsertOnChain(*node);
    return node;
}

DataSlot *ListSlotQueue::FindParked(uint64_t) noexcept
{
    LockGuard guard(lock_);
    for (DataSlot *node = head_; node != nullptr; node = node->next) {
        if (node->rx_state.load(std::memory_order_acquire) == URMA_RX_STS_PARKED) {
            return node;
        }
    }
    return nullptr;
}

bool ListSlotQueue::Retire(DataSlot &slot) noexcept
{
    {
        LockGuard guard(lock_);
        /* The chain is consumed in sequence order, so a slot that is no longer the head was
         * already taken out by Remove(). */
        if (head_ != &slot) {
            return false;
        }
        head_ = slot.next;
        if (tail_ == &slot) {
            tail_ = nullptr;
        }
    }
    /* Unlinked first: no lookup reaches the node while it is torn down. */
    ReleaseSlot(slot);
    PushFree(slot);
    return true;
}

void ListSlotQueue::Remove(DataSlot &slot) noexcept
{
    {
        LockGuard guard(lock_);
        DataSlot *prev = nullptr;
        DataSlot *cur = head_;
        while (cur != nullptr && cur != &slot) {
            prev = cur;
            cur = cur->next;
        }
        if (cur == nullptr) {
            /* Not in flight any more, so it has been vacated already (or Retire() is doing so). */
            return;
        }
        if (prev == nullptr) {
            head_ = slot.next;
        } else {
            prev->next = slot.next;
        }
        if (tail_ == &slot) {
            tail_ = prev;
        }
    }
    ReleaseSlot(slot);
    PushFree(slot);
}

void ListSlotQueue::ReleaseAll() noexcept
{
    DataSlot *node = DetachAll();
    while (node != nullptr) {
        DataSlot *next = node->next;
        ReleaseSlot(*node);
        Recycle(*node);
        node = next;
    }
}

/* ---- chain helpers; the caller holds the lock ---- */

DataSlot *ListSlotQueue::FindOnChain(uint64_t seq_no) noexcept
{
    for (DataSlot *node = head_; node != nullptr; node = node->next) {
        /* Ascending seq_no, so the search stops at the first larger sequence. */
        if (node->seq_no >= seq_no) {
            return node->seq_no == seq_no ? node : nullptr;
        }
    }
    return nullptr;
}

void ListSlotQueue::InsertOnChain(DataSlot &node) noexcept
{
    DataSlot *prev = nullptr;
    DataSlot *cur = head_;
    while (cur != nullptr && cur->seq_no < node.seq_no) {
        prev = cur;
        cur = cur->next;
    }
    node.next = cur;
    if (prev == nullptr) {
        head_ = &node;
    } else {
        prev->next = &node;
    }
    if (cur == nullptr) {
        tail_ = &node;
    }
}

/* ---- helpers that lock themselves ---- */

void ListSlotQueue::PushFree(DataSlot &node) noexcept
{
    LockGuard guard(lock_);
    /* Taken again from the head, appended at the tail: the node vacated first is reused first. */
    node.next = nullptr;
    if (free_tail_ == nullptr) {
        free_head_ = &node;
    } else {
        free_tail_->next = &node;
    }
    free_tail_ = &node;
}

DataSlot *ListSlotQueue::DetachAll() noexcept
{
    LockGuard guard(lock_);
    /* The in-flight chain followed by the free chain: every node of this connection except one
     * that is being vacated right now. */
    DataSlot *nodes = head_;
    if (tail_ != nullptr) {
        tail_->next = free_head_;
    } else {
        nodes = free_head_;
    }
    head_ = nullptr;
    tail_ = nullptr;
    free_head_ = nullptr;
    free_tail_ = nullptr;
    return nodes;
}

void ListSlotQueue::Recycle(DataSlot &node) noexcept
{
    node.~DataSlot();
    UrmaDataSlotPool::Instance().Free(&node);
}

} // namespace urma
} // namespace ubs
} // namespace ock

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "common/ubsocket_memory_budget.h"

#include <cstdlib>
#include <limits>
#include <new>

#include "under_api/dl_umq_api.h"

namespace ock {
namespace ubs {
namespace {
constexpr uint64_t TX_WAKE_THRESHOLD_BYTES = 512ULL * 1024;

bool CanAddWithinLimit(uint64_t current, uint64_t add, uint64_t limit)
{
    return add <= std::numeric_limits<uint64_t>::max() - current &&
           (limit == 0 || (current <= limit && add <= limit - current));
}
} // namespace

MemoryBudget::MemoryBudget(uint64_t tx_limit, uint64_t rx_limit)
    : tx_limit_bytes_(tx_limit), rx_limit_bytes_(rx_limit)
{
}
std::shared_ptr<MemoryBudget> MemoryBudget::Create(uint64_t tx_limit, uint64_t rx_limit)
{
    try {
        return std::make_shared<MemoryBudget>(tx_limit, rx_limit);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}
MemoryAdmission MemoryBudget::TryChargeTx(uint64_t bytes)
{
    if (bytes == 0 || (tx_limit_bytes_ != 0 && bytes > tx_limit_bytes_)) {
        return MemoryAdmission::OVERSIZE;
    }
    uint64_t used = tx_pinned_bytes_.load(std::memory_order_seq_cst);
    for (;;) {
        if (!CanAddWithinLimit(used, bytes, tx_limit_bytes_)) {
            tx_waiting_.store(true, std::memory_order_seq_cst);
            // Register BEFORE rechecking. Together with UnchargeTx's decrement-before-load,
            // seq_cst prevents both sides from missing each other's update on different atomics.
            used = tx_pinned_bytes_.load(std::memory_order_seq_cst);
            if (!CanAddWithinLimit(used, bytes, tx_limit_bytes_)) {
                return MemoryAdmission::WAIT;
            }
        }

        if (tx_pinned_bytes_.compare_exchange_weak(used, used + bytes, std::memory_order_seq_cst)) {
            return MemoryAdmission::ACCEPTED;
        }
        // CAS failure updates used; recheck quota before retrying.
    }
}
bool MemoryBudget::UnchargeTx(uint64_t bytes, bool &notify_writable)
{
    notify_writable = false;
    uint64_t used = tx_pinned_bytes_.load(std::memory_order_seq_cst);
    do {
        if (used < bytes) {
            return false;
        }
    } while (!tx_pinned_bytes_.compare_exchange_weak(used, used - bytes, std::memory_order_seq_cst));

    // Check whether to notify the upper layer of writability.
    const uint64_t threshold = tx_limit_bytes_ < TX_WAKE_THRESHOLD_BYTES ? tx_limit_bytes_ : TX_WAKE_THRESHOLD_BYTES;
    if (tx_limit_bytes_ != 0 && tx_waiting_.load(std::memory_order_seq_cst) &&
        CanAddWithinLimit(tx_pinned_bytes_.load(std::memory_order_seq_cst), threshold, tx_limit_bytes_)) {
        // Check on every release, including when free quota was already above the watermark.
        // A racing sender may consume the room; a failed retry registers a waiter again.
        notify_writable = tx_waiting_.exchange(false, std::memory_order_seq_cst);
    }
    return true;
}
MemoryAdmission MemoryBudget::CheckRxAdmission(uint64_t payload) const
{
    if (payload == 0 || (rx_limit_bytes_ != 0 && payload > rx_limit_bytes_)) {
        return MemoryAdmission::OVERSIZE;
    }
    return CanAddWithinLimit(RxLiveBytes(), payload, rx_limit_bytes_) ? MemoryAdmission::ACCEPTED : MemoryAdmission::WAIT;
}
bool MemoryBudget::ChargeRx(uint64_t bytes)
{
    uint64_t used = rx_live_bytes_.load(std::memory_order_relaxed);
    for (;;) {
        // Admission checked the payload limit; actual allocation only needs overflow protection.
        if (!CanAddWithinLimit(used, bytes, 0)) {
            return false;
        }

        if (rx_live_bytes_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed)) {
            return true;
        }
        // CAS failure updates used; recheck overflow before retrying.
    }
}
bool MemoryBudget::UnchargeRx(uint64_t bytes)
{
    uint64_t used = RxLiveBytes();
    do {
        if (used < bytes) {
            return false;
        }
    } while (!rx_live_bytes_.compare_exchange_weak(used, used - bytes, std::memory_order_relaxed,
                                                   std::memory_order_relaxed));
    return true;
}
void ReleaseRxCharge(const std::shared_ptr<MemoryBudget> &budget, umq_buf_t *buf)
{
    if (!HasRxCharge(buf)) {
        return;
    }
    if (budget == nullptr || !budget->UnchargeRx(buf->buf_size)) {
        UBS_VLOG_ERR("RX charge invariant failed, qbuf: %p, bytes: %u, budget: %p\n", buf, buf->buf_size, budget.get());
    }
    ClearRxCharged(buf);
}
void DiscardRxChain(const std::shared_ptr<MemoryBudget> &budget, umq_buf_t *head)
{
    while (head != nullptr) {
        if (head->alloc_state == 0) {
            UBS_VLOG_WARN("RX discard skipped freed qbuf: %p\n", head);
            return; // qbuf_next may already be pool free-list metadata.
        }
        auto *next = head->qbuf_next;
        head->qbuf_next = nullptr;
        ReleaseRxCharge(budget, head);
        UmqApi::umq_buf_free(head);
        head = next;
    }
}
} // namespace ubs
} // namespace ock

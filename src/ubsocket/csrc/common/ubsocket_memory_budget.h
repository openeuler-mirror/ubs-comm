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

#ifndef UBS_COMM_MEMORY_BUDGET_H
#define UBS_COMM_MEMORY_BUDGET_H

#include <atomic>
#include <cstdint>
#include <memory>

#include "umq_types.h"

namespace ock {
namespace ubs {

enum class MemoryAdmission
{
    ACCEPTED,
    WAIT,
    OVERSIZE
};

/* Retained by READ contexts, receive queues and caches independently of fd reuse. */
class MemoryBudget {
public:
    static std::shared_ptr<MemoryBudget> Create(uint64_t tx_limit, uint64_t rx_limit);
    MemoryBudget(uint64_t tx_limit, uint64_t rx_limit);
    MemoryAdmission TryChargeTx(uint64_t bytes);
    // Return whether accounting succeeded. Always initialize notify_writable; true requests a writable notification.
    bool UnchargeTx(uint64_t bytes, bool &notify_writable);
    // Checks quota without reserving it. The unified poll runner serializes precheck/allocation/ChargeRx.
    MemoryAdmission CheckRxAdmission(uint64_t payload) const;
    // Only that runner may add; other threads may release. Actual cost may exceed the payload precheck.
    bool ChargeRx(uint64_t bytes);
    // Return whether accounting succeeded.
    bool UnchargeRx(uint64_t bytes);
    uint64_t RxLiveBytes() const
    {
        return rx_live_bytes_.load(std::memory_order_relaxed);
    }

private:
    const uint64_t tx_limit_bytes_;
    // Sum of Block::cap per reserved/pinned segment, without Block deduplication.
    std::atomic<uint64_t> tx_pinned_bytes_{0};
    // A sender is waiting for TX quota to recover to the notification watermark.
    std::atomic<bool> tx_waiting_{false};

    const uint64_t rx_limit_bytes_;
    // Actual READ target buf_size held by UBSocket, excluding blocks handed to bRPC.
    std::atomic<uint64_t> rx_live_bytes_{0};
};

// Header rsvd1, NOT umq_buf_pro_t::rsvd1 (the intrusive ready-queue link).
constexpr uint16_t UBS_RX_CHARGED_MASK = 1u;
inline bool HasRxCharge(const umq_buf_t *buf)
{
    return (buf->rsvd1 & UBS_RX_CHARGED_MASK) != 0;
}
inline void MarkRxCharged(umq_buf_t *buf)
{
    buf->rsvd1 |= UBS_RX_CHARGED_MASK;
}
inline void ClearRxCharged(umq_buf_t *buf)
{
    buf->rsvd1 &= static_cast<uint16_t>(~UBS_RX_CHARGED_MASK);
}
// Caller exclusively owns the node and supplies its original connection budget.
// An invalid ledger is fatal: silently freeing/handing off would hide lost accounting.
void ReleaseRxCharge(const std::shared_ptr<MemoryBudget> &budget, umq_buf_t *buf);
void DiscardRxChain(const std::shared_ptr<MemoryBudget> &budget, umq_buf_t *head);

} // namespace ubs
} // namespace ock
#endif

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
#ifndef UBS_COMM_URMA_FC_TX_CREDIT_H
#define UBS_COMM_URMA_FC_TX_CREDIT_H

#include <atomic>
#include <cstdint>

#include "urma_fc_common.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * One socket's share of the process-wide TX credit (UrmaFcTxCreditLimiter): the bytes it holds, what
 * idle reclaim already returned for it, the park time its writer holds, and its wait registration.
 * Embedded in every UrmaSocket.
 */
struct UrmaFcTxCredit {
    /* Idle reclaim ledger: credited by idle reclaim (using park demand) and consumed by
     * ACK/teardown before releasing to the pool, preventing double-release. */
    std::atomic<int32_t> reclaimedCredit{0};

    /* Bytes admitted from the TX pool, not yet ACKed/refunded/drained; the error path drains it in
     * one shot. */
    std::atomic<int32_t> inflightCredit{0};

    /* Park time of the registration this socket owns; 0: nothing pending. DataTxPlanExecutor reads
     * it once per gated batch and hands it back on the next park, which is how a woken writer that
     * lost the freed bytes keeps its queue position (UrmaFcTxCreditLimiter::ParkSocket). */
    std::atomic<uint64_t> heldParkTime{0};

    /* Wait registration. Only UrmaFcTxCreditLimiter changes it, under its own mutex; the socket
     * unregisters it before its memory goes away. */
    UrmaTxCreditWaiter waiter;

    /* Error-CQE / connection-break: return the in-flight credit so parked writers resume. Must not
     * walk pages/block_refs (races a live writer: free-list corruption / UAF); teardown reclaims
     * them. Idempotent via exchange(0). */
    void ReleaseInFlightTxCredit() noexcept;

    /* Return TX credit through the ledger: first consume any credit pre-released by idle reclaim,
     * then release the remainder to the pool. useShard=true uses the poller release shard (ACK
     * path); false releases directly (teardown path). */
    void ReleaseTxCreditWithLedger(uint64_t bytes, bool useShard) noexcept;

    /* Charge bookkeeping: track bytes admitted from the TX pool. */
    void IncreaseTxInflight(uint64_t bytes) noexcept
    {
        inflightCredit.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
    }

    /* Claim up to bytes of in-flight credit; returns the claimed amount (0 if already drained). */
    uint64_t DecreaseTxInflight(uint64_t bytes) noexcept;

    /* Idle reclaim: credit the ledger by the park demand, so later ACKs/teardown consume it
     * instead of double-releasing to the pool. */
    void ReclaimIdleCredit(uint64_t bytes) noexcept
    {
        reclaimedCredit.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
    }

    uint64_t HeldParkTime() const noexcept
    {
        return heldParkTime.load(std::memory_order_relaxed);
    }

    /* Writer-side transition, a compare_exchange from the park time the writer read, so that a value
     * published meanwhile by another writer of the same socket is never overwritten. Returns false,
     * value untouched, when the socket no longer holds heldParkTime. */
    bool CompareExchangeHeldParkTime(uint64_t heldParkTime, uint64_t newHeldParkTime) noexcept
    {
        uint64_t expected = heldParkTime;
        return this->heldParkTime.compare_exchange_strong(expected, newHeldParkTime, std::memory_order_relaxed,
                                                          std::memory_order_relaxed);
    }
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_CREDIT_H

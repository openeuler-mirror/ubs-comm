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
 * One socket's share of the process-wide TX credit (UrmaFcTxCreditLimiter): the bytes it holds, the
 * park time its writer holds, and its wait registration. Embedded in every UrmaSocket.
 */
struct UrmaFcTxCredit {
    /* Bytes admitted from the TX pool, not yet ACKed/refunded/drained; the error path drains it in
     * one shot. Only ever written after the pool covered the batch, so a drain returns bytes the
     * pool actually charged. */
    std::atomic<int32_t> inflightCredit{0};

    /* Park time of the registration this socket owns; 0: nothing pending. DataTxPlanExecutor reads
     * it once per gated batch and hands it back on the next park, which is how a woken writer that
     * lost the freed bytes keeps its queue position (UrmaFcTxCreditLimiter::ParkSocket). Instead of a
     * park time it holds kTxCreditIsolated once the ack timeout declared the peer dead and drained
     * the in-flight credit (IsolateTxCredit): the gate then denies without registering. */
    std::atomic<uint64_t> heldParkTime{0};

    /* Wait registration. Only UrmaFcTxCreditLimiter changes it, under its own mutex; the socket
     * unregisters it before its memory goes away. */
    UrmaTxCreditWaiter waiter;

    /* Error-CQE / connection-break: return the in-flight credit so parked writers resume. Must not
     * walk pages/block_refs (races a live writer: free-list corruption / UAF); teardown reclaims
     * them. Idempotent via exchange(0). */
    void ReleaseInFlightTxCredit() noexcept;

    /* Return TX credit to the pool; every byte was charged through TryReserveTxCredit first.
     * useShard=true uses the poller release shard (ACK path); false releases directly (teardown
     * path). */
    void ReleaseTxCredit(uint64_t bytes, bool useShard) noexcept;

    /* Charge bookkeeping: track bytes admitted from the TX pool. */
    void IncreaseTxInflight(uint64_t bytes) noexcept
    {
        inflightCredit.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
    }

    /* Reserve bytes of this socket's own share once the pool has covered the batch; the reservation
     * is the charge the ACK/error path later claims back, and every byte in the in-flight count
     * is thus pool-backed. Fails when TxCreditFitsShare says the share is short (perConnBytes
     * == 0 = no share) or when the socket is isolated. */
    bool TryReserveTxCredit(uint64_t bytes, uint64_t perConnBytes) noexcept;

    /* Read-only share check (racing): whether TryReserveTxCredit would take the batch right
     * now. The gate asks before it takes pool bytes, so a connection already at its share
     * never costs a pool round-trip (which would release again and run the wake scan). */
    bool FitsTxCredit(uint64_t bytes, uint64_t perConnBytes) const noexcept
    {
        const int32_t held = inflightCredit.load(std::memory_order_relaxed);
        return TxCreditFitsShare((held > 0) ? static_cast<uint64_t>(held) : 0ULL, bytes, perConnBytes);
    }

    /* Return credit this call owns: claim it from the ledger first, so a drain that already took
     * it (error path, isolation) returns nothing here and the pool never gets it twice. */
    void ReturnTxCredit(uint64_t bytes, bool useShard) noexcept;

    /* Claim up to bytes of in-flight credit; returns the claimed amount (0 if already drained). */
    uint64_t DecreaseTxInflight(uint64_t bytes) noexcept;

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

    /* Value of heldParkTime that is not a park time: park times count nanoseconds of a clock that
     * started at boot, far below this. */
    static constexpr uint64_t kTxCreditIsolated = UINT64_MAX;

    bool TxCreditIsolated() const noexcept
    {
        return HeldParkTime() == kTxCreditIsolated;
    }

    /* Whether the gate is on: the ACK/error paths skip their per-batch accounting while it is
     * off. Kept here so those paths do not reach for the limiter singleton. */
    bool TxCreditEnabled() const noexcept;

    /* ACK path: return one acked batch's payload bytes; does nothing while the gate is off. */
    void ReturnAckedTxCredit(uint64_t bytes, bool useShard) noexcept;

    /* Unregister this socket's wait registration (close/teardown): a parked writer can only be
     * woken through this fd, and the node lives in the socket. */
    void UnregisterWaiter() noexcept;

    /* The ack timeout broke this connection: mark the socket so the gate denies it without
     * registering, drop its wait registration, then return the in-flight credit like the error
     * path. The mark is set even when nothing is in flight: a writer that already passed the
     * EPIPE check must not charge a dead connection (no ack would ever return those bytes). */
    void IsolateTxCredit() noexcept;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_CREDIT_H

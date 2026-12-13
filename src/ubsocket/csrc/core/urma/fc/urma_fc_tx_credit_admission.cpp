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
#include "urma_fc_tx_credit_admission.h"

#include "common/ubsocket_logger.h"
#include "fc/urma_fc_tx_credit.h"
#include "fc/urma_fc_tx_credit_limiter.h"
#include "profiling/ubsocket_prof.h"
#include "tx_rx/urma_data_tx_plan.h"
#include "urma_setting.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

static_assert(static_cast<uint8_t>(TxBatchType::LARGE) == kTxCreditGatedBatchType,
              "the gate charges LARGE batches only; the constant must follow the enum");

namespace {

/* Rate-limit window for the TX flow-control logs: 10 minutes. */
constexpr uint64_t kFcLogIntervalNs = 600000000000ULL;

/* Fast path of one gated batch: the process pool first, then the socket's own share. The order
 * matters: every byte in the socket's in-flight count is then pool-backed, so an error-path drain
 * (or an isolation) can never give the pool bytes it did not charge. A share refusal - or a verdict
 * that landed after the entry check - gives the pool bytes back at once. */
uint64_t AcquireGatedCredit(UrmaFcTxCreditLimiter &limiter, UrmaSocket &socket, uint64_t charge,
                            uint64_t perConnBytes) noexcept
{
    if (!limiter.Enabled()) {
        return charge; /* gate off: nothing is charged or tracked */
    }
    /* A connection already at its share cannot take the batch whatever the pool holds: asking the
     * pool would take the bytes and give them back - a release plus a wake scan under the gate's
     * lock - on every write of a share-saturated connection. */
    if (!socket.FcTxCredit().FitsTxCredit(charge, perConnBytes)) {
        return 0;
    }
    const uint64_t granted = limiter.AcquireCredit(charge);
    if (granted == 0) {
        return 0;
    }
    PROF_START(URMA_TX_FC_CHARGE_INFLIGHT);
    const bool reserved = socket.FcTxCredit().TryReserveTxCredit(charge, perConnBytes);
    PROF_END(URMA_TX_FC_CHARGE_INFLIGHT, reserved);
    if (!reserved) {
        /* The share is short, or the peer was judged dead after the entry check: the pool bytes go
         * back, and nothing enters the socket's in-flight count. */
        limiter.ReleaseCredit(granted);
        return 0;
    }
    return granted;
}

} // namespace

uint64_t FcAcquireTxCreditBytes(UrmaSocket &socket, uint64_t charge) noexcept
{
    UrmaFcTxCreditLimiter &limiter = UrmaFcTxCreditLimiter::Instance();
    /* Per-connection share, read once per batch: the socket's own un-acked bytes are bounded by it. */
    const uint64_t perConnBytes = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    PROF_START(URMA_TX_FC_CHARGE);
    /* kTxCreditIsolated short-circuits the gate; any other non-zero heldParkTime is the parkTime
     * of an earlier park, which ends with the next grant. */
    const uint64_t heldParkTime = socket.FcTxCredit().HeldParkTime();
    uint64_t granted = 0;
    if (LIKELY(heldParkTime != UrmaFcTxCredit::kTxCreditIsolated)) {
        granted = AcquireGatedCredit(limiter, socket, charge, perConnBytes);
    }
    if (UNLIKELY(granted == 0 || heldParkTime != 0)) {
        granted = FcAcquireTxCreditBytesSlow(socket, heldParkTime, charge, perConnBytes, granted);
    }
    PROF_END(URMA_TX_FC_CHARGE, granted > 0);
    return granted;
}

uint64_t FcAcquireTxCreditBytesSlow(UrmaSocket &socket, uint64_t heldParkTime, uint64_t charge, uint64_t perConnBytes,
                                    uint64_t granted) noexcept
{
    UrmaFcTxCreditLimiter &limiter = UrmaFcTxCreditLimiter::Instance();
    const int fd = socket.Fd();
    const uint64_t generation = socket.SockGeneration();
    bool parkedHere = false;

    if (granted == 0) {
        if (UNLIKELY(heldParkTime == UrmaFcTxCredit::kTxCreditIsolated)) {
            /* Isolated by the ack timeout: no credit, no registration. */
            UBS_VLOG_INFO_EVERY_MINUTE("tx credit held: peer stopped acking");
            return 0;
        }
        PROF_START(URMA_TX_FC_DENY);
        /* Park, then re-check: the registration (with this batch's demand) makes the socket eligible
         * for the next matching wake-up. The parkTime handed back is published on the socket by
         * compare_exchange from the heldParkTime read above: a woken writer that finds the bytes gone
         * parks again with it and keeps its queue position, and neither a value published meanwhile by
         * another writer of the same socket nor an isolation is overwritten. */
        uint64_t parkTime = 0;
        const uint64_t parkEpoch = limiter.ParkSocket(socket.FcTxCredit().waiter, fd, generation, charge, heldParkTime,
                                                      &parkTime, &socket.FcTxCredit().inflightCredit, perConnBytes);
        UBS_VLOG_INFO_EVERY_NSEC(kFcLogIntervalNs, "tx flow control trigger: fd=%d want=%llu waiters=%llu", fd,
                                 static_cast<unsigned long long>(charge),
                                 static_cast<unsigned long long>(limiter.WaitingCount()));
        parkedHere = socket.FcTxCredit().CompareExchangeHeldParkTime(heldParkTime, parkTime);
        if (!parkedHere) {
            /* The value changed between the read and the parkTime (another writer of this socket, or a
             * isolation): drop the registration just made. */
            limiter.UnparkSocketIfEpoch(socket.FcTxCredit().waiter, parkEpoch);
        } else {
            heldParkTime = parkTime;
            limiter.ShardReclaimAll();
            granted = AcquireGatedCredit(limiter, socket, charge, perConnBytes);
        }
        PROF_END(URMA_TX_FC_DENY, granted > 0);
        if (granted == 0) {
            /* Still denied: the registration and its parkTime stay for the next park; close removes them. */
            return 0;
        }
        limiter.UnparkSocketIfEpoch(socket.FcTxCredit().waiter, parkEpoch);
    }
    if (heldParkTime == 0) {
        return granted;
    }
    /* The parkTime ends with this grant. It is cleared by compare_exchange from the value this call
     * owns: a value another writer of the same socket published meanwhile stays, and so does a
     * isolation, in which case the credit goes back instead of a dead socket charging it. */
    if (!socket.FcTxCredit().CompareExchangeHeldParkTime(heldParkTime, 0)) {
        /* The publish lost: return only what this call still owns. An isolation that landed in
         * between already took (and returned) the reservation, so claiming finds nothing and nothing
         * more goes back to the pool. */
        socket.FcTxCredit().ReturnTxCredit(granted, false);
        return 0;
    }
    if (!parkedHere) {
        /* Admitted without parking: the earlier park's registration is stale. */
        socket.FcTxCredit().UnregisterWaiter();
    }
    return granted;
}

bool FcTxCreditWritable(UrmaSocket &socket, uint64_t wantBytes) noexcept
{
    if (!UrmaFcTxCreditLimiter::Instance().CanAcquire(wantBytes)) {
        return false;
    }
    /* The pool alone is not enough: a socket at its own share would be woken and refused again. */
    return socket.FcTxCredit().FitsTxCredit(wantBytes, UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES);
}

void FcRefundTxCreditBytes(UrmaSocket &socket, uint64_t charge) noexcept
{
    /* Claim first, or the error/teardown drain releases it twice. */
    socket.FcTxCredit().ReturnTxCredit(charge, false);
}

} // namespace urma
} // namespace ubs
} // namespace ock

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
#include "urma_fc_tx_credit.h"

#include "urma_fc_tx_credit_limiter.h"

namespace ock {
namespace ubs {
namespace urma {

void UrmaFcTxCredit::ReleaseInFlightTxCredit() noexcept
{
    /* Return only the socket's in-flight credit; do NOT walk pages/block_refs - a writer may be
     * publishing them and freeing that page races it (free-list corruption / UAF). Teardown
     * reclaims pages. exchange(0) keeps concurrent error paths idempotent. */
    const int32_t outstanding = inflightCredit.exchange(0, std::memory_order_acq_rel);
    if (outstanding > 0) {
        ReleaseTxCredit(static_cast<uint64_t>(outstanding), false);
    }
}

bool UrmaFcTxCredit::TryReserveTxCredit(uint64_t bytes, uint64_t perConnBytes) noexcept
{
    if (bytes == 0) {
        return true;
    }
    /* A connection whose peer was judged dead takes nothing, even with a free share: the verdict
     * may have landed after the gate's entry check. */
    if (TxCreditIsolated()) {
        return false;
    }
    if (perConnBytes == 0) {
        inflightCredit.fetch_add(static_cast<int32_t>(bytes), std::memory_order_relaxed);
        return true;
    }
    int32_t current = inflightCredit.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t held = (current > 0) ? static_cast<uint64_t>(current) : 0ULL;
        if (!TxCreditFitsShare(held, bytes, perConnBytes)) {
            return false;
        }
        if (inflightCredit.compare_exchange_weak(current, current + static_cast<int32_t>(bytes),
                                                 std::memory_order_relaxed, std::memory_order_relaxed)) {
            return true;
        }
    }
}

bool UrmaFcTxCredit::TxCreditEnabled() const noexcept
{
    return UrmaFcTxCreditLimiter::Instance().Enabled();
}

void UrmaFcTxCredit::ReturnAckedTxCredit(uint64_t bytes, bool useShard) noexcept
{
    if (!TxCreditEnabled()) {
        return;
    }
    ReturnTxCredit(bytes, useShard);
}

void UrmaFcTxCredit::UnregisterWaiter() noexcept
{
    if (UrmaFcTxCreditLimiter::Instance().Enabled()) {
        UrmaFcTxCreditLimiter::Instance().UnparkSocket(waiter);
    }
}

void UrmaFcTxCredit::IsolateTxCredit() noexcept
{
    /* Mark first, even with nothing in flight: a writer that already passed the EPIPE check must not
     * charge a dead connection, and its publish (or park) then fails on the mark. */
    heldParkTime.store(kTxCreditIsolated, std::memory_order_relaxed);
    /* Drop the registration before returning the credit: the return wakes waiters, and a queued
     * registration of this dead socket would take one of those wake-ups. */
    UnregisterWaiter();
    const int32_t outstanding = inflightCredit.exchange(0, std::memory_order_acq_rel);
    if (outstanding > 0) {
        ReleaseTxCredit(static_cast<uint64_t>(outstanding), false);
    }
}

void UrmaFcTxCredit::ReturnTxCredit(uint64_t bytes, bool useShard) noexcept
{
    /* Claim first: a drain (error path, isolation) may already have taken these bytes, and then
     * nothing goes back - the pool must not receive them twice. */
    const uint64_t claimed = DecreaseTxInflight(bytes);
    if (claimed != 0) {
        ReleaseTxCredit(claimed, useShard);
    }
}

uint64_t UrmaFcTxCredit::DecreaseTxInflight(uint64_t bytes) noexcept
{
    if (bytes == 0) {
        return 0;
    }
    int32_t current = inflightCredit.load(std::memory_order_relaxed);
    for (;;) {
        if (current <= 0) {
            return 0;
        }
        const int32_t take = (bytes < static_cast<uint64_t>(current)) ? static_cast<int32_t>(bytes) : current;
        if (inflightCredit.compare_exchange_weak(current, current - take, std::memory_order_relaxed,
                                                 std::memory_order_relaxed)) {
            return static_cast<uint64_t>(take);
        }
    }
}

void UrmaFcTxCredit::ReleaseTxCredit(uint64_t bytes, bool useShard) noexcept
{
    if (bytes == 0) {
        return;
    }
    if (useShard) {
        UrmaFcTxCreditLimiter::Instance().ReleaseCreditEx(bytes);
    } else {
        UrmaFcTxCreditLimiter::Instance().ReleaseCredit(bytes);
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

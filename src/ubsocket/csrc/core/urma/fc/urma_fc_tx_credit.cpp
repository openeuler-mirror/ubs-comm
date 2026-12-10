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
    /* Return only the per-socket ledger; do NOT walk pages/block_refs - a writer may be
     * publishing them and freeing that page races it (free-list corruption / UAF). Teardown
     * reclaims pages. exchange(0) keeps concurrent error paths idempotent. */
    const int32_t outstanding = inflightCredit.exchange(0, std::memory_order_acq_rel);
    if (outstanding > 0) {
        ReleaseTxCreditWithLedger(static_cast<uint64_t>(outstanding), false);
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

void UrmaFcTxCredit::ReleaseTxCreditWithLedger(uint64_t bytes, bool useShard) noexcept
{
    if (bytes == 0) {
        return;
    }
    bool consumedLedger = false;
    int32_t ledger = reclaimedCredit.load(std::memory_order_relaxed);
    while (ledger > 0) {
        const int32_t consume = (bytes < static_cast<uint64_t>(ledger)) ? static_cast<int32_t>(bytes) : ledger;
        if (reclaimedCredit.compare_exchange_weak(ledger, ledger - consume, std::memory_order_relaxed,
                                                  std::memory_order_relaxed)) {
            bytes -= static_cast<uint64_t>(consume);
            consumedLedger = true;
            break;
        }
    }
    if (bytes == 0) {
        return;
    }
    /* If the ledger was consumed, reclaim previously released these bytes to the pool and other
     * writers may have spent them, so the remaining release can underflow. This is expected (the
     * clamp preserves accounting correctness), so suppress the error log. */
    if (useShard) {
        UrmaFcTxCreditLimiter::Instance().ReleaseCreditEx(bytes, consumedLedger);
    } else {
        UrmaFcTxCreditLimiter::Instance().ReleaseCredit(bytes, consumedLedger);
    }
}

} // namespace urma
} // namespace ubs
} // namespace ock

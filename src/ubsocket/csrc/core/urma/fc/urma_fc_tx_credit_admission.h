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
#ifndef UBS_COMM_URMA_FC_TX_GATE_H
#define UBS_COMM_URMA_FC_TX_GATE_H

#include <cstdint>

#include "common/ubsocket_defines.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;
enum class TxBatchType : uint8_t; /* defined in tx_rx/urma_data_tx_plan.h */

/* The one batch type the gate charges; a static_assert in the cpp pins it to TxBatchType::LARGE. */
constexpr uint8_t kTxCreditGatedBatchType = 1;

/* Payload bytes one batch promises to the peer, i.e. what its ACK returns: only a LARGE batch is
 * gated; COMPOSE (pointer slices) and INLINE charge nothing. Every batch goes through here, so it
 * stays inline in the caller. */
ALWAYS_INLINE uint64_t FcCalcTxCreditBytes(TxBatchType type, uint64_t bytes) noexcept
{
    return (static_cast<uint8_t>(type) == kTxCreditGatedBatchType) ? bytes : 0ULL;
}

/* Admit one gated batch: the socket's own share and the process pool, with the wait queue as the
 * fallback. Returns the bytes taken, 0 when the batch has to wait (then it is registered). A
 * isolated socket (its peer stopped acking) is denied without a registration. */
uint64_t FcAcquireTxCreditBytes(UrmaSocket &socket, uint64_t charge) noexcept;

/* The batch was admitted but never handed to the peer: return only what this call still owns. */
void FcRefundTxCreditBytes(UrmaSocket &socket, uint64_t charge) noexcept;

/* Slow path of FcAcquireTxCreditBytes: the fast path was denied, or an earlier park of this socket is
 * still pending. Separately visible so a case can drive a park or a lost publish by hand. */
uint64_t FcAcquireTxCreditBytesSlow(UrmaSocket &socket, uint64_t heldParkTime, uint64_t charge, uint64_t perConnBytes,
                                    uint64_t granted) noexcept;

/* Racy writability hint for the write path (EPOLLOUT refill): the pool holds bytes and this
 * socket's own share can take one more. Both are hints; admission decides. */
bool FcTxCreditWritable(UrmaSocket &socket, uint64_t wantBytes = 1) noexcept;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_TX_GATE_H

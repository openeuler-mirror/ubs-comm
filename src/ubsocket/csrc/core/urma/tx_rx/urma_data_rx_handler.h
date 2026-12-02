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
#ifndef UBS_COMM_URMA_DATA_RX_HANDLER_H
#define UBS_COMM_URMA_DATA_RX_HANDLER_H

#include <cstdint>
#include <memory>

#include "core/ubsocket_core_types.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaRxOps;
class UrmaSocket;
class IntermediateBufPool;

/*
 * Receive-side strategy selected at initialization. Implementations encapsulate the difference
 * between dedicate conn-buf (imm + recv ring offset) and shared conn-buf (ReceiverCRContext +
 * recv page id).
 */
class RxDataHandler {
public:
    virtual ~RxDataHandler() = default;

    /* Poller-side data CQE (WRITE_IN_BAND / PRE_WRITE_COMPOSE / DIRECT). actual_data_size is the
     * SEND completion byte count (used by DIRECT, which carries no UrmaMessageHead). */
    virtual Result OnDataCqe(UrmaRxOps &ops, const SocketPtr &sock, const WriteImmData &imm, ReceiverCRContext recv_ctx,
                             uint32_t actual_data_size) noexcept = 0;
    /* Poller-side control CQE (zero-payload SEND: ACK/CLOSE/SHUTDOWN/KEEP_ALIVE). */
    virtual Result OnControlCqe(const SocketPtr &sock, const WriteImmData &imm,
                                ReceiverCRContext recv_ctx) noexcept = 0;
    /* fd/gen invalid: refill the corresponding recv WR without processing the message. */
    virtual void RefillRecvWr(const SocketPtr &sock, ReceiverCRContext recv_ctx) noexcept = 0;
};

/* Receive-side strategies. */
std::unique_ptr<RxDataHandler> CreateRingRxDataPath(UrmaSocket &sock) noexcept;
std::unique_ptr<RxDataHandler> CreateSharedConnBufRxDataPath(UrmaSocket &sock, IntermediateBufPool &pool) noexcept;

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DATA_RX_HANDLER_H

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
#include "urma_data_rx_handler.h"

#include <new>
#include <utility>

#include "core/urma/jetty/urma_jetty_pool_shared.h"
#include "core/urma/urma_backend.h"
#include "urma_data_rx_ops.h"
#include "urma_inter_buf_pool.h"
#include "urma_setting.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

/* Dedicate conn-buf receive path: imm + recv ring offset. */
class RingRxDataHandler : public RxDataHandler {
public:
    explicit RingRxDataHandler(UrmaSocket &sock) noexcept
    {
        (void)sock;
    }

    Result OnDataCqe(UrmaRxOps &ops, const SocketPtr &sock, const WriteImmData &imm, ReceiverCRContext recv_ctx,
                     uint64_t seq_no) noexcept override
    {
        (void)recv_ctx;
        (void)seq_no;
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        const uint64_t recv_offset =
            static_cast<uint64_t>(imm.ubsocket.buffer_offset) * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
        if (UNLIKELY(recv_offset + sizeof(UrmaCtrlMessage) > urma_sock->conn_buf_size_)) {
            UBS_VLOG_ERR("socket fd(%d) receive invalid imm(opcode: %u, off:%u)", urma_sock->raw_socket_,
                         static_cast<unsigned>(imm.ubsocket.opcode), static_cast<unsigned>(imm.ubsocket.buffer_offset));
            return UBS_ERROR;
        }
        auto *req = reinterpret_cast<UrmaCtrlMessage *>(urma_sock->recv_buf_addr_ + recv_offset);
        auto res = ops.DataReached(sock, req->head.sequence_no, imm.data);
        if (imm.ubsocket.opcode == PRE_WRITE) {
            if (UNLIKELY(res != UBS_OK && res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
                UBS_VLOG_ERR("socket fd(%d) process large io ctrl message failed: %d", urma_sock->raw_socket_, res);
            }
        } else if (LIKELY(res == UBS_OK)) {
            urma_sock->NotifySocketReadable();
        } else if (UNLIKELY(res != UBS_LATER_SEQ && res != UBS_DEFERRED)) {
            UBS_VLOG_ERR("socket fd(%d) process inline io ctrl message failed: %d", urma_sock->raw_socket_, res);
        }
        return res;
    }

    Result OnControlCqe(const SocketPtr &sock, const WriteImmData &imm, ReceiverCRContext recv_ctx) noexcept override
    {
        (void)recv_ctx;
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        auto shared = urma_sock->SharedJetty();
        if (shared != nullptr && IsCtrlOpcode(imm.ubsocket.opcode)) {
            /* shared jetty has a separate ctrl jfr; PostEmptyRecvWorkerRecords() always targets
             * the data jfr, which is already fully prefilled by the pool. Refill the ctrl
             * jfr instead, otherwise ctrl messages exhaust the prefill and trigger RNR. */
            if (UNLIKELY(!shared->RepostCtrlRecv())) {
                UBS_VLOG_ERR("socket fd(%d) failed to repost shared ctrl recv wr", urma_sock->raw_socket_);
            }
        } else {
            urma_sock->PostEmptyRecvWorkerRecords();
        }
        urma_sock->HandleRecvCqe(imm);
        return UBS_OK;
    }

    void RefillRecvWr(const SocketPtr &sock, ReceiverCRContext recv_ctx) noexcept override
    {
        (void)recv_ctx;
        static_cast<UrmaSocket *>(sock.Get())->PostEmptyRecvWorkerRecords();
    }
};

/* Shared conn-buf receive path: wired together with the arena/recv-page lifecycle. */
class SharedConnBufRxDataHandler : public RxDataHandler {
public:
    SharedConnBufRxDataHandler(UrmaSocket &sock, IntermediateBufPool &pool, UrmaSharedJettyPool *shared_pool) noexcept
        : pool_(&pool),
          shared_pool_(shared_pool)
    {
        (void)sock;
    }

    Result OnDataCqe(UrmaRxOps &ops, const SocketPtr &sock, const WriteImmData &imm, ReceiverCRContext recv_ctx,
                     uint64_t seq_no) noexcept override
    {
        (void)seq_no;
        if (UNLIKELY(recv_ctx.with_buf.use_buf == 0)) {
            return OnControlCqe(sock, imm, recv_ctx);
        }
        PROF_START(_URMA_IMM_REACH_PROC);
        const auto res = ops.DataReachedPool(sock, recv_ctx, imm.data);
        PROF_END(_URMA_IMM_REACH_PROC, res != UBS_ERROR);
        return res;
    }

    Result OnControlCqe(const SocketPtr &sock, const WriteImmData &imm, ReceiverCRContext recv_ctx) noexcept override
    {
        (void)recv_ctx;
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        auto shared = urma_sock->SharedJetty();
        if (shared != nullptr && UNLIKELY(!shared->RepostCtrlRecv())) {
            UBS_VLOG_ERR("socket fd(%d) failed to repost shared ctrl recv wr", urma_sock->raw_socket_);
        }
        const auto opcode = static_cast<unsigned>(imm.ubsocket.opcode);
        if (UNLIKELY(!IsCtrlOpcode(opcode))) {
            UBS_VLOG_ERR("socket fd(%d) dropped data-plane opcode(%u) received on the ctrl channel, off:%u",
                         urma_sock->raw_socket_, opcode, static_cast<unsigned>(imm.ubsocket.buffer_offset));
            return UBS_ERROR;
        }
        PROF_START(_URMA_IMM_REACH_PROC);
        urma_sock->HandleRecvCqe(imm);
        PROF_END(_URMA_IMM_REACH_PROC, true);
        return UBS_OK;
    }

    void RefillRecvWr(const SocketPtr &sock, ReceiverCRContext recv_ctx) noexcept override
    {
        auto *urma_sock = static_cast<UrmaSocket *>(sock.Get());
        if (recv_ctx.with_buf.use_buf != 0) {
            if (shared_pool_ != nullptr &&
                shared_pool_->RepostRecvPage(recv_ctx.with_buf.jfr_index, recv_ctx.with_buf.buf_index)) {
                return;
            }
            if (pool_ != nullptr) {
                pool_->FreeBuf(BufDirection::RECV, recv_ctx.with_buf.buf_index);
            }
            return;
        }
        auto shared = urma_sock->SharedJetty();
        if (shared != nullptr) {
            shared->RepostCtrlRecv();
        }
    }

private:
    IntermediateBufPool *const pool_{nullptr};
    UrmaSharedJettyPool *shared_pool_{nullptr};
};

std::unique_ptr<RxDataHandler> CreateRingRxDataPath(UrmaSocket &sock) noexcept
{
    auto *handler = new (std::nothrow) RingRxDataHandler(sock);
    if (UNLIKELY(handler == nullptr)) {
        return nullptr;
    }
    return std::unique_ptr<RxDataHandler>(handler);
}

std::unique_ptr<RxDataHandler> CreateSharedConnBufRxDataPath(UrmaSocket &sock, IntermediateBufPool &pool) noexcept
{
    UrmaSharedJettyPool *shared_pool = nullptr;
    auto abstract_pool = UrmaBackend::Instance().GetJettyPool();
    if (abstract_pool != nullptr && UrmaSetting::UBS_JETTY_POOL_MODE == JETTY_TYPE_SHARED) {
        shared_pool = RefStaticCastToRaw<UrmaSharedJettyPool>(abstract_pool);
    }
    auto *handler = new (std::nothrow) SharedConnBufRxDataHandler(sock, pool, shared_pool);
    if (UNLIKELY(handler == nullptr)) {
        return nullptr;
    }
    return std::unique_ptr<RxDataHandler>(handler);
}

} // namespace urma
} // namespace ubs
} // namespace ock

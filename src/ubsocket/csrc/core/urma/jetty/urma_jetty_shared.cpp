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
#include "urma_jetty_shared.h"

#include "common/ubsocket_logger.h"
#include "core/urma/urma_socket_types.h"
#include "urma_jetty_pool_shared.h"
#include "urma_target_jetty_table.h"

namespace ock {
namespace ubs {
namespace urma {
UrmaSharedJetty::UrmaSharedJetty(const UrmaSharedJettyPoolPtr &pool, uint32_t local_fd, UrmaSendJettySlots slots,
                                 uint32_t complete_period) noexcept
    : pool_(pool),
      local_fd_(local_fd),
      slots_(slots),
      complete_period_(complete_period)
{
    // To avoid circular dependencies, the constructor implementation is not inlined.
    UBS_ASSERT(pool_ != nullptr);
}

Result UrmaSharedJetty::ImportRemoteJetty(const UrmaContextPtr &ctx, const urma_jetty_id_t &peer_jetty_id,
                                          uint32_t peer_token) noexcept
{
    if (UNLIKELY(ctx == nullptr || peer_jetty_id.id == 0)) {
        return UBS_INVALID_PARAM;
    }
    auto *raw_ctx = ctx->Handle();
    if (UNLIKELY(raw_ctx == nullptr)) {
        return UBS_INVALID_PARAM;
    }

    if (target_jetty_.jetty != nullptr && target_jetty_.ctx != nullptr && target_jetty_.ctx->Handle() == raw_ctx &&
        target_jetty_.peer_jetty_id.id == peer_jetty_id.id && target_jetty_.peer_token == peer_token) {
        return UBS_OK;
    }

    UrmaTargetJettyKey key{};
    key.ctx = raw_ctx;
    key.jetty_id = peer_jetty_id;
    key.token = peer_token;

    urma_target_jetty_t *tjetty = nullptr;
    if (UNLIKELY(UrmaTargetJettyTable::Instance().AcquireOrImport(key, tjetty) != UBS_OK)) {
        UBS_SLOG_ERR("AcquireOrImport target jetty failed, peer jetty id(" << peer_jetty_id.id << ")");
        return UBS_ERROR;
    }

    target_jetty_.ctx = ctx;
    target_jetty_.jetty = tjetty;
    target_jetty_.peer_jetty_id = peer_jetty_id;
    target_jetty_.peer_token = peer_token;

    return UBS_OK;
}

urma_status_t UrmaSharedJetty::PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **badWr) noexcept
{
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    /* the pick was resolved at acquire time: every post of this connection lands on the same
     * pinned data slot, read through the slot so the per-jetty cadence counter is bumped */
    wr->flag.bs.complete_enable |= slots_.data->OnPost(complete_period_);
    return slots_.data->jetty->PostSendWr(wr, badWr, tjetty);
}

urma_status_t UrmaSharedJetty::PostWriteImm(const urma_rw_wr_t &rw, uint64_t userCtx, uint32_t completeEnable) noexcept
{
    urma_rw_wr_t stamped = rw;
    /* the pick was resolved at acquire time: ctrl posts take the ctrl slot, data posts the
     * pinned data slot — no pool interaction on the post path */
    const bool is_ctrl = IsCtrlOpcode(WriteImmData(stamped.notify_data).ubsocket.opcode);
    StampImmData(stamped.notify_data);
    auto *slot = is_ctrl ? slots_.ctrl : slots_.data;
    if (UNLIKELY(slot == nullptr || slot->jetty == nullptr)) {
        return URMA_EAGAIN;
    }
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    /* per-jetty post cadence forces a local CQE so the shared jfs drains; OR keeps any
     * completion the caller explicitly asked for */
    completeEnable |= slot->OnPost(complete_period_);
    return slot->jetty->PostWriteImm(stamped, userCtx, tjetty, completeEnable);
}

urma_status_t UrmaSharedJetty::PostSendImm(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                           uint32_t completeEnable) noexcept
{
    urma_send_wr_t stamped = sendWr;
    /* the pick was resolved at acquire time: ctrl posts take the ctrl slot, data posts the
     * pinned data slot — no pool interaction on the post path */
    const bool is_ctrl = IsCtrlOpcode(WriteImmData(stamped.imm_data).ubsocket.opcode);
    StampImmData(stamped.imm_data);
    auto *slot = is_ctrl ? slots_.ctrl : slots_.data;
    if (UNLIKELY(slot == nullptr || slot->jetty == nullptr)) {
        return URMA_EAGAIN;
    }
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    /* per-jetty post cadence forces a local CQE so the shared jfs drains; OR keeps any
     * completion the caller explicitly asked for */
    completeEnable |= slot->OnPost(complete_period_);
    return slot->jetty->PostSendImm(stamped, userCtx, tjetty, completeEnable);
}

void UrmaSharedJetty::StampImmData(uint64_t &imm_data) noexcept
{
    // dst fd/gen = peer-advertised local fd/generation, used by the receiver to route the imm CQE
    WriteImmData imm{imm_data};
    imm.ubsocket.fd = static_cast<uint64_t>(peer_fd_.load(std::memory_order_relaxed));
    imm.ubsocket.gen = peer_gen_.load(std::memory_order_relaxed);
    imm_data = imm.data;
}

} // namespace urma
} // namespace ubs
} // namespace ock

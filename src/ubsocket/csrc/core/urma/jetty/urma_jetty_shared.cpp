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
UrmaSharedJetty::UrmaSharedJetty(const UrmaSharedJettyPoolPtr &pool) noexcept : pool_(pool)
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
    UrmaSendJettyPick main_pick{};
    UrmaSendJettyPick candidate_pick{};
    if (UNLIKELY(pool_->PickSendJetty(Context(), false, main_pick, candidate_pick) != UBS_OK)) {
        return URMA_EAGAIN;
    }
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    /* per-jetty post cadence forces a local CQE so the shared jfs drains */
    wr->flag.bs.complete_enable |= main_pick.complete_enable;
    urma_status_t ret = main_pick.jetty->PostSendWr(wr, badWr, tjetty);
    if (UNLIKELY(ret != URMA_SUCCESS) && candidate_pick.jetty != nullptr) {
        /* the main jetty rejected the post (e.g. its jfs is full): retry once on the candidate */
        wr->flag.bs.complete_enable |= candidate_pick.complete_enable;
        ret = candidate_pick.jetty->PostSendWr(wr, badWr, tjetty);
    }
    return ret;
}

urma_status_t UrmaSharedJetty::PostWriteImm(const urma_rw_wr_t &rw, uint64_t userCtx, uint32_t completeEnable) noexcept
{
    urma_rw_wr_t stamped = rw;
    UrmaSendJettyPick main_pick{};
    UrmaSendJettyPick candidate_pick{};
    const urma_status_t ret = PrepareImmSend(stamped.notify_data, completeEnable, main_pick, candidate_pick);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        return ret;
    }
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    urma_status_t post_ret = main_pick.jetty->PostWriteImm(stamped, userCtx, tjetty, completeEnable);
    if (UNLIKELY(post_ret != URMA_SUCCESS) && candidate_pick.jetty != nullptr) {
        /* the main jetty rejected the post (e.g. its jfs is full): retry once on the candidate */
        completeEnable |= candidate_pick.complete_enable;
        post_ret = candidate_pick.jetty->PostWriteImm(stamped, userCtx, tjetty, completeEnable);
    }
    return post_ret;
}

urma_status_t UrmaSharedJetty::PostSendImm(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                           uint32_t completeEnable) noexcept
{
    urma_send_wr_t stamped = sendWr;
    UrmaSendJettyPick main_pick{};
    UrmaSendJettyPick candidate_pick{};
    const urma_status_t ret = PrepareImmSend(stamped.imm_data, completeEnable, main_pick, candidate_pick);
    if (UNLIKELY(ret != URMA_SUCCESS)) {
        return ret;
    }
    auto *tjetty = target_jetty_.jetty;
    if (UNLIKELY(tjetty == nullptr)) {
        UBS_VLOG_ERR("Failed to post tx caused by target jetty is null");
        return URMA_FAIL;
    }
    urma_status_t post_ret = main_pick.jetty->PostSendImm(stamped, userCtx, tjetty, completeEnable);
    if (UNLIKELY(post_ret != URMA_SUCCESS) && candidate_pick.jetty != nullptr) {
        /* the main jetty rejected the post (e.g. its jfs is full): retry once on the candidate */
        completeEnable |= candidate_pick.complete_enable;
        post_ret = candidate_pick.jetty->PostSendImm(stamped, userCtx, tjetty, completeEnable);
    }
    return post_ret;
}

urma_status_t UrmaSharedJetty::PrepareImmSend(uint64_t &imm_data, uint32_t &complete_enable,
                                              UrmaSendJettyPick &main_pick, UrmaSendJettyPick &candidate_pick) noexcept
{
    // stamp dst_fd/gen = peer-advertised fd & fd-generation snapshot
    WriteImmData imm{imm_data};
    const bool is_ctrl = IsCtrlOpcode(imm.ubsocket.opcode);
    imm.ubsocket.fd = static_cast<uint64_t>(peer_fd_.load(std::memory_order_relaxed));
    imm.ubsocket.gen = peer_gen_.load(std::memory_order_relaxed);
    imm_data = imm.data;
    if (UNLIKELY(pool_->PickSendJetty(Context(), is_ctrl, main_pick, candidate_pick) != UBS_OK)) {
        return URMA_EAGAIN;
    }
    /* per-jetty post cadence forces a local CQE so the shared jfs drains; OR keeps any
     * completion the caller explicitly asked for */
    complete_enable |= main_pick.complete_enable;
    return URMA_SUCCESS;
}

} // namespace urma
} // namespace ubs
} // namespace ock

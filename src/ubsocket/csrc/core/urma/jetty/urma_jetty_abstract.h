/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_URMA_ABSTRACT_JETTY_H
#define UBS_COMM_URMA_ABSTRACT_JETTY_H

#include "urma_jetty_shared_types.h"
#include "urma_jetty_types.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty interface used by the transportation layer
 *
 * The interface hides whether the inner physical jetty is dedicated to one connection or shared
 * by several connections, so the IO path only depends on this class and the concrete jetty can be
 * replaced without touching the callers.
 */
class UrmaAbstractJetty : public Referable {
public:
    ~UrmaAbstractJetty() override = default;

    /**
     * @brief Whether this jetty maps to exactly one physical jetty owned by itself
     *
     * A dedicated jetty never changes its backing physical jetty, so the owner socket may cache
     * the concrete pointer and the resolved target jetty and post on the fast path without
     * re-validating them per work request.
     */
    virtual bool IsDedicated() const noexcept = 0;

    /**
     * @brief Get the context the jetty works on
     */
    virtual UrmaContextPtr Context() const noexcept = 0;

    /**
     * @brief Get the local jetty id allocated when the jetty is created
     *
     * @return jetty id, which is unique inside one urma context
     */
    virtual uint32_t JettyId() const noexcept = 0;

    /**
     * @brief Get the raw jetty id that the peer needs to import this jetty
     *
     * @return raw jetty id, all zero if the inner jetty is invalid
     */
    virtual urma_jetty_id_t RawJettyId() const noexcept = 0;

    /**
     * @brief Get the token that the peer needs to access the jfr of this jetty
     *
     * @return token value, 0 if the jetty works without token
     */
    virtual uint32_t Token() const noexcept = 0;

    /**
     * @brief Destroy the inner raw jetty and release the related hardware resources
     *
     * Calling it more than once is safe, the calls after the first one are no-op.
     */
    virtual void Destroy() noexcept = 0;

    /**
     * @brief Import the remote jetty as this jetty's target
     *
     * @param ctx          [in] the context the target is resolved (imported) on; posting must
     *                        happen on a local jetty living on this very context
     * @param peer_jetty_id  [in] raw jetty id of the peer jetty to reach
     * @param peerToken    [in] jfr token of the peer jetty
     * @param transMode    [in] negotiated trans mode, part of the table key
     * @param tpType       [in] negotiated tp type, part of the table key
     *
     * @return UBS_OK, or an error if the import/bind failed
     */
    virtual Result ImportRemoteJetty(const UrmaContextPtr &ctx, const urma_jetty_id_t &peer_jetty_id,
                                     uint32_t peer_token, urma_transport_mode_t trans_mode,
                                     urma_tp_type_t tp_type) noexcept = 0;

    /**
     * @brief Post one or a chain of send work requests to the remote jetty
     *
     * The target is the one recorded by @see ImportRemoteJetty(): dedicated posts directly on
     * the owned physical jetty; shared picks a send pJetty of the connection's context from
     * the pool (context-affine) and posts on it. No target argument and no per-post table
     * lookup.
     *
     * @param wr     [in] head of the send work request chain
     * @param badWr  [out] the first work request that failed, set by the urma api
     *
     * @return URMA_SUCCESS if posted, URMA_EAGAIN if the pool has no send jetty yet, otherwise
     * an urma status
     */
    virtual urma_status_t PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **badWr) noexcept = 0;

    /**
     * @brief Post one or a chain of recv work requests to the inner jetty
     *
     * @param wr           [in] head of the recv work request chain
     * @param badWr        [out] the first work request that failed, set by the urma api
     *
     * @return URMA_SUCCESS if posted, otherwise an urma status
     */
    virtual urma_status_t PostRecvWr(urma_jfr_wr_t *wr, urma_jfr_wr_t **badWr) noexcept = 0;

    /**
     * @brief Post a WRITE_IMM work request to the remote jetty
     *
     * Same self-contained target model as @see PostSendWr(); shared additionally stamps the
     * peer-advertised connection identity into the imm data (see SetPeerVjettyId()).
     *
     * @param rw              [in] remote write descriptor
     * @param userCtx         [in] user context carried by the completion record
     * @param completeEnable  [in] whether a local completion record is required
     *
     * @return URMA_SUCCESS if posted, URMA_EAGAIN if the pool has no send jetty yet, otherwise
     * an urma status
     */
    virtual urma_status_t PostWriteImm(const urma_rw_wr_t &rw, uint64_t userCtx,
                                       uint32_t completeEnable = 0) noexcept = 0;

    /**
     * @brief Post a SEND_IMM work request to the remote jetty
     *
     * The payload is delivered into the peer's posted recv WR buffer, and the immediate data
     * is reported to the peer through its recv completion record.
     *
     * @param sendWr          [in] send descriptor
     * @param userCtx         [in] user context carried by the completion record
     * @param completeEnable  [in] whether a local completion record is required
     *
     * @return URMA_SUCCESS if posted, URMA_EAGAIN if the pool has no send jetty yet, otherwise
     * an urma status
     */
    virtual urma_status_t PostSendImm(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                      uint32_t completeEnable = 0) noexcept = 0;
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_ABSTRACT_JETTY_H

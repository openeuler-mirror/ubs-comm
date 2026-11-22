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
#ifndef UBS_COMM_URMA_SHARED_JETTY_H
#define UBS_COMM_URMA_SHARED_JETTY_H

#include <atomic>

#include "urma_jetty_abstract.h"
#include "urma_jetty_shared_types.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty that acts as the per-connection logical handle in the shared mode
 *
 * A shared jetty owns no hardware resource. It is a virtual wrapper the connection holds, and it
 * multiplexes every post onto physical jetties owned by the shared pool:
 *
 *                     UrmaSharedJetty (one per connection, virtual)
 *                                   |
 *            +----------------------+---------------------------+
 *            | send role                                        | recv role
 *            | (pJetty pinned per connection)                   | (one pJetty, fixed per connection)
 *            v                                                  v
 *     PostSendWr / PostWriteImm / PostSendImm                      PostRecvWr
 *            |                                                  |
 *            | land on the send pJetty resolved once at         | always forwards to the single
 *            | acquire (the pool hashes the connection's        | recv pJetty bound via
 *            | local fd onto one data slot and pins the         | BindRecvJetty() at negotiate
 *            | result in this wrapper; ctrl-only posts take     | time; its raw id is what the
 *            | the reserved ctrl slot when the ctrl channel     | peer imports as its target
 *            | is isolated)                                     |
 *            v                                                  v
 *     [ send pJetty #0 ] [ send pJetty #1 ] ...                    [ recv pJetty ]
 *      shared jfs; per-jetty post cadence                           shared jfr; peer CQEs routed by
 *      forces a local CQE every period-th post                      the sender-stamped dst_fd in
 *      so the shared jfs drains                                     WRITE_IMM
 *
 * Notes:
 * - Every send/recv pJetty above is owned by the pool and shared by all connections of the same
 *   ctx; this wrapper only holds references (pool_ and recv_jetty_), never hardware resources.
 * - The send pick is resolved once at acquire time from the connection's local_fd (its local
 *   socket fd) and pinned in data_/ctrl_, so one connection always lands on the same send pJetty
 *   and the per-post work shrinks to a cadence bump plus the post itself; the recv jetty is bound
 *   once. When a ctx owns a single jetty, both roles may land on the same physical jetty.
 * - JettyId()/Context()/Token() delegate to the recv jetty, because the negotiate phase
 *   advertises the recv jetty's identity to the peer.
 */
class UrmaSharedJetty : public UrmaAbstractJetty {
public:
    /**
     * @brief Create a virtual jetty served by the given shared pool
     *
     * @param pool            [in] the pool handing this jetty out, owns the send pJetties the
     *                             pinned slots point at and the recv jetty bound later; kept as
     *                             a counted ref
     * @param local_fd        [in] the connection's local socket fd the send pick was resolved
     *                             from; kept so a slot rebuild can re-pin with the same fd
     * @param slots           [in] data/ctrl send slots posts land on, resolved once at acquire
     *                             time; ctrl shares the data pick unless the ctrl channel is
     *                             isolated
     * @param complete_period [in] one CQE per complete_period posts on a jetty, so the shared jfs
     *                             drains
     */
    UrmaSharedJetty(const UrmaSharedJettyPoolPtr &pool, uint32_t local_fd, UrmaSendJettySlots slots,
                    uint32_t complete_period) noexcept;

    ~UrmaSharedJetty() override = default;

    bool IsDedicated() const noexcept override
    {
        return false;
    }

    ALWAYS_INLINE uint32_t JettyId() const noexcept override
    {
        return recv_jetty_ != nullptr ? recv_jetty_->JettyId() : 0;
    }

    ALWAYS_INLINE UrmaContextPtr Context() const noexcept override
    {
        return recv_jetty_ != nullptr ? recv_jetty_->Context() : nullptr;
    }

    ALWAYS_INLINE urma_jetty_id_t RawJettyId() const noexcept override
    {
        return recv_jetty_ != nullptr ? recv_jetty_->RawJettyId() : urma_jetty_id_t();
    }

    bool GetRemoteEid(urma_eid_t &) const noexcept override
    {
        // The remote EID can change for a shared jetty.
        return false;
    }

    ALWAYS_INLINE uint32_t Token() const noexcept override
    {
        return recv_jetty_ != nullptr ? recv_jetty_->Token() : 0;
    }

    ALWAYS_INLINE void Destroy() noexcept override
    {
        recv_jetty_ = nullptr;
    }

    Result ImportRemoteJetty(const UrmaContextPtr &ctx, const urma_jetty_id_t &peer_jetty_id,
                             uint32_t peer_token) noexcept override;

    urma_status_t PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **badWr) noexcept override;

    urma_status_t PostRecvWr(urma_jfr_wr_t *wr, urma_jfr_wr_t **badWr) noexcept override
    {
        return recv_jetty_ != nullptr ? recv_jetty_->PostRecvWr(wr, badWr) : URMA_FAIL;
    }

    /**
     * @brief Post one WRITE_IMM, routing ctrl notifications onto the ctrl channel
     *
     * The imm opcode is decoded from rw.notify_data (IsCtrlOpcode): connection-management
     * notifications go to the ctx's reserved ctrl-only jetty when the pool runs the ctrl
     * channel isolated, everything else (data WRITE_IMMs and ACK responses) never picks it;
     * without isolation both share the same range.
     */
    urma_status_t PostWriteImm(const urma_rw_wr_t &rw, uint64_t userCtx, uint32_t completeEnable = 0) noexcept override;

    urma_status_t PostSendImm(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                            uint32_t completeEnable = 0) noexcept override;

    ALWAYS_INLINE void SetPeerFd(uint32_t peer_fd) noexcept
    {
        peer_fd_.store(peer_fd, std::memory_order_relaxed);
    }

    ALWAYS_INLINE void SetPeerGen(uint8_t peer_gen) noexcept
    {
        peer_gen_.store(peer_gen, std::memory_order_relaxed);
    }

    /**
     * @brief Bind the recv jetty this connection receives on
     *
     * In shared mode the pool picks one recv jetty per ctx (round-robin) so the negotiate phase
     * advertises that recv jetty's raw id and the peer imports it. The recv jetty is a raw
     * physical jetty owned by the pool; this wrapper only holds a reference to it.
     *
     * @param recv_jetty  [in] the recv jetty of this connection, null unbinds
     */
    ALWAYS_INLINE void BindRecvJetty(const UrmaJettyPtr &recv_jetty) noexcept
    {
        recv_jetty_ = recv_jetty;
    }

private:
    /**
     * @brief Stamp the peer-local fd/gen into one imm data word
     *
     * The receiver uses these fields to route the shared-jfr imm CQE to the right socket. The
     * routing class (IsCtrlOpcode) is decoded by the caller, so this method only mutates imm_data.
     *
     * @param imm_data [in,out] imm data to stamp dst_fd/gen into, written back on return
     */
    void StampImmData(uint64_t &imm_data) noexcept;

    const UrmaSharedJettyPoolPtr pool_;
    UrmaTargetJetty target_jetty_{};
    UrmaJettyPtr recv_jetty_;
    /* send pick, resolved once at acquire time: data/ctrl slots plus the fd the pick was
     * resolved from (kept for a stage-2 slot rebuild re-pin) */
    uint32_t local_fd_ = 0;
    UrmaSendJettySlots slots_{};
    /* one CQE per complete_period_ posts on a jetty, so the shared jfs drains */
    uint32_t complete_period_ = 0;
    std::atomic<uint32_t> peer_fd_{0};
    std::atomic<uint8_t> peer_gen_{0};
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SHARED_JETTY_H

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
#ifndef UBS_COMM_URMA_DEDICATED_JETTY_H
#define UBS_COMM_URMA_DEDICATED_JETTY_H

#include "core/urma/urma_wrapper.h"
#include "urma_jetty_abstract.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty that maps to exactly one physical jetty
 *
 * The pool creates one physical jetty for every request and this object owns it, so the lifetime
 * of the physical jetty follows the lifetime of this object and no other connection shares it.
 */
class UrmaDedicatedJetty : public UrmaAbstractJetty {
public:
    /**
     * @param jetty  [in] the physical jetty this jetty maps to, must not be null
     */
    explicit ALWAYS_INLINE UrmaDedicatedJetty(const UrmaJettyPtr &jetty) noexcept : jetty_(jetty)
    {
        UBS_ASSERT(jetty_ != nullptr);
    }
    ~UrmaDedicatedJetty() override = default;

    ALWAYS_INLINE bool IsDedicated() const noexcept override
    {
        return true;
    }

    ALWAYS_INLINE uint32_t JettyId() const noexcept override
    {
        return jetty_->JettyId();
    }

    ALWAYS_INLINE UrmaContextPtr Context() const noexcept override
    {
        return jetty_->Context();
    }

    ALWAYS_INLINE urma_jetty_id_t RawJettyId() const noexcept override
    {
        return jetty_->RawJettyId();
    }

    bool GetRemoteEid(urma_eid_t &eid) const noexcept override
    {
        const auto *target = jetty_->RawTargetJetty();
        if (target == nullptr) {
            return false;
        }
        eid = target->id.eid;
        return true;
    }

    ALWAYS_INLINE uint32_t Token() const noexcept override
    {
        return jetty_->Token();
    }

    ALWAYS_INLINE void Destroy() noexcept override
    {
        jetty_->Destroy();
    }

    ALWAYS_INLINE Result ImportRemoteJetty(const UrmaContextPtr &ctx, const urma_jetty_id_t &peer_jetty_id,
                                           uint32_t peer_token,
                                           UrmaJettyRole role = UrmaJettyRole::DATA) noexcept override
    {
        (void)role;
        urma_jetty_id_t jettyId = peer_jetty_id;
        return jetty_->ImportRemoteJetty(jettyId, peer_token);
    }

    ALWAYS_INLINE urma_status_t PostSendWr(urma_jfs_wr_t *wr, urma_jfs_wr_t **badWr) noexcept override
    {
        return jetty_->PostSendWr(wr, badWr);
    }

    ALWAYS_INLINE urma_status_t PostRecvWr(urma_jfr_wr_t *wr, urma_jfr_wr_t **badWr) noexcept override
    {
        return jetty_->PostRecvWr(wr, badWr);
    }

    ALWAYS_INLINE urma_status_t PostWriteImm(const urma_rw_wr_t &rw, uint64_t userCtx,
                                             uint32_t completeEnable = 0) noexcept override
    {
        urma_rw_wr_t stamped = rw;
        StampImmData(stamped.notify_data);
        return jetty_->PostWriteImm(stamped, userCtx, completeEnable);
    }

    ALWAYS_INLINE urma_status_t PostSendImm(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                            uint32_t completeEnable = 0) noexcept override
    {
        urma_send_wr_t stamped = sendWr;
        StampImmData(stamped.imm_data);
        return jetty_->PostSendImm(stamped, userCtx, completeEnable);
    }

    ALWAYS_INLINE urma_status_t PostSendImmWithBuf(const urma_send_wr_t &sendWr, uint64_t userCtx,
                                                   uint32_t completeEnable = 0) noexcept override
    {
        urma_send_wr_t stamped = sendWr;
        StampImmData(stamped.imm_data);
        return jetty_->PostSendImm(stamped, userCtx, completeEnable);
    }

private:
    const UrmaJettyPtr jetty_; /* physical jetty, owns the hardware resource incl. its jfs and jfr */
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DEDICATED_JETTY_H

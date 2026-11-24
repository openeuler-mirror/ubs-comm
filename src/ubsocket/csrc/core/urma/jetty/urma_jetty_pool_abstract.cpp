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
#include "urma_jetty_pool_abstract.h"

#include "urma_jetty_pool_dedicated.h"
#include "urma_jetty_pool_shared.h"

namespace ock {
namespace ubs {
namespace urma {
UrmaAbstractJettyPoolPtr UrmaAbstractJettyPool::CreatePool(uint16_t id, UrmaJettyType type, uint32_t flags)
{
    (void)flags;

    UrmaAbstractJettyPoolPtr pool;
    switch (type) {
        case JETTY_TYPE_DEDICATED:
            pool = RefStaticCast<UrmaAbstractJettyPool, UrmaDedicatedJettyPool>(MakeRef<UrmaDedicatedJettyPool>());
            break;
        case JETTY_TYPE_SHARED:
            pool = RefStaticCast<UrmaAbstractJettyPool, UrmaSharedJettyPool>(MakeRef<UrmaSharedJettyPool>());
            break;
        default:
            UBS_VLOG_ERR("Invalid type(%d) while creating jetty pool(%u)", static_cast<int32_t>(type),
                         static_cast<uint32_t>(id));
            return nullptr;
    }

    if (UNLIKELY(pool == nullptr)) {
        UBS_VLOG_ERR("Failed to create jetty pool(%u) as memory is not enough", static_cast<uint32_t>(id));
        return nullptr;
    }

    UBS_VLOG_TRACE("Created jetty pool(%u) with type(%d)", static_cast<uint32_t>(id), static_cast<int32_t>(type));
    return pool;
}

Result UrmaAbstractJettyPool::CreatePhysicalJetty(const UrmaJfcPtr &jfc, const UrmaJettyOptions &jetty_options,
                                                  UrmaJettyPtr &jetty) noexcept
{
    if (UNLIKELY(jfc == nullptr)) {
        UBS_VLOG_ERR("Failed to create physical jetty as jfc is null");
        return UBS_INVALID_PARAM;
    }

    auto context = jfc->Context();
    if (UNLIKELY(context == nullptr)) {
        UBS_VLOG_ERR("Failed to create physical jetty as the context of jfc is null");
        return UBS_INVALID_PARAM;
    }

    if (UNLIKELY(jetty_options.jfs_depth == 0 || jetty_options.jfr_depth == 0)) {
        UBS_VLOG_ERR("Failed to create physical jetty as the jfs depth(%u) or the jfr depth(%u) is zero",
                     static_cast<uint32_t>(jetty_options.jfs_depth), static_cast<uint32_t>(jetty_options.jfr_depth));
        return UBS_INVALID_PARAM;
    }

    /* step1: create the jfs bound to the given jfc */
    UrmaJfsPtr jfs;
    urma_jfs_cfg_t jfsCfg =
        context->CreateJfsCfg(jetty_options.jfs_depth, jetty_options.transport_mode, 0, jetty_options.link_priority);
    if (UNLIKELY(context->CreateJfs(jfsCfg, jfc, jfs) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to create jfs while creating physical jetty");
        return UBS_ERROR;
    }

    /* step2: create the jfr bound to the same jfc; every physical jetty owns its own jfr */
    UrmaJfrPtr jfr;
    urma_jfr_cfg_t jfrCfg =
        context->CreateJfrCfg(jetty_options.jfr_depth, jetty_options.transport_mode, Func::SecureRandUInt32());
    if (UNLIKELY(context->CreateJfr(jfrCfg, jfc, jfr) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to create jfr while creating physical jetty");
        return UBS_ERROR;
    }

    /* step3: create the jetty over the jfs and jfr */
    urma_jetty_cfg_t jettyCfg = context->CreateJettyCfg();
    if (UNLIKELY(context->CreateJetty(jettyCfg, jetty_options.tp_type, jfs, jfr, jetty) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to create jetty while creating physical jetty");
        return UBS_ERROR;
    }

    return UBS_OK;
}
} // namespace urma
} // namespace ubs
} // namespace ock

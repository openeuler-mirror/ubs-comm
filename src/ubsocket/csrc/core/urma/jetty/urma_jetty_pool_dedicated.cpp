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
#include "urma_jetty_pool_dedicated.h"

#include "urma_jetty_dedicated.h"

namespace ock {
namespace ubs {
namespace urma {
Result UrmaDedicatedJettyPool::VerifyOptions(const UrmaJettyPoolOptions &options) noexcept
{
    /* only the queue depth is used by the dedicated mode */
    if (options.jfs_depth == 0 || options.jfs_depth > 32 * SIZE_1K) {
        UBS_VLOG_ERR("Invalid jfs queue depth(%u), which must be in (0, 32K]",
                     static_cast<uint32_t>(options.jfs_depth));
        return UBS_INVALID_PARAM;
    }

    if (options.jfr_depth == 0 || options.jfr_depth > 32 * SIZE_1K) {
        UBS_VLOG_ERR("Invalid jfr queue depth(%u), which must be in (0, 32K]",
                     static_cast<uint32_t>(options.jfr_depth));
        return UBS_INVALID_PARAM;
    }

    return UBS_OK;
}

Result UrmaDedicatedJettyPool::Init(const UrmaJettyPoolOptions &options) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Dedicated jetty pool is already initialized");
        return UBS_OK;
    }

    auto result = VerifyOptions(options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to initialize dedicated jetty pool as options are invalid");
        return result;
    }

    options_ = options;
    inited_ = true;

    UBS_VLOG_DEBUG("Dedicated jetty pool is initialized with jfs depth(%u) and jfr depth(%u)",
                   static_cast<uint32_t>(options_.jfs_depth), static_cast<uint32_t>(options_.jfr_depth));
    return UBS_OK;
}

void UrmaDedicatedJettyPool::UnInit() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("Dedicated jetty pool is not initialized");
        return;
    }

    /*
     * every jetty handed out by this pool is owned by its caller, so there is nothing to destroy
     * here, the remaining jetties are released when their last reference is dropped
     */
    inited_ = false;

    UBS_VLOG_DEBUG("Dedicated jetty pool is uninitialized");
}

Result UrmaDedicatedJettyPool::AcquireJetty(const UrmaJfcPtr &jfc, UrmaJettyOptions &jetty_options,
                                        UrmaAbstractJettyPtr &jetty) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Failed to get jetty as the dedicated jetty pool is not initialized");
        return UBS_ERROR;
    }
    jetty_options.jfs_depth = options_.jfs_depth;
    jetty_options.jfr_depth = options_.jfr_depth;
    UrmaJettyPtr rawJetty;
    auto result = CreatePhysicalJetty(jfc, jetty_options, rawJetty);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to get jetty from the dedicated jetty pool");
        return result;
    }

    auto dedicated = MakeRef<UrmaDedicatedJetty>(rawJetty);
    if (UNLIKELY(dedicated == nullptr)) {
        UBS_VLOG_ERR("Failed to allocate dedicated jetty while getting jetty from the dedicated jetty pool");
        return UBS_ERROR;
    }

    jetty = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicated);

    UBS_VLOG_TRACE("Got dedicated jetty with id(%u)", jetty->JettyId());
    return UBS_OK;
}

void UrmaDedicatedJettyPool::ReleaseJetty(const UrmaAbstractJettyPtr &jetty) noexcept
{
    if (UNLIKELY(jetty == nullptr)) {
        UBS_VLOG_DEBUG("Nothing to do as the returned jetty is null");
        return;
    }

    /* no jetty is pooled in the dedicated mode, so returning it means the physical jetty is freed */
    jetty->Destroy();
}
} // namespace urma
} // namespace ubs
} // namespace ock

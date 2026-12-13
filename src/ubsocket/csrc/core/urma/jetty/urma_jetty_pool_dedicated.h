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
#ifndef UBS_COMM_URMA_DEDICATED_JETTY_POOL_H
#define UBS_COMM_URMA_DEDICATED_JETTY_POOL_H

#include <mutex>

#include "urma_jetty_abstract.h"
#include "urma_jetty_pool_abstract.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty pool that creates one physical jetty for every request
 *
 * Nothing is pre-created: each @see GetJetty() call builds a new jfs, jfr and jetty trio bound to
 * the given jfc, so connections never share hardware queues. Returning a jetty destroys its
 * physical jetty.
 */
class UrmaDedicatedJettyPool : public UrmaAbstractJettyPool {
public:
    UrmaDedicatedJettyPool() noexcept = default;
    ~UrmaDedicatedJettyPool() override = default;

    Result Init(const UrmaJettyPoolOptions &options) noexcept override;

    void UnInit() noexcept override;

    Result AcquireJetty(const UrmaJfcPtr &jfc, UrmaJettyOptions &jetty_options,
                        UrmaAbstractJettyPtr &jetty) noexcept override;

    void ReleaseJetty(const UrmaAbstractJettyPtr &jetty) noexcept override;

private:
    /**
     * @brief Verify the options that the dedicated mode depends on
     *
     * @param options  [in] options given by Init()
     *
     * @return UBS_OK if valid, UBS_INVALID_PARAM otherwise
     */
    static Result VerifyOptions(const UrmaJettyPoolOptions &options) noexcept;

private:
    std::mutex mutex_;               /* protect all members below */
    bool inited_ = false;            /* inited or not */
    UrmaJettyPoolOptions options_{}; /* options given by Init() */
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_DEDICATED_JETTY_POOL_H

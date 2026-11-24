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
#ifndef UBS_COMM_URMA_ABSTRACT_JETTY_POOL_H
#define UBS_COMM_URMA_ABSTRACT_JETTY_POOL_H

#include "urma_jetty_abstract.h"
#include "urma_jetty_types.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty pool interface
 *
 * A pool owns the lifecycle of the physical jetties. The dedicated implementation creates one
 * physical jetty for every request, while the shared implementation hands several requests the
 * same pre-created physical jetty(s).
 */
class UrmaAbstractJettyPool : public Referable32 {
public:
    /**
     * @brief Create a concrete jetty pool by the given type
     *
     * @param id     [in] id of the pool, only used by the log
     * @param type   [in] dedicated or shared
     * @param flags  [in] reserved flags, must be 0
     *
     * @return the created pool, nullptr if the type is invalid or memory is not enough
     */
    static UrmaAbstractJettyPoolPtr CreatePool(uint16_t id, UrmaJettyType type, uint32_t flags);

public:
    ~UrmaAbstractJettyPool() override = default;

    /**
     * @brief Initialize the pool with the given options
     *
     * The shared implementation creates its physical jetties eagerly in Init() (reusing the
     * poller jfc) and prefills its shared jfr(s);  therefore requires the backend io buffer pool (allocator)
     * to be initialized before Init() is called.
     *
     * @param options  [in] options of the pool, verified before being stored
     *
     * @return UBS_OK if initialized, UBS_INVALID_PARAM if options are invalid,
     * UBS_ERROR if the pool is not initialized
     */
    virtual Result Init(const UrmaJettyPoolOptions &options) noexcept = 0;

    /**
     * @brief Destroy all the physical jetties created by the pool
     *
     * Calling it on a pool that is not initialized is safe and does nothing.
     */
    virtual void UnInit() noexcept = 0;

    /**
     * @brief Get a jetty bound to the given jfc
     *
     * @param jfc         [in] jfc the underlying jfs and jfr are bound to
     * @param jetty_options  [in] the negotiated trans mode, tp type and link priority of the connection
     * @param jetty       [out] the jetty got, must be given back by @see ReleaseJetty()
     *
     * @return UBS_OK if got, UBS_INVALID_PARAM if jfc is null or has no context,
     * UBS_ERROR if the pool is not initialized or creating the jetty failed
     */
    virtual Result AcquireJetty(const UrmaJfcPtr &jfc, UrmaJettyOptions &jetty_options,
                            UrmaAbstractJettyPtr &jetty) noexcept = 0;

    /**
     * @brief Give a jetty back to the pool
     *
     * The dedicated implementation destroys the physical jetty, the shared implementation only
     * drops the reference as the physical jetty is still owned by the pool.
     *
     * @param jetty  [in] jetty got from @see GetJetty(), null is allowed and does nothing
     */
    virtual void ReleaseJetty(const UrmaAbstractJettyPtr &jetty) noexcept = 0;

protected:
    /**
     * @brief Create one physical jetty, i.e. a jfs, a jfr and a jetty over them, bound to the given jfc
     *
     * Centralizes the creation sequence shared by the dedicated and the shared pool, so the two
     * implementations cannot drift apart. Every physical jetty owns its own jfs and jfr: no jfr
     * is shared between jetties, not even inside the shared pool.
     *
     * @param jfc         [in] jfc the jfs and jfr are bound to
     * @param jetty_options  [in] the trans mode, tp type, link priority and the resolved queue
     *                       depths of the jfs/jfr; the caller merges the pool-level defaults into
     *                       the per-call options before calling
     * @param jetty       [out] the created physical jetty; the jfs and jfr are reachable via
     *                       @see UrmaJetty::Jfs() / UrmaJetty::Jfr()
     *
     * @return UBS_OK if created, UBS_INVALID_PARAM if jfc is null, has no context or the depths
     * are zero, UBS_ERROR if creating the jfs, jfr or jetty failed
     */
    static Result CreatePhysicalJetty(const UrmaJfcPtr &jfc, const UrmaJettyOptions &jetty_options,
                                      UrmaJettyPtr &jetty) noexcept;
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_ABSTRACT_JETTY_POOL_H

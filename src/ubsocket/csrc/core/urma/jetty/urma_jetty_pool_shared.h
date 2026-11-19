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
#ifndef UBS_COMM_URMA_SHARED_JETTY_POOL_H
#define UBS_COMM_URMA_SHARED_JETTY_POOL_H

#include <mutex>
#include <vector>

#include "urma_jetty_abstract.h"
#include "urma_jetty_pool_abstract.h"
#include "urma_jetty_shared_types.h"

namespace ock {
namespace ubs {
namespace urma {
/**
 * @brief Jetty pool that shares a few physical jetties among many connections
 */
class UrmaSharedJettyPool : public UrmaAbstractJettyPool {
public:
    UrmaSharedJettyPool() noexcept = default;
    ~UrmaSharedJettyPool() override = default;

    Result Init(const UrmaJettyPoolOptions &options) noexcept override;

    void UnInit() noexcept override;

    Result AcquireJetty(const UrmaJfcPtr &jfc, UrmaJettyOptions &jetty_options,
                        UrmaAbstractJettyPtr &jetty) noexcept override;

    void ReleaseJetty(const UrmaAbstractJettyPtr &jetty) noexcept override;

    /**
     * @brief Pick a send pJetty of the given ctx together with a fallback candidate
     *
     * @param ctx              [in] context whose send bucket is picked from
     * @param is_ctrl          [in] true picks the ctx's reserved ctrl-only jetty when the pool
     *                              isolates the ctrl channel, falling back to the shared range otherwise
     * @param main_jetty            [out] the picked physical jetty with its forced-completion flag
     * @param candidate_jetty  [out] the next physical jetty of the same round-robin range, to be
     *                              used only when the post on the main jetty failed; its jetty is
     *                              null when the ctx owns a single usable send jetty, so the
     *                              caller skips the fallback post
     */
    Result PickSendJetty(const UrmaContextPtr &ctx, bool is_ctrl, UrmaSendJettyPick &main_jetty,
                         UrmaSendJettyPick &candidate_jetty) noexcept;

private:
    /**
     * @brief Effective send pJetty count given the requested pool size and the ctx count
     *
     * Every pool resource context must own at least one send pJetty; with ctrl-channel isolation
     * on, every ctx must own two (one reserved ctrl jetty + at least one data jetty).
     *
     * @param requested    [in] pool size asked for (UBS_JETTY_POOL_SHARED_TX_COUNT), must be non-zero
     * @param ctx_count     [in] number of pool resource contexts the pool serves
     * @param isolate_ctrl  [in] whether the ctrl channel is isolated
     *                        (UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED)
     *
     * @return at least ctxCount (2x with isolation), capped at SHARED_TX_COUNT_MAX
     */
    static uint32_t EffectiveSendCount(uint32_t requested, uint32_t ctx_count, bool isolate_ctrl) noexcept;

    /**
     * @brief Verify the options that the shared mode depends on
     *
     * @param options  [in] options given by Init()
     *
     * @return UBS_OK if valid, UBS_INVALID_PARAM otherwise
     */
    static Result VerifyOptions(const UrmaJettyPoolOptions &options) noexcept;

    /**
     * @brief Destroy every pooled resource, safe on a partially initialized pool
     */
    void UnInitInner() noexcept;

    /**
     * @brief Prefill recv wrs for every recv jetty
     *
     * @return UBS_OK if prefilled, UBS_ERROR if the pool is not initialized, the allocator is
     * not ready or posting failed on any recv jetty
     */
    Result PrefillRxWr() noexcept;

private:
    std::mutex mutex_;                  /* protect all members below */
    bool inited_ = false;               /* inited or not */
    UrmaJettyPoolOptions options_{};    /* options given by Init() */
    UrmaJettySlotBuckets slot_buckets_; /* send/recv pJetty slots buckets */
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SHARED_JETTY_POOL_H

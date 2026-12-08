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

    /*
     * Shared conn-buf recv-page helpers. The jfr_index is ReceiverCRContext.with_buf.jfr_index;
     * buf_index is the global recv page index inside IntermediateBufPool.
     */
    bool ResolveRecvPage(uint32_t jfr_index, uint32_t buf_index, void *&page) noexcept;
    bool RepostRecvPage(uint32_t jfr_index, uint32_t buf_index) noexcept;
    void ReleaseRecvPage(uint32_t buf_index) noexcept;
    bool RepostCtrlRecv(const UrmaJettyPtr &ctrl_jetty, const UrmaContextPtr &ctx) noexcept;
    uint32_t GetRecvPageSize() const noexcept;

    bool CollectPoolStat(std::vector<UrmaJettyPoolCtxInfo> &ctxs,
                         std::vector<UrmaJettyPoolStatRow> &rows) noexcept override;

    /**
     * @brief Rebuild one send slot with a fresh physical jetty
     *
     * @param slot  [in] the faulty send slot (data or isolated ctrl), its jetty must be alive
     *
     * @return UBS_OK if rebuilt, UBS_ERROR if the pool is not initialized, the jfc selection
     * or the physical jetty creation failed
     */
    Result RebuildSendJetty(UrmaSendJettySlot &slot) noexcept;

    /**
     * @brief Find the send slot currently backed by the given physical jetty id
     *
     * @param ctx        [in] the ctx the slot belongs to
     * @param jetty_id   [in] jetty id
     *
     * @return Send Jetty Slot, nullptr when the id is not on a pooled send slot of the ctx
     */
    UrmaSendJettySlot *FindSendSlotByJettyId(const UrmaContextPtr &ctx, uint32_t jetty_id) noexcept;

    /**
     * @brief Drain the outstanding send WQEs of a flushed pooled send jetty
     *
     * @param ctx            [in] the ctx the flushed jetty belongs to (as polled by the caller)
     * @param jetty_id       [in] cr.local_id of the flushed jetty
     * @param on_drained_cr  [in] callback invoked for each routable drained error CR
     */
    void DrainFlushedJetty(const UrmaContextPtr &ctx, uint32_t jetty_id,
                           const DrainCrHandler &on_drained_cr) noexcept override;

    std::vector<UrmaSendJettySlotBucket> &SendBuckets() noexcept
    {
        return slot_buckets_.SendBuckets();
    }

    std::vector<UrmaSendJettySlotBucket> &CtrlSendBuckets() noexcept
    {
        return slot_buckets_.CtrlSendBuckets();
    }

private:
    /**
     * @brief Effective send pJetty count given the requested pool size and the ctx count
     *
     * Every pool resource context must own at least one send pJetty. With ctrl-channel isolation
     * on, the pool additionally creates a ctrl send bucket per ctx mirroring the data send bucket
     * in slot count, so the total tx jetties double while the data budget keeps its full size —
     * hence the data floor does not depend on the isolation switch.
     *
     * @param requested  [in] pool size asked for (UBS_JETTY_POOL_SHARED_TX_COUNT), must be non-zero
     * @param ctx_count  [in] number of pool resource contexts the pool serves
     *
     * @return at least ctxCount, capped at SHARED_TX_COUNT_MAX
     */
    static uint32_t EffectiveSendCount(uint32_t requested, uint32_t ctx_count) noexcept;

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
    Result PrefillConnBufRxWr() noexcept;

    bool PostBufferedRecv(const UrmaRecvJettySlot &slot, uint32_t buf_index) noexcept;
    bool PostEmptyRecv(const UrmaJettyPtr &jetty, const UrmaContextPtr &ctx) noexcept;

private:
    std::mutex mutex_;                  /* protect all members below */
    bool inited_ = false;               /* inited or not */
    UrmaJettyPoolOptions options_{};    /* options given by Init() */
    uint32_t complete_period_ = 0;      /* one CQE per complete_period_ posts on a send jetty,
                                         * jfs_depth/4, frozen after Init */
    UrmaJettySlotBuckets slot_buckets_; /* send/recv pJetty slots buckets */
    IntermediateBufPool *conn_buf_pool_ = nullptr; /* global send/recv arena owner (shared conn-buf) */
};
} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_SHARED_JETTY_POOL_H

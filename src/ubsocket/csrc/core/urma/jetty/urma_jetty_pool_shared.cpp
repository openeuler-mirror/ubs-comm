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
#include "urma_jetty_pool_shared.h"

#include <algorithm>
#include <cstdio>
#include <string>

#include "core/urma/urma_backend.h"
#include "core/urma/urma_resource_reaper.h"
#include "core/urma/urma_inter_buf_pool.h"
#include "core/urma/urma_setting.h"
#include "urma_jetty_pool_house_keeper.h"
#include "urma_jetty_shared.h"
#include "urma_jetty_shared_types.h"
#include "urma_target_jetty_table.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

void DestroyJetties(std::vector<std::vector<UrmaJettyPtr>> &jetties_per_ctx) noexcept
{
    for (auto &jetties : jetties_per_ctx) {
        for (auto &jetty : jetties) {
            if (jetty != nullptr) {
                jetty->Destroy();
            }
        }
        jetties.clear();
    }
}

template <typename BucketType>
Result SetupBucket(BucketType &bucket, const UrmaContextPtr &ctx, const std::vector<UrmaJettyPtr> &jetties,
                   uint32_t bucket_index, uint32_t global_base = 0) noexcept
{
    bucket.ctx = ctx;
    using SlotType = typename std::remove_reference_t<decltype(bucket.slots)>::value_type;

    bucket.slots.clear();
    bucket.slots.reserve(jetties.size());

    uint32_t global_index = global_base;
    for (const auto &jetty : jetties) {
        SlotType slot;
        slot.jetty = jetty;
        slot.bucket_index = bucket_index;
        slot.global_index = global_index++;
        bucket.slots.push_back(slot);
    }
    return UBS_OK;
}

uint32_t PickHealthySendSlot(std::vector<UrmaSendJettySlot> &slots, uint32_t local_fd) noexcept
{
    const uint32_t size = static_cast<uint32_t>(slots.size());
    const uint32_t start = HashSlotIndex(local_fd, size);
    uint32_t idx = start;
    for (uint32_t i = 0; i < size; ++i) {
        if (slots[idx].state.LoadState() == JettyHealthState::HEALTHY) {
            return idx;
        }
        if (++idx == size) {
            idx = 0;
        }
    }
    return size;
}

/*
 * Round-robin pick over one ctx's recv bucket. Recv picks happen once per connection bind, are
 * never ctrl (recv buckets carry no reserved ctrl slot). Send picks are resolved once per
 * connection by UrmaJettySlotBuckets::ResolveSendJetty() instead — they carry no per-post work
 * at all beyond the per-jetty cadence bump.
 */
template <typename BucketType, typename SlotType>
Result PickSlotRR(std::vector<BucketType> &buckets, const UrmaContextPtr &context, SlotType *out_slot) noexcept
{
    if (UNLIKELY(context == nullptr || out_slot == nullptr)) {
        UBS_VLOG_ERR("Failed to pick jetty slot as the context or the out slot is null");
        return UBS_INVALID_PARAM;
    }
    if (UNLIKELY(buckets.empty())) {
        UBS_VLOG_ERR("Failed to pick jetty slot as the slot buckets are not initialized");
        return UBS_ERROR;
    }

    for (size_t i = 0; i < buckets.size(); i++) {
        auto &bucket = buckets[i];
        if (bucket.ctx != context) {
            continue;
        }
        if (UNLIKELY(bucket.slots.empty())) {
            UBS_VLOG_ERR("Failed to pick jetty slot as the bucket of the context is empty");
            return UBS_ERROR;
        }

        const uint32_t slot_idx = FetchAddRoundRobin(bucket.slot_index, static_cast<uint32_t>(bucket.slots.size()));
        auto &picked = bucket.slots[slot_idx];
        out_slot->jetty = picked.jetty;
        out_slot->bucket_index = static_cast<uint32_t>(i);
        out_slot->global_index = picked.global_index;
        return UBS_OK;
    }

    UBS_VLOG_ERR("Failed to pick jetty slot as the context does not belong to the slot buckets");
    return UBS_INVALID_PARAM;
}
} // namespace

Result UrmaSharedJettyPool::VerifyOptions(const UrmaJettyPoolOptions &options) noexcept
{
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

    if (options.init_jetty_count == 0) {
        UBS_VLOG_ERR("Invalid init jetty count(%u), which must not be in 0",
                     static_cast<uint32_t>(options.init_jetty_count));
        return UBS_INVALID_PARAM;
    }

    if (options.max_jetty_count < options.init_jetty_count) {
        UBS_VLOG_ERR("Invalid max jetty count(%u), which must be larger than init jetty count",
                     static_cast<uint32_t>(options.max_jetty_count));
        return UBS_INVALID_PARAM;
    }

    return UBS_OK;
}

Result UrmaSharedJettyPool::Init(const UrmaJettyPoolOptions &options) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Shared jetty pool is already initialized");
        return UBS_OK;
    }

    auto result = VerifyOptions(options);
    if (UNLIKELY(result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to initialize shared jetty pool as options are invalid");
        return result;
    }

    if (UNLIKELY(options.context_pool == nullptr)) {
        UBS_VLOG_ERR("Failed to initialize shared jetty pool as no context pool is given");
        return UBS_INVALID_PARAM;
    }

    if (UNLIKELY(options.poller_set == nullptr)) {
        UBS_VLOG_ERR("Failed to initialize shared jetty pool as no poller set is given, "
                     "the shared pool reuses the poller jfc and never creates one");
        return UBS_INVALID_PARAM;
    }

    /* healthy ctx snapshot */
    std::vector<UrmaContextPtr> snapshot_ctxs;
    for (const auto &ctx : options.context_pool->SortedContexts()) {
        if (ctx != nullptr && !ctx->IsBadPort()) {
            snapshot_ctxs.push_back(ctx);
        }
    }
    if (UNLIKELY(snapshot_ctxs.empty())) {
        UBS_VLOG_ERR("Failed to initialize shared jetty pool as no healthy context is found");
        return UBS_ERROR;
    }

    uint8_t link_priority = (UrmaSetting::UBS_LINK_PRIORITY == UBSOCKET_LINK_PRIORITY_NOT_SET) ?
                                UINT8_MAX :
                                static_cast<uint8_t>(UrmaSetting::UBS_LINK_PRIORITY);
    UrmaJettyOptions recv_jetty_options; /* defaults: URMA_TM_RM, URMA_CTP, priority not set */
    recv_jetty_options.jfs_depth = URMA_IDLE_JETTY_DEPTH;
    recv_jetty_options.jfr_depth = options.jfr_depth;
    recv_jetty_options.link_priority = link_priority;

    UrmaJettyOptions send_jetty_options;
    send_jetty_options.jfs_depth = options.jfs_depth;
    send_jetty_options.jfr_depth = URMA_IDLE_JETTY_DEPTH;
    send_jetty_options.link_priority = link_priority;

    UrmaJettyOptions ctrl_send_jetty_options;
    ctrl_send_jetty_options.jfs_depth = URMA_MAX_JFS_DEPTH;
    ctrl_send_jetty_options.jfr_depth = URMA_IDLE_JETTY_DEPTH;
    ctrl_send_jetty_options.link_priority = link_priority;

    const uint32_t ctx_count = static_cast<uint32_t>(snapshot_ctxs.size());
    const uint32_t rx_jetty_per_ctx = std::max(1u, options.shared_rx_count / ctx_count);
    if (rx_jetty_per_ctx * ctx_count != options.shared_rx_count) {
        UBS_VLOG_WARN("Requested total jfr count(%u) does not divide pool ctx count(%u): each ctx owns %u jfr, "
                      "actual total(%u)",
                      options.shared_rx_count, ctx_count, rx_jetty_per_ctx, rx_jetty_per_ctx * ctx_count);
    }

    const bool isolate_ctrl = UrmaSetting::UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED;
    const uint32_t tx_jetty_count = EffectiveSendCount(options.init_jetty_count, ctx_count);
    if (tx_jetty_count != options.init_jetty_count) {
        UBS_VLOG_WARN("Jetty pool size(%u) is smaller than the per-ctx floor(ctx(%u): at least one send jetty), "
                      "raised to %u",
                      static_cast<uint32_t>(options.init_jetty_count), ctx_count, tx_jetty_count);
    }

    std::vector<std::vector<UrmaJettyPtr>> recv_jetties_per_ctx(ctx_count);
    std::vector<std::vector<UrmaJettyPtr>> ctrl_recv_jetties_per_ctx(ctx_count);
    std::vector<std::vector<UrmaJettyPtr>> send_jetties_per_ctx(ctx_count);
    std::vector<std::vector<UrmaJettyPtr>> ctrl_send_jetties_per_ctx(ctx_count);
    auto failInit = [&](Result r) noexcept {
        DestroyJetties(recv_jetties_per_ctx);
        DestroyJetties(ctrl_recv_jetties_per_ctx);
        DestroyJetties(send_jetties_per_ctx);
        DestroyJetties(ctrl_send_jetties_per_ctx);
        UnInitInner();
        return r;
    };

    for (uint32_t i = 0; i < ctx_count; i++) {
        const auto &ctx = snapshot_ctxs[i];
        auto createOnNextJfc = [&](const UrmaJettyOptions &jetty_options, UrmaJettyPtr &jetty) -> Result {
            UrmaJfcPtr jfc;
            if (UNLIKELY(options.poller_set->SelectJfc(ctx, jfc) != UBS_OK || jfc == nullptr)) {
                UBS_VLOG_ERR("Failed to select the poller jfc on ctx(%u) while initializing shared jetty pool", i);
                return UBS_ERROR;
            }
            auto result = CreatePhysicalJetty(jfc, jetty_options, jetty);
            if (UNLIKELY(result != UBS_OK)) {
                UBS_VLOG_ERR("Failed to create the physical jetty on ctx(%u) while initializing shared jetty pool", i);
            }
            return result;
        };

        recv_jetties_per_ctx[i].reserve(rx_jetty_per_ctx);
        for (uint32_t r = 0; r < rx_jetty_per_ctx; r++) {
            UrmaJettyPtr raw_recv_jetty;
            if (UNLIKELY(createOnNextJfc(recv_jetty_options, raw_recv_jetty) != UBS_OK)) {
                return failInit(UBS_ERROR);
            }
            recv_jetties_per_ctx[i].push_back(raw_recv_jetty);
        }

        ctrl_recv_jetties_per_ctx[i].reserve(rx_jetty_per_ctx);
        for (uint32_t r = 0; r < rx_jetty_per_ctx; r++) {
            UrmaJettyPtr raw_ctrl_jetty;
            if (UNLIKELY(createOnNextJfc(recv_jetty_options, raw_ctrl_jetty) != UBS_OK)) {
                return failInit(UBS_ERROR);
            }
            ctrl_recv_jetties_per_ctx[i].push_back(raw_ctrl_jetty);
        }

        const uint32_t tx_bucket_size = tx_jetty_count / ctx_count + (i < tx_jetty_count % ctx_count ? 1 : 0);
        send_jetties_per_ctx[i].reserve(tx_bucket_size);
        for (uint32_t j = 0; j < tx_bucket_size; j++) {
            UrmaJettyPtr raw_send_jetty;
            if (UNLIKELY(createOnNextJfc(send_jetty_options, raw_send_jetty) != UBS_OK)) {
                return failInit(UBS_ERROR);
            }
            send_jetties_per_ctx[i].push_back(raw_send_jetty);
        }

        if (isolate_ctrl) {
            ctrl_send_jetties_per_ctx[i].reserve(tx_bucket_size);
            for (uint32_t j = 0; j < tx_bucket_size; j++) {
                UrmaJettyPtr raw_ctrl_send_jetty;
                if (UNLIKELY(createOnNextJfc(ctrl_send_jetty_options, raw_ctrl_send_jetty) != UBS_OK)) {
                    return failInit(UBS_ERROR);
                }
                ctrl_send_jetties_per_ctx[i].push_back(raw_ctrl_send_jetty);
            }
        }
    }

    result = slot_buckets_.Init(snapshot_ctxs, send_jetties_per_ctx, ctrl_send_jetties_per_ctx, recv_jetties_per_ctx,
                                ctrl_recv_jetties_per_ctx, isolate_ctrl);
    if (UNLIKELY(result != UBS_OK)) {
        return failInit(UBS_ERROR);
    }

    options_ = options;
    conn_buf_pool_ = options.conn_buf_pool;
    /* one CQE per jfs_depth/4 posts; the options are frozen after Init, so is the period */
    complete_period_ = std::max(1U, options_.jfs_depth / 4U);
    inited_ = true;

    /* should execute after io buffer pool initialization */
    result = PrefillRxWr();
    if (UNLIKELY(result != UBS_OK)) {
        UnInitInner();
        inited_ = false;
        return UBS_ERROR;
    }

    if (UNLIKELY(UrmaJettyPoolHouseKeeper::Instance().Start(UrmaSharedJettyPoolPtr(this)) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to start the jetty pool house keeper");
        UnInitInner();
        inited_ = false;
        return UBS_ERROR;
    }

    UBS_VLOG_INFO("Shared jetty pool initialized: ctx(%u), data send jetty(%u), ctrl send jetty(%u), data/ctrl jfr(%u) "
                  "per ctx, total jfr(%u), ctrl channel(%s), conn-buf pool(%s)",
                  ctx_count, tx_jetty_count, isolate_ctrl ? tx_jetty_count : 0U, rx_jetty_per_ctx,
                  rx_jetty_per_ctx * ctx_count,
                  isolate_ctrl ? "isolated" : "shared with data",
                  conn_buf_pool_ != nullptr ? "on" : "off");
    return UBS_OK;
}

void UrmaSharedJettyPool::UnInitInner() noexcept
{
    for (const auto &bucket : slot_buckets_.SendBuckets()) {
        for (const auto &slot : bucket.slots) {
            if (slot.jetty != nullptr) {
                slot.jetty->Destroy();
            }
        }
    }
    for (const auto &bucket : slot_buckets_.CtrlSendBuckets()) {
        for (const auto &slot : bucket.slots) {
            if (slot.jetty != nullptr) {
                slot.jetty->Destroy();
            }
        }
    }
    for (const auto &bucket : slot_buckets_.RecvBuckets()) {
        for (const auto &slot : bucket.slots) {
            if (slot.jetty != nullptr) {
                slot.jetty->Destroy();
            }
        }
    }
    for (const auto &bucket : slot_buckets_.CtrlRecvBuckets()) {
        for (const auto &slot : bucket.slots) {
            if (slot.jetty != nullptr) {
                slot.jetty->Destroy();
            }
        }
    }
    slot_buckets_.UnInit();
}

void UrmaSharedJettyPool::UnInit() noexcept
{
    UrmaJettyPoolHouseKeeper::Instance().Stop();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        UBS_VLOG_DEBUG("Shared jetty pool is not initialized");
        return;
    }

    UnInitInner();
    inited_ = false;

    UBS_VLOG_DEBUG("Shared jetty pool is uninitialized");
}

Result UrmaSharedJettyPool::PrefillRxWr() noexcept
{
    auto *allocator = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(allocator == nullptr)) {
        UBS_VLOG_ERR("Failed to prefill the shared jfr watermark as the io buffer pool is not ready");
        return UBS_ERROR;
    }
    if (conn_buf_pool_ != nullptr) {
        return PrefillConnBufRxWr();
    }

    const uint32_t depth = options_.jfr_depth;
    urma_jfr_wr_t *badWr = nullptr;
    const auto &recv_buckets = slot_buckets_.RecvBuckets();
    for (size_t i = 0; i < recv_buckets.size(); i++) {
        const auto &ctx = recv_buckets[i].ctx;
        urma_sge_t sge{};
        sge.tseg = allocator->get_local_target_seg(ctx, allocator->get_local_start_addr());
        if (UNLIKELY(sge.tseg == nullptr)) {
            UBS_VLOG_ERR("Failed to resolve the pool-local target seg on ctx(%zu) while prefilling jfr wr", i);
            return UBS_ERROR;
        }
        urma_jfr_wr_t wr{};
        wr.src.sge = &sge;
        wr.src.num_sge = 1;
        wr.user_ctx = ReceiverCRContext(0).value;
        wr.next = nullptr;

        const auto &recv_slots = recv_buckets[i].slots;
        for (size_t r = 0; r < recv_slots.size(); r++) {
            for (uint32_t j = 0; j < depth; j++) {
                if (UNLIKELY(recv_slots[r].jetty->PostRecvWr(&wr, &badWr) != URMA_SUCCESS)) {
                    UBS_SLOG_ERR("[URMA_API] Failed to post recv wr for the jfr on ctx(" << i << "), jfr(" << r
                                                                                         << "), idx(" << j << ")");
                    return UBS_ERROR;
                }
            }
        }
    }

    const auto &ctrl_buckets = slot_buckets_.CtrlRecvBuckets();

    const uint32_t ctrl_depth = options_.jfr_depth;
    for (const auto &bucket : ctrl_buckets) {
        for (const auto &slot : bucket.slots) {
            for (uint32_t j = 0; j < ctrl_depth; j++) {
                if (UNLIKELY(!PostEmptyRecv(slot.jetty, bucket.ctx))) {
                    UBS_VLOG_ERR("Failed to prefill ctrl recv wr on ctx");
                    return UBS_ERROR;
                }
            }
        }
    }

    UBS_VLOG_INFO("Shared Recv WR prefilled: ctx(%zu), jfr(%zu) per ctx, depth(%u) recv WRs each", recv_buckets.size(),
                  recv_buckets.empty() ? 0 : recv_buckets[0].slots.size(), static_cast<unsigned>(depth));
    return UBS_OK;
}

Result UrmaSharedJettyPool::PrefillConnBufRxWr() noexcept
{
    if (UNLIKELY(conn_buf_pool_ == nullptr)) {
        UBS_VLOG_ERR("Shared conn-buf pool is not set while prefilling recv wr");
        return UBS_ERROR;
    }
    /* Prefill the RX share of the unified pool: total = jetties * UBS_CONN_SHARED_BUF_PAGE_COUNT, and
     * UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT (default 75%) of each jfr's share is pre-posted for RX; the rest
     * is the SEND cap. */
    const uint32_t configured_count = UrmaSetting::UBS_CONN_SHARED_BUF_PAGE_COUNT;
    const uint64_t target_depth = CalcConnBufRxPageCount(configured_count);
    const uint32_t data_depth = CalcConnBufRxPrefillDepth(configured_count, URMA_MAX_JFC_DEPTH);
    if (UNLIKELY(static_cast<uint64_t>(data_depth) < target_depth)) {
        UBS_VLOG_WARN("Shared conn-buf RX prefill depth capped by jfr depth: target(%llu) actual(%u)",
                      static_cast<unsigned long long>(target_depth), data_depth);
    }
    const auto &recv_buckets = slot_buckets_.RecvBuckets();
    uint64_t recv_slots = 0;
    for (const auto &bucket : recv_buckets) {
        recv_slots += bucket.slots.size();
    }
    const uint64_t required_pages = recv_slots * data_depth;
    if (UNLIKELY(required_pages > conn_buf_pool_->GetBufCount())) {
        UBS_VLOG_ERR("Shared conn-buf arena too small: required pages(%llu), arena pages(%u)",
                     static_cast<unsigned long long>(required_pages), conn_buf_pool_->GetBufCount());
        return UBS_ERROR;
    }
    for (const auto &bucket : recv_buckets) {
        for (const auto &slot : bucket.slots) {
            for (uint32_t j = 0; j < data_depth; j++) {
                uint32_t buf_index = 0;
                void *page = nullptr;
                if (UNLIKELY(!conn_buf_pool_->AllocateBuf(BufDirection::RECV, buf_index, page))) {
                    UBS_VLOG_ERR("Shared conn-buf recv arena exhausted while prefilling jfr(%u)", slot.global_index);
                    return UBS_ERROR;
                }
                if (UNLIKELY(!PostBufferedRecv(slot, buf_index))) {
                    conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
                    UBS_VLOG_ERR("Failed to post shared conn-buf recv wr, jfr(%u), page(%u)", slot.global_index,
                                 buf_index);
                    return UBS_ERROR;
                }
            }
        }
    }

    const auto &ctrl_buckets = slot_buckets_.CtrlRecvBuckets();
    const uint32_t ctrl_depth = options_.jfr_depth;
    for (const auto &bucket : ctrl_buckets) {
        for (const auto &slot : bucket.slots) {
            for (uint32_t j = 0; j < ctrl_depth; j++) {
                if (UNLIKELY(!PostEmptyRecv(slot.jetty, bucket.ctx))) {
                    UBS_VLOG_ERR("Failed to prefill shared conn-buf ctrl recv wr");
                    return UBS_ERROR;
                }
            }
        }
    }
    UBS_VLOG_INFO("Shared conn-buf recv prefilled: data depth(%u), ctrl depth(%u), recv pages(%u)", data_depth,
                  ctrl_depth, conn_buf_pool_->GetFreeBufCount());
    return UBS_OK;
}

bool UrmaSharedJettyPool::PostBufferedRecv(const UrmaRecvJettySlot &slot, uint32_t buf_index) noexcept
{
    if (UNLIKELY(conn_buf_pool_ == nullptr || slot.jetty == nullptr)) {
        return false;
    }
    void *page = conn_buf_pool_->ResolveBuf(buf_index);
    if (UNLIKELY(page == nullptr)) {
        return false;
    }
    auto *io_pool = conn_buf_pool_->GetIoBufPool().Get();
    if (UNLIKELY(io_pool == nullptr)) {
        return false;
    }
    urma_target_seg_t *tseg = io_pool->get_local_target_seg(slot.jetty->Context(), reinterpret_cast<uintptr_t>(page));
    if (UNLIKELY(tseg == nullptr)) {
        return false;
    }

    urma_sge_t sge{};
    sge.addr = reinterpret_cast<uint64_t>(page);
    sge.len = conn_buf_pool_->GetPageSize();
    sge.tseg = tseg;
    urma_jfr_wr_t wr{};
    wr.src.sge = &sge;
    wr.src.num_sge = 1;
    wr.user_ctx = ReceiverCRContext(slot.global_index, buf_index).value;
    urma_jfr_wr_t *badWr = nullptr;
    return slot.jetty->PostRecvWr(&wr, &badWr) == URMA_SUCCESS;
}

bool UrmaSharedJettyPool::PostEmptyRecv(const UrmaJettyPtr &jetty, const UrmaContextPtr &ctx) noexcept
{
    auto *allocator = UrmaBackend::Instance().GetAllocator();
    if (UNLIKELY(allocator == nullptr || jetty == nullptr)) {
        return false;
    }
    auto *io_pool = conn_buf_pool_ != nullptr ? conn_buf_pool_->GetIoBufPool().Get() : nullptr;
    urma_target_seg_t *tseg = nullptr;
    if (io_pool != nullptr) {
        tseg = io_pool->get_local_target_seg(ctx, io_pool->get_local_start_addr());
    } else {
        tseg = allocator->get_local_target_seg(ctx, allocator->get_local_start_addr());
    }
    if (UNLIKELY(tseg == nullptr)) {
        return false;
    }
    urma_sge_t sge{};
    sge.addr = 0;
    sge.len = 0;
    sge.tseg = tseg;
    urma_jfr_wr_t wr{};
    wr.src.sge = &sge;
    wr.src.num_sge = 1;
    wr.user_ctx = ReceiverCRContext(0).value;
    urma_jfr_wr_t *badWr = nullptr;
    return jetty->PostRecvWr(&wr, &badWr) == URMA_SUCCESS;
}

Result UrmaSharedJettyPool::AcquireJetty(const UrmaJfcPtr &jfc, UrmaJettyOptions &jetty_options,
                                         UrmaAbstractJettyPtr &jetty) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Failed to get jetty as the shared jetty pool is not initialized");
        return UBS_ERROR;
    }

    if (UNLIKELY(jetty_options.transport_mode != URMA_TM_RM)) {
        UBS_VLOG_ERR("Failed to get jetty from the shared jetty pool as only URMA_TM_RM is supported");
        return UBS_INVALID_PARAM;
    }

    if (UNLIKELY(jfc == nullptr || jfc->Context() == nullptr)) {
        UBS_VLOG_ERR("Failed to get jetty from the shared jetty pool as no context is given via the jfc");
        return UBS_INVALID_PARAM;
    }

    UrmaRecvJettySlot recv_slot;
    const Result pick_result = slot_buckets_.PickRecvJettySlot(jfc->Context(), &recv_slot);
    if (UNLIKELY(pick_result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to bind a recv jetty while getting jetty from the shared jetty pool");
        return pick_result;
    }
    UrmaRecvJettySlot ctrl_recv_slot;
    const Result ctrl_pick_result = slot_buckets_.PickCtrlRecvJettySlot(jfc->Context(), &ctrl_recv_slot);
    if (UNLIKELY(ctrl_pick_result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to bind a ctrl recv jetty while getting jetty from the shared jetty pool");
        return ctrl_pick_result;
    }

    /* the send pick is resolved once here and kept in the wrapper */
    UrmaSendJettySlots slots;
    const Result resolve_result =
        slot_buckets_.ResolveSendJetty(recv_slot.bucket_index, jetty_options.local_fd, &slots);
    if (UNLIKELY(resolve_result != UBS_OK)) {
        UBS_VLOG_ERR("Failed to resolve the send pick while getting jetty from the shared jetty pool");
        return resolve_result;
    }

    auto shared_jetty = MakeRef<UrmaSharedJetty>(this, jetty_options.local_fd, slots, complete_period_);
    if (UNLIKELY(shared_jetty == nullptr)) {
        UBS_VLOG_ERR("Failed to allocate virtual jetty while getting jetty from the shared jetty pool");
        return UBS_ERROR;
    }

    shared_jetty->BindRecvJetty(recv_slot.jetty);
    shared_jetty->BindCtrlRecvJetty(ctrl_recv_slot.jetty);
    jetty = RefStaticCast<UrmaAbstractJetty, UrmaSharedJetty>(shared_jetty);
    UBS_VLOG_TRACE("Got shared jetty, recv jetty id(%u), ctx(%u), local fd(%u)", recv_slot.jetty->JettyId(),
                   recv_slot.bucket_index, jetty_options.local_fd);
    return UBS_OK;
}

void UrmaSharedJettyPool::ReleaseJetty(const UrmaAbstractJettyPtr &jetty) noexcept
{
    if (UNLIKELY(jetty == nullptr)) {
        UBS_VLOG_DEBUG("Nothing to do as the returned jetty is null");
        return;
    }

    /* the pool only hands out jetties; the recv jetty stays owned by the pool, just
     * unbind it so the returned wrapper no longer advertises it */
    auto shared_jetty = RefStaticCast<UrmaSharedJetty, UrmaAbstractJetty>(jetty);
    shared_jetty->BindRecvJetty(nullptr);
    shared_jetty->BindCtrlRecvJetty(nullptr);
}

Result UrmaSharedJettyPool::RebuildSendJetty(UrmaSendJettySlot &slot) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_VLOG_ERR("Failed to rebuild send jetty as the shared jetty pool is not initialized");
        return UBS_ERROR;
    }
    if (UNLIKELY(slot.jetty == nullptr)) {
        UBS_VLOG_ERR("Failed to rebuild send jetty as the slot jetty is null");
        return UBS_INVALID_PARAM;
    }

    auto old_jetty = slot.jetty;
    const UrmaContextPtr &ctx = old_jetty->Context();
    if (UNLIKELY(ctx == nullptr)) {
        UBS_VLOG_ERR("Failed to rebuild send jetty as the old jetty has no owning context");
        return UBS_INVALID_PARAM;
    }

    UrmaJfcPtr jfc;
    if (UNLIKELY(options_.poller_set->SelectJfc(ctx, jfc) != UBS_OK || jfc == nullptr)) {
        UBS_VLOG_ERR("Failed to select the poller jfc while rebuilding send jetty");
        return UBS_ERROR;
    }

    const urma_jetty_t *old_raw_jetty = old_jetty->Handle();
    const urma_jfs_cfg_t *old_jfs_cfg = old_raw_jetty != nullptr ? &old_raw_jetty->jetty_cfg.jfs_cfg : nullptr;
    UrmaJettyOptions options;
    options.jfs_depth = (old_jfs_cfg != nullptr && old_jfs_cfg->depth != 0) ? old_jfs_cfg->depth : options_.jfs_depth;
    options.jfr_depth = URMA_IDLE_JETTY_DEPTH;
    options.link_priority = old_jfs_cfg != nullptr ? old_jfs_cfg->priority : UINT8_MAX;

    UrmaJettyPtr new_jetty;
    if (UNLIKELY(CreatePhysicalJetty(jfc, options, new_jetty) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to create the replacement physical jetty while rebuilding send jetty");
        return UBS_ERROR;
    }

    constexpr auto jetty_destroy_delayed = std::chrono::milliseconds(10);
    const uint32_t old_jetty_id = old_jetty->JettyId();
    slot.jetty = new_jetty;
    UrmaResourceReaper::Instance().SubmitDelayed([old_jetty]() { old_jetty->Destroy(); }, jetty_destroy_delayed);

    UBS_VLOG_WARN("Send jetty rebuilt: old jetty id(%u) -> new jetty id(%u)", old_jetty_id, new_jetty->JettyId());
    return UBS_OK;
}

UrmaSendJettySlot *UrmaSharedJettyPool::FindSendSlotByJettyId(const UrmaContextPtr &ctx, uint32_t jetty_id) noexcept
{
    if (UNLIKELY(ctx == nullptr)) {
        return nullptr;
    }
    for (auto &bucket : slot_buckets_.SendBuckets()) {
        if (bucket.ctx != ctx) {
            continue;
        }
        for (auto &slot : bucket.slots) {
            if (slot.jetty != nullptr && slot.jetty->JettyId() == jetty_id) {
                return &slot;
            }
        }
    }
    for (auto &bucket : slot_buckets_.CtrlSendBuckets()) {
        if (bucket.ctx != ctx) {
            continue;
        }
        for (auto &slot : bucket.slots) {
            if (slot.jetty != nullptr && slot.jetty->JettyId() == jetty_id) {
                return &slot;
            }
        }
    }
    return nullptr;
}

void UrmaSharedJettyPool::DrainFlushedJetty(const UrmaContextPtr &ctx, uint32_t jetty_id,
                                            const DrainCrHandler &on_drained_cr) noexcept
{
    if (UNLIKELY(ctx == nullptr || !on_drained_cr || !UrmaApi::IsLoaded())) {
        return;
    }
    auto *slot = FindSendSlotByJettyId(ctx, jetty_id);
    if (slot == nullptr || slot->jetty == nullptr || slot->jetty->Handle() == nullptr) {
        /* stale marker (jetty already rebuilt and the id is gone) or a non-pooled jetty id */
        return;
    }
    auto jetty = slot->jetty; /* shared_ptr copy keeps the jetty alive across the drain */
    urma_jetty_t *handle = jetty->Handle();

    /* Reuse the poller's batch setting so the drain always covers a max-depth jfs:
     * batch = UBS_POLL_BATCH_COUNT, rounds = URMA_MAX_JFS_DEPTH / batch. */
    const int batch = UrmaSetting::UBS_POLL_BATCH_COUNT;
    const uint32_t max_rounds = URMA_MAX_JFS_DEPTH / UrmaSetting::UBS_POLL_BATCH_COUNT;

    uint32_t drained = 0;
    for (uint32_t rounds = 0; rounds < max_rounds; ++rounds) {
        urma_cr_t drain_crs[batch];
        const int cnt = UrmaApi::urma_flush_jetty(handle, batch, drain_crs);
        if (cnt <= 0) {
            break;
        }
        drained += static_cast<uint32_t>(cnt);
        for (int i = 0; i < cnt; i++) {
            /* Pseudo CQEs (user_ctx 0 / flush-suspend done) carry no routable fd and would
             * re-enter this flush path through the callback, so they are never handed out. */
            if (drain_crs[i].status == URMA_CR_WR_FLUSH_ERR_DONE || drain_crs[i].status == URMA_CR_WR_SUSPEND_DONE ||
                drain_crs[i].user_ctx == 0) {
                continue;
            }
            on_drained_cr(&drain_crs[i], ctx);
        }
        if (cnt < batch) {
            break;
        }
        if (rounds + 1 == max_rounds) {
            UBS_VLOG_ERR("Flush-drain of jetty id(%u) hit the round cap: drained(%u), more may remain",
                         jetty->JettyId(), drained);
        }
    }
    if (drained > 0) {
        UBS_VLOG_WARN("Flush-drained outstanding send WQEs of jetty id(%u): count(%u)", jetty->JettyId(), drained);
    }
}

bool UrmaSharedJettyPool::CollectPoolStat(std::vector<UrmaJettyPoolCtxInfo> &ctxs,
                                          std::vector<UrmaJettyPoolStatRow> &rows) noexcept
{
    if (UNLIKELY(!inited_)) {
        return false;
    }

    /* lock-free snapshot, same read model as FindSendSlotByJettyId: the bucket shape is frozen
     * after Init (a rebuild swaps the slot jetty in place), the concurrent per-slot bookkeeping
     * (state, post count) is read through atomic_ref inside SlotState. Non-const walk:
     * the readers are cold-path non-const (atomic_ref binds a plain word), the walk itself
     * touches nothing concurrent. */
    auto &send_buckets = slot_buckets_.SendBuckets();
    auto &ctrl_buckets = slot_buckets_.CtrlSendBuckets();
    ctxs.reserve(send_buckets.size());
    for (size_t i = 0; i < send_buckets.size(); i++) {
        auto &bucket = send_buckets[i];
        if (UNLIKELY(bucket.ctx == nullptr)) {
            continue;
        }
        UrmaJettyPoolCtxInfo info;
        info.bucket_index = static_cast<uint32_t>(i);
        info.eid_index = bucket.ctx->EidInfo().eid_index;
        char eid_text[URMA_EID_STR_LEN + 1];
        std::snprintf(eid_text, sizeof(eid_text), EID_FMT, EID_ARGS(bucket.ctx->EidInfo().eid));
        info.eid_text = eid_text;
        info.dev_name =
            bucket.ctx->Device() != nullptr ? bucket.ctx->Device()->DeviceName() : std::string("unknown");
        /* recv jetties ride the same per-ctx bucket index as the send buckets */
        if (i < slot_buckets_.RecvBuckets().size()) {
            for (auto &slot : slot_buckets_.RecvBuckets()[i].slots) {
                if (slot.jetty != nullptr) {
                    ++info.recv_slots;
                }
            }
        }
        if (i < slot_buckets_.CtrlRecvBuckets().size()) {
            for (auto &slot : slot_buckets_.CtrlRecvBuckets()[i].slots) {
                if (slot.jetty != nullptr) {
                    ++info.ctrl_recv_slots;
                }
            }
        }
        ctxs.push_back(info);
    }

    const auto collectRows = [&](std::vector<UrmaSendJettySlotBucket> &buckets, JettyStatRole role) {
        for (size_t i = 0; i < buckets.size(); i++) {
            auto &bucket = buckets[i];
            if (UNLIKELY(bucket.ctx == nullptr)) {
                continue;
            }
            for (auto &slot : bucket.slots) {
                if (UNLIKELY(slot.jetty == nullptr)) {
                    continue;
                }
                UrmaJettyPoolStatRow row;
                row.bucket_index = static_cast<uint32_t>(i);
                row.role = role;
                row.jetty_id = slot.jetty->JettyId();
                row.state = static_cast<uint8_t>(slot.state.LoadState());
                row.wr_posts = slot.state.LoadPostCount();
                row.ctx_id = bucket.ctx->Id();
                rows.push_back(row);
            }
        }
    };
    collectRows(send_buckets, JettyStatRole::DATA);
    /* no ctrl bucket in shared-with-data mode: slots_.ctrl == slots_.data, so adding them
     * again would double-count the same physical jetties */
    if (!ctrl_buckets.empty()) {
        collectRows(ctrl_buckets, JettyStatRole::CTRL);
    }
    return true;
}

uint32_t UrmaSharedJettyPool::EffectiveSendCount(uint32_t requested, uint32_t ctx_count) noexcept
{
    const uint32_t floor = ctx_count;
    uint32_t effective = requested < floor ? floor : requested;
    if (effective > SHARED_TX_COUNT_MAX) {
        effective = SHARED_TX_COUNT_MAX;
    }
    return effective;
}

Result UrmaJettySlotBuckets::Init(const std::vector<UrmaContextPtr> &ctxs,
                                  const std::vector<std::vector<UrmaJettyPtr>> &send_jetties_per_ctx,
                                  const std::vector<std::vector<UrmaJettyPtr>> &ctrl_send_jetties_per_ctx,
                                  const std::vector<std::vector<UrmaJettyPtr>> &recv_jetties_per_ctx,
                                  const std::vector<std::vector<UrmaJettyPtr>> &ctrl_recv_jetties_per_ctx,
                                  bool isolate_ctrl) noexcept
{
    if (UNLIKELY(ctxs.empty() || send_jetties_per_ctx.size() != ctxs.size() ||
                 ctrl_send_jetties_per_ctx.size() != ctxs.size() || recv_jetties_per_ctx.size() != ctxs.size() ||
                 ctrl_recv_jetties_per_ctx.size() != ctxs.size())) {
        UBS_VLOG_ERR("Failed to init jetty slot buckets as the ctx count and the per-ctx jetty lists do not match");
        return UBS_INVALID_PARAM;
    }
    UnInit();
    const size_t ctx_count = ctxs.size();
    send_jetty_slot_buckets_.reserve(ctx_count);
    ctrl_send_jetty_slot_buckets_.reserve(ctx_count);
    recv_jetty_slot_buckets_.reserve(ctx_count);
    ctrl_recv_jetty_slot_buckets_.reserve(ctx_count);

    uint32_t global_recv_base = 0;
    for (size_t i = 0; i < ctx_count; i++) {
        const auto bucket_index = static_cast<uint32_t>(i);
        if (UNLIKELY(ctxs[i] == nullptr || send_jetties_per_ctx[i].empty() || recv_jetties_per_ctx[i].empty() ||
                     ctrl_recv_jetties_per_ctx[i].empty() || (isolate_ctrl && ctrl_send_jetties_per_ctx[i].empty()))) {
            UBS_VLOG_ERR("Failed to init jetty slot buckets as ctx(%zu) is null or owns no jetty", i);
            UnInit();
            return UBS_INVALID_PARAM;
        }

        UrmaSendJettySlotBucket send_bucket;
        if (UNLIKELY(SetupBucket(send_bucket, ctxs[i], send_jetties_per_ctx[i], bucket_index) != UBS_OK)) {
            UnInit();
            return UBS_INVALID_PARAM;
        }
        send_jetty_slot_buckets_.push_back(send_bucket);

        if (isolate_ctrl) {
            /* dedicated ctrl send bucket, same slot count and ctx layout as the data bucket */
            UrmaSendJettySlotBucket ctrl_send_bucket;
            if (UNLIKELY(SetupBucket(ctrl_send_bucket, ctxs[i], ctrl_send_jetties_per_ctx[i], bucket_index) !=
                         UBS_OK)) {
                UnInit();
                return UBS_INVALID_PARAM;
            }
            ctrl_send_jetty_slot_buckets_.push_back(ctrl_send_bucket);
        }

        UrmaRecvJettySlotBucket recv_bucket;
        if (UNLIKELY(SetupBucket(recv_bucket, ctxs[i], recv_jetties_per_ctx[i], bucket_index, global_recv_base) !=
                     UBS_OK)) {
            UnInit();
            return UBS_INVALID_PARAM;
        }
        global_recv_base += static_cast<uint32_t>(recv_jetties_per_ctx[i].size());
        recv_jetty_slot_buckets_.push_back(recv_bucket);

        UrmaRecvJettySlotBucket ctrl_recv_bucket;
        if (UNLIKELY(SetupBucket(ctrl_recv_bucket, ctxs[i], ctrl_recv_jetties_per_ctx[i], bucket_index) != UBS_OK)) {
            UnInit();
            return UBS_INVALID_PARAM;
        }
        ctrl_recv_jetty_slot_buckets_.push_back(ctrl_recv_bucket);
    }

    UBS_VLOG_INFO("Jetty slot buckets initialized: ctx(%zu), send bucket(%zu), ctrl send bucket(%zu), "
                  "data recv slot(%zu), ctrl recv slot(%zu), ctrl isolated(%d)",
                  ctx_count, send_jetty_slot_buckets_.size(), ctrl_send_jetty_slot_buckets_.size(),
                  recv_jetty_slot_buckets_.size(), ctrl_recv_jetty_slot_buckets_.size(),
                  static_cast<int>(isolate_ctrl));
    return UBS_OK;
}

void UrmaJettySlotBuckets::UnInit() noexcept
{
    send_jetty_slot_buckets_.clear();
    ctrl_send_jetty_slot_buckets_.clear();
    recv_jetty_slot_buckets_.clear();
    ctrl_recv_jetty_slot_buckets_.clear();
}

Result UrmaJettySlotBuckets::PickRecvJettySlot(const UrmaContextPtr &context,
                                               UrmaRecvJettySlot *recv_jetty_slot) noexcept
{
    return PickSlotRR(recv_jetty_slot_buckets_, context, recv_jetty_slot);
}

Result UrmaJettySlotBuckets::PickCtrlRecvJettySlot(const UrmaContextPtr &context,
                                                   UrmaRecvJettySlot *recv_jetty_slot) noexcept
{
    return PickSlotRR(ctrl_recv_jetty_slot_buckets_, context, recv_jetty_slot);
}

Result UrmaJettySlotBuckets::ResolveRecvJettySlot(uint32_t jfr_index, UrmaRecvJettySlot *recv_jetty_slot) noexcept
{
    if (UNLIKELY(recv_jetty_slot == nullptr)) {
        return UBS_INVALID_PARAM;
    }
    for (const auto &bucket : recv_jetty_slot_buckets_) {
        for (const auto &slot : bucket.slots) {
            if (slot.global_index == jfr_index) {
                *recv_jetty_slot = slot;
                return UBS_OK;
            }
        }
    }
    return UBS_INVALID_PARAM;
}

Result UrmaJettySlotBuckets::ResolveSendJetty(uint32_t bucket_index, uint32_t local_fd,
                                              UrmaSendJettySlots *slots) noexcept
{
    if (UNLIKELY(bucket_index >= send_jetty_slot_buckets_.size())) {
        UBS_SLOG_ERR("Failed to resolve send jetty as the bucket index(" << bucket_index << ") is out of range("
                                                                         << send_jetty_slot_buckets_.size() << ")");
        return UBS_INVALID_PARAM;
    }
    if (UNLIKELY(slots == nullptr)) {
        UBS_SLOG_ERR("Failed to resolve send jetty as the out slots is null");
        return UBS_INVALID_PARAM;
    }
    auto &bucket = send_jetty_slot_buckets_[bucket_index];
    if (UNLIKELY(bucket.slots.empty())) {
        UBS_SLOG_ERR("Failed to resolve send jetty as the send bucket is empty");
        return UBS_ERROR;
    }

    const uint32_t slot_size = static_cast<uint32_t>(bucket.slots.size());
    const uint32_t start_idx = HashSlotIndex(local_fd, slot_size);
    const uint32_t data_idx = PickHealthySendSlot(bucket.slots, local_fd);
    if (UNLIKELY(data_idx == slot_size)) {
        UBS_SLOG_ERR("Failed to resolve send jetty as all data slots are unhealthy: bucket("
                     << bucket_index << "), local fd(" << local_fd << ")");
        return UBS_ERROR;
    }
    if (UNLIKELY(data_idx != start_idx)) {
        UBS_SLOG_TRACE("Send pick skipped unhealthy slot: bucket(" << bucket_index << "), fd(" << local_fd
                                                                   << "), hash slot(" << start_idx << ") -> slot("
                                                                   << data_idx << ")");
    }
    slots->data = &bucket.slots[data_idx];

    if (ctrl_send_jetty_slot_buckets_.empty()) {
        /* ctrl shares the data range, so it lands on the same (fixed) pick */
        slots->ctrl = slots->data;
        return UBS_OK;
    }
    if (UNLIKELY(bucket_index >= ctrl_send_jetty_slot_buckets_.size())) {
        UBS_SLOG_ERR("Failed to resolve ctrl send jetty as the bucket index("
                     << bucket_index << ") is out of range(" << ctrl_send_jetty_slot_buckets_.size() << ")");
        return UBS_ERROR;
    }
    auto &ctrl_bucket = ctrl_send_jetty_slot_buckets_[bucket_index];
    if (UNLIKELY(ctrl_bucket.slots.empty())) {
        UBS_SLOG_ERR("Failed to resolve ctrl send jetty as the ctrl send bucket is empty");
        return UBS_ERROR;
    }
    const uint32_t ctrl_size = static_cast<uint32_t>(ctrl_bucket.slots.size());
    const uint32_t ctrl_start = HashSlotIndex(local_fd, ctrl_size);
    const uint32_t ctrl_idx = PickHealthySendSlot(ctrl_bucket.slots, local_fd);
    if (UNLIKELY(ctrl_idx == ctrl_size)) {
        UBS_SLOG_ERR("Failed to resolve ctrl send jetty as all ctrl send slots are unhealthy: bucket("
                     << bucket_index << "), local fd(" << local_fd << ")");
        return UBS_ERROR;
    }
    if (UNLIKELY(ctrl_idx != ctrl_start)) {
        UBS_SLOG_TRACE("Ctrl send pick skipped unhealthy slot: bucket(" << bucket_index << "), fd(" << local_fd
                                                                        << "), hash slot(" << ctrl_start
                                                                        << ") -> slot(" << ctrl_idx << ")");
    }
    slots->ctrl = &ctrl_bucket.slots[ctrl_idx];
    return UBS_OK;
}

bool UrmaSharedJettyPool::ResolveRecvPage(uint32_t jfr_index, uint32_t buf_index, void *&page) noexcept
{
    page = nullptr;
    if (UNLIKELY(conn_buf_pool_ == nullptr)) {
        return false;
    }
    UrmaRecvJettySlot slot;
    if (UNLIKELY(slot_buckets_.ResolveRecvJettySlot(jfr_index, &slot) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to resolve shared recv jfr index(%u)", jfr_index);
        return false;
    }
    page = conn_buf_pool_->ResolveBuf(buf_index);
    return page != nullptr;
}

bool UrmaSharedJettyPool::RepostRecvPage(uint32_t jfr_index, uint32_t buf_index) noexcept
{
    if (UNLIKELY(conn_buf_pool_ == nullptr)) {
        return false;
    }
    UrmaRecvJettySlot slot;
    if (UNLIKELY(slot_buckets_.ResolveRecvJettySlot(jfr_index, &slot) != UBS_OK)) {
        UBS_VLOG_ERR("Failed to resolve shared recv jfr index(%u) while reposting page(%u)", jfr_index, buf_index);
        return false;
    }
    return PostBufferedRecv(slot, buf_index);
}

void UrmaSharedJettyPool::ReleaseRecvPage(uint32_t buf_index) noexcept
{
    if (conn_buf_pool_ != nullptr) {
        conn_buf_pool_->FreeBuf(BufDirection::RECV, buf_index);
    }
}

bool UrmaSharedJettyPool::RepostCtrlRecv(const UrmaJettyPtr &ctrl_jetty, const UrmaContextPtr &ctx) noexcept
{
    return PostEmptyRecv(ctrl_jetty, ctx);
}

uint32_t UrmaSharedJettyPool::GetRecvPageSize() const noexcept
{
    return conn_buf_pool_ != nullptr ? conn_buf_pool_->GetPageSize() : 0;
}

} // namespace urma
} // namespace ubs
} // namespace ock

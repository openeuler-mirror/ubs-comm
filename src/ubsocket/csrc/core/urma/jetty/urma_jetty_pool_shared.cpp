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

#include "core/urma/urma_backend.h"
#include "core/urma/urma_setting.h"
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
                   uint32_t bucket_index) noexcept
{
    bucket.ctx = ctx;
    using SlotType = typename std::remove_reference_t<decltype(bucket.slots)>::value_type;

    bucket.slots.clear();
    bucket.slots.reserve(jetties.size());

    for (const auto &jetty : jetties) {
        SlotType slot;
        slot.jetty = jetty;
        slot.bucket_index = bucket_index;
        bucket.slots.push_back(slot);
    }
    /* default: no ctrl reservation, the whole range serves both ctrl and data posts */
    bucket.data_slot_count = static_cast<uint32_t>(bucket.slots.size());
    return UBS_OK;
}

/*
 * Round-robin pick over one ctx's bucket. The picked range depends on the ctrl reservation:
 *  - data posts (is_ctrl=false): [0, data_slot_count); when a ctrl slot is reserved this excludes
 *    it, so data traffic never lands on the control channel.
 *  - ctrl posts (is_ctrl=true): [data_slot_count, slots.size()) if a ctrl slot is reserved
 *    (exactly one slot, its own round-robin counter); otherwise the full [0, slots.size())
 *    range shared with data — a ctx with a single send jetty shares it between ctrl and data.
 * The ctrl-slot counter is resolved per bucket type via CtrlSlotIndex(): send buckets own the
 * counter, recv buckets carry none and are never picked with is_ctrl=true.
 * When complete_period is non-zero (send picks), the picked jetty counts the post and every
 * complete_period-th one sets the out slot's complete_enable to 1. When out_candidate is given,
 * it receives the next slot of the same range as the fallback post target (null on a single-slot
 * range); recv picks never ask for a candidate.
 */
template <typename BucketType, typename SlotType>
Result PickSlot(std::vector<BucketType> &buckets, const UrmaContextPtr &context, bool is_ctrl, uint32_t complete_period,
                SlotType *out_slot, SlotType *out_candidate = nullptr) noexcept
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

        uint32_t begin = 0;
        uint32_t end = static_cast<uint32_t>(bucket.slots.size());
        uint32_t *counter = &bucket.slot_index;
        if (is_ctrl && bucket.data_slot_count < end) {
            /* ctrl-only reservation exists: pick inside the reserved tail range */
            begin = bucket.data_slot_count;
            counter = bucket.CtrlSlotIndex();
        } else if (!is_ctrl && bucket.data_slot_count > 0 && bucket.data_slot_count < end) {
            /* data posts never pick the reserved ctrl slot */
            end = bucket.data_slot_count;
        }

        const uint32_t range = end - begin;
        const uint32_t slot_idx = FetchAddRoundRobin(*counter, range);
        auto &picked = bucket.slots[begin + slot_idx];
        out_slot->jetty = picked.jetty;
        out_slot->bucket_index = static_cast<uint32_t>(i);
        out_slot->complete_enable = complete_period > 0 ? picked.OnPost(complete_period) : 0;

        if (out_candidate != nullptr) {
            /* candidate: the next slot in the same round-robin range */
            if (range > 1) {
                auto &next = bucket.slots[begin + (slot_idx + 1) % range];
                out_candidate->jetty = next.jetty;
                out_candidate->bucket_index = out_slot->bucket_index;
                out_candidate->complete_enable = complete_period > 0 ? next.OnPost(complete_period) : 0;
            } else {
                out_candidate->jetty = nullptr;
                out_candidate->bucket_index = out_slot->bucket_index;
                out_candidate->complete_enable = 0;
            }
        }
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

    UrmaJettyOptions recv_jetty_options; /* defaults: URMA_TM_RM, URMA_CTP, priority not set */
    recv_jetty_options.jfs_depth = URMA_IDLE_JETTY_DEPTH;
    recv_jetty_options.jfr_depth = options.jfr_depth;

    UrmaJettyOptions send_jetty_options;
    send_jetty_options.jfs_depth = options.jfs_depth;
    send_jetty_options.jfr_depth = URMA_IDLE_JETTY_DEPTH;

    const uint32_t ctx_count = static_cast<uint32_t>(snapshot_ctxs.size());
    const uint32_t rx_jetty_per_ctx = std::max(1u, options.shared_rx_count / ctx_count);
    if (rx_jetty_per_ctx * ctx_count != options.shared_rx_count) {
        UBS_VLOG_WARN("Requested total jfr count(%u) does not divide pool ctx count(%u): each ctx owns %u jfr, "
                      "actual total(%u)",
                      options.shared_rx_count, ctx_count, rx_jetty_per_ctx, rx_jetty_per_ctx * ctx_count);
    }

    const bool isolate_ctrl = UrmaSetting::UBS_CTRL_CHANNEL_MODE == CtrlChannelMode::ISOLATED;
    const uint32_t tx_jetty_count = EffectiveSendCount(options.init_jetty_count, ctx_count, isolate_ctrl);
    if (tx_jetty_count != options.init_jetty_count) {
        UBS_VLOG_WARN("Jetty pool size(%u) is smaller than the per-ctx floor(ctx(%u)%s), raised to %u",
                      static_cast<uint32_t>(options.init_jetty_count), ctx_count,
                      isolate_ctrl ? " x 2: 1 ctrl + 1 data" : ": at least one send jetty", tx_jetty_count);
    }

    std::vector<std::vector<UrmaJettyPtr>> recv_jetties_per_ctx(ctx_count);
    std::vector<std::vector<UrmaJettyPtr>> send_jetties_per_ctx(ctx_count);
    auto failInit = [&](Result r) noexcept {
        DestroyJetties(recv_jetties_per_ctx);
        DestroyJetties(send_jetties_per_ctx);
        UnInitInner();
        return r;
    };

    for (uint32_t i = 0; i < ctx_count; i++) {
        const auto &ctx = snapshot_ctxs[i];

        UrmaJfcPtr jfc;
        if (UNLIKELY(options.poller_set->SelectJfc(ctx, jfc) != UBS_OK || jfc == nullptr)) {
            UBS_VLOG_ERR("Failed to select the poller jfc on ctx(%u) while initializing shared jetty pool", i);
            return failInit(UBS_ERROR);
        }

        recv_jetties_per_ctx[i].reserve(rx_jetty_per_ctx);
        for (uint32_t r = 0; r < rx_jetty_per_ctx; r++) {
            UrmaJettyPtr raw_recv_jetty;
            if (UNLIKELY(CreatePhysicalJetty(jfc, recv_jetty_options, raw_recv_jetty) != UBS_OK)) {
                UBS_VLOG_ERR("Failed to create recv jetty(%u) on ctx(%u) while initializing shared jetty pool", r, i);
                return failInit(UBS_ERROR);
            }
            recv_jetties_per_ctx[i].push_back(raw_recv_jetty);
        }

        const uint32_t tx_bucket_size = tx_jetty_count / ctx_count + (i < tx_jetty_count % ctx_count ? 1 : 0);
        send_jetties_per_ctx[i].reserve(tx_bucket_size);
        for (uint32_t j = 0; j < tx_bucket_size; j++) {
            UrmaJettyPtr raw_send_jetty;
            if (UNLIKELY(CreatePhysicalJetty(jfc, send_jetty_options, raw_send_jetty) != UBS_OK)) {
                UBS_VLOG_ERR("Failed to create send jetty(%u) on ctx(%u) while initializing shared jetty pool", j, i);
                return failInit(UBS_ERROR);
            }
            send_jetties_per_ctx[i].push_back(raw_send_jetty);
        }
    }

    result = slot_buckets_.Init(snapshot_ctxs, send_jetties_per_ctx, recv_jetties_per_ctx, isolate_ctrl);
    if (UNLIKELY(result != UBS_OK)) {
        return failInit(UBS_ERROR);
    }

    options_ = options;
    inited_ = true;

    /* should execute after io buffer pool initialization */
    result = PrefillRxWr();
    if (UNLIKELY(result != UBS_OK)) {
        UnInitInner();
        inited_ = false;
        return UBS_ERROR;
    }

    UBS_VLOG_INFO("Shared jetty pool initialized: ctx(%u), send jetty(%u), jfr(%u) per ctx, total jfr(%u), "
                  "ctrl channel(%s)",
                  ctx_count, tx_jetty_count, rx_jetty_per_ctx, rx_jetty_per_ctx * ctx_count,
                  isolate_ctrl ? "isolated (1 send jetty per ctx reserved)" : "shared with data");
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
    for (const auto &bucket : slot_buckets_.RecvBuckets()) {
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
        wr.user_ctx = 0; /* pool-level WR: the CQE routes by the imm fd bits */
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

    UBS_VLOG_INFO("Shared Recv WR prefilled: ctx(%zu), jfr(%zu) per ctx, depth(%u) recv WRs each", recv_buckets.size(),
                  recv_buckets.empty() ? 0 : recv_buckets[0].slots.size(), static_cast<unsigned>(depth));
    return UBS_OK;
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

    auto shared_jetty = MakeRef<UrmaSharedJetty>(this);
    if (UNLIKELY(shared_jetty == nullptr)) {
        UBS_VLOG_ERR("Failed to allocate virtual jetty while getting jetty from the shared jetty pool");
        return UBS_ERROR;
    }

    shared_jetty->BindRecvJetty(recv_slot.jetty);
    jetty = RefStaticCast<UrmaAbstractJetty, UrmaSharedJetty>(shared_jetty);
    UBS_VLOG_TRACE("Got shared jetty, recv jetty id(%u), ctx(%u)", recv_slot.jetty->JettyId(), recv_slot.bucket_index);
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
}

Result UrmaSharedJettyPool::PickSendJetty(const UrmaContextPtr &ctx, bool is_ctrl, UrmaSendJettyPick &main_jetty,
                                          UrmaSendJettyPick &candidate_jetty) noexcept
{
    if (UNLIKELY(!inited_)) {
        UBS_SLOG_ERR("Failed to pick send jetty as the shared jetty pool is not initialized");
        return UBS_ERROR;
    }

    UrmaSendJettySlot send_slot;
    UrmaSendJettySlot candidate_slot;
    /* one CQE per jfs_depth/4 posts */
    const uint32_t complete_period = std::max(1U, options_.jfs_depth / 4U);
    const Result pick_result =
        slot_buckets_.PickSendJettySlot(ctx, is_ctrl, complete_period, &send_slot, &candidate_slot);
    if (UNLIKELY(pick_result != UBS_OK)) {
        UBS_SLOG_ERR("Failed to pick send jetty from the shared jetty pool slot buckets");
        return pick_result;
    }
    main_jetty.jetty = send_slot.jetty;
    main_jetty.complete_enable = send_slot.complete_enable;
    candidate_jetty.jetty = candidate_slot.jetty;
    candidate_jetty.complete_enable = candidate_slot.complete_enable;
    return UBS_OK;
}

uint32_t UrmaSharedJettyPool::EffectiveSendCount(uint32_t requested, uint32_t ctx_count, bool isolate_ctrl) noexcept
{
    /* ctrl isolation needs one reserved ctrl jetty plus at least one data jetty per ctx */
    const uint32_t floor = isolate_ctrl ? ctx_count * 2U : ctx_count;
    uint32_t effective = requested < floor ? floor : requested;
    if (effective > SHARED_TX_COUNT_MAX) {
        effective = SHARED_TX_COUNT_MAX;
    }
    return effective;
}

Result UrmaJettySlotBuckets::Init(const std::vector<UrmaContextPtr> &ctxs,
                                  const std::vector<std::vector<UrmaJettyPtr>> &send_jetties_per_ctx,
                                  const std::vector<std::vector<UrmaJettyPtr>> &recv_jetties_per_ctx,
                                  bool isolate_ctrl) noexcept
{
    if (UNLIKELY(ctxs.empty() || send_jetties_per_ctx.size() != ctxs.size() ||
                 recv_jetties_per_ctx.size() != ctxs.size())) {
        UBS_VLOG_ERR("Failed to init jetty slot buckets as the ctx count and the per-ctx jetty lists do not match");
        return UBS_INVALID_PARAM;
    }
    UnInit();
    const size_t ctx_count = ctxs.size();
    send_jetty_slot_buckets_.reserve(ctx_count);
    recv_jetty_slot_buckets_.reserve(ctx_count);

    for (size_t i = 0; i < ctx_count; i++) {
        const auto bucket_index = static_cast<uint32_t>(i);
        if (UNLIKELY(ctxs[i] == nullptr || send_jetties_per_ctx[i].empty() || recv_jetties_per_ctx[i].empty())) {
            UBS_VLOG_ERR("Failed to init jetty slot buckets as ctx(%zu) is null or owns no jetty", i);
            UnInit();
            return UBS_INVALID_PARAM;
        }

        UrmaSendJettySlotBucket send_bucket;
        if (UNLIKELY(SetupBucket(send_bucket, ctxs[i], send_jetties_per_ctx[i], bucket_index) != UBS_OK)) {
            UnInit();
            return UBS_INVALID_PARAM;
        }
        /* ctrl isolation: reserve the last send slot as ctrl-only, but only when the ctx owns
         * more than one; a single-jetty ctx shares it between ctrl and data posts */
        if (isolate_ctrl && send_bucket.slots.size() > 1) {
            send_bucket.data_slot_count = static_cast<uint32_t>(send_bucket.slots.size()) - 1;
        }
        send_jetty_slot_buckets_.push_back(send_bucket);

        UrmaRecvJettySlotBucket recv_bucket;
        if (UNLIKELY(SetupBucket(recv_bucket, ctxs[i], recv_jetties_per_ctx[i], bucket_index) != UBS_OK)) {
            UnInit();
            return UBS_INVALID_PARAM;
        }
        recv_jetty_slot_buckets_.push_back(recv_bucket);
    }

    UBS_VLOG_INFO("Jetty slot buckets initialized: ctx(%zu), send slot(%zu), recv slot(%zu), ctrl isolated(%d)",
                  ctx_count, send_jetty_slot_buckets_.size(), recv_jetty_slot_buckets_.size(),
                  static_cast<int>(isolate_ctrl));
    return UBS_OK;
}

void UrmaJettySlotBuckets::UnInit() noexcept
{
    send_jetty_slot_buckets_.clear();
    recv_jetty_slot_buckets_.clear();
}

Result UrmaJettySlotBuckets::PickRecvJettySlot(const UrmaContextPtr &context,
                                               UrmaRecvJettySlot *recv_jetty_slot) noexcept
{
    return PickSlot(recv_jetty_slot_buckets_, context, false, 0, recv_jetty_slot);
}

Result UrmaJettySlotBuckets::PickSendJettySlot(const UrmaContextPtr &context, bool is_ctrl, uint32_t complete_period,
                                               UrmaSendJettySlot *send_jetty_slot,
                                               UrmaSendJettySlot *candidate_slot) noexcept
{
    return PickSlot(send_jetty_slot_buckets_, context, is_ctrl, complete_period, send_jetty_slot, candidate_slot);
}

} // namespace urma
} // namespace ubs
} // namespace ock

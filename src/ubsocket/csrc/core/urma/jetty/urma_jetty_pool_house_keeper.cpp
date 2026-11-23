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
#include "urma_jetty_pool_house_keeper.h"

#include <pthread.h>
#include <utility>

#include "common/ubsocket_logger.h"
#include "profiling/ubsocket_prof.h"
#include "urma_jetty_pool_shared.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {
constexpr auto KEEPER_TICK_INTERVAL = std::chrono::milliseconds(100);
constexpr uint64_t RECOVERY_TIMEOUT_NS = UBSOCKET_S_TO_NS;
/* Deferred rebuild retry: exceeding the cap marks the slot RETIRED. */
constexpr uint64_t REBUILD_RETRY_INTERVAL_NS = 100 * UBSOCKET_MS_TO_NS;
constexpr uint8_t MAX_REBUILD_RETRIES = 3;
} // namespace

/* defined here so the Ref<UrmaSharedJettyPool> member's dtor sees the complete pool type */
UrmaJettyPoolHouseKeeper::~UrmaJettyPoolHouseKeeper() = default;

Result UrmaJettyPoolHouseKeeper::Start(const UrmaSharedJettyPoolPtr &pool) noexcept
{
    if (UNLIKELY(pool == nullptr)) {
        UBS_VLOG_ERR("Failed to start the jetty pool house keeper as the pool is null");
        return UBS_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        UBS_VLOG_DEBUG("Jetty pool house keeper is already started");
        return UBS_OK;
    }
    try {
        thread_ = std::thread(&UrmaJettyPoolHouseKeeper::Run, this);
    } catch (...) {
        UBS_VLOG_ERR("Failed to create the jetty pool house keeper thread");
        return UBS_ERROR;
    }
    pool_ = pool;
    stopping_ = false;
    inited_ = true;
    UBS_VLOG_INFO("Jetty pool house keeper started");
    return UBS_OK;
}

void UrmaJettyPoolHouseKeeper::Stop() noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!inited_) {
            return;
        }
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    /* DrainEvents handles the queued events before Run exits; this is a defensive sweep for
     * events which could only be enqueued by a racing SubmitEvent during the stop window. */
    std::deque<HousekeepingEvent> leftovers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        leftovers.swap(events_);
        pool_ = nullptr;
        inited_ = false;
        stopping_ = false;
    }
    UBS_VLOG_DEBUG("Jetty pool house keeper stopped, dropped unhandled events(%zu)", leftovers.size());
}

void UrmaJettyPoolHouseKeeper::Run() noexcept
{
    pthread_setname_np(pthread_self(), "ubs_jetty_hk");
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            /* wake on an event, a stop request, or the next tick so a RECOVERING slot whose
             * FLUSH_ERR_DONE never arrived still gets a deadline check */
            cv_.wait_for(lock, KEEPER_TICK_INTERVAL, [this]() { return stopping_ || !events_.empty(); });
            if (stopping_ && events_.empty()) {
                break;
            }
        }
        /* process outside the lock: HandleJettyError may touch the pool and log */
        DrainEvents();
        TickRecovering();
    }
    UBS_VLOG_DEBUG("Jetty pool house keeper thread exiting");
}

void UrmaJettyPoolHouseKeeper::DrainEvents() noexcept
{
    std::deque<HousekeepingEvent> batch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        batch.swap(events_);
    }
    while (!batch.empty()) {
        HousekeepingEvent evt = std::move(batch.front());
        batch.pop_front();
        HandleJettyError(evt);
    }
}

void UrmaJettyPoolHouseKeeper::HandleJettyError(const HousekeepingEvent &evt) noexcept
{
    if (evt.cr_flag.bs.s_r != 0) {
        UBS_VLOG_TRACE("House keeper ignores recv-side jetty event: fd(%u), jetty_id(%u), cr_status(%d), "
                       "flag(0x%hhx)",
                       evt.fd, evt.jetty_id, evt.cr_status, evt.cr_flag.value);
        return;
    }
    switch (evt.cr_status) {
        case URMA_SUCCESS:
            break;
        /* pseudo CQEs: no user_ctx/fd, so match the jetty id directly. A stale id (already
         * rebuilt) must not touch the replacement jetty. */
        case URMA_CR_WR_FLUSH_ERR_DONE:
        case URMA_CR_WR_SUSPEND_DONE: {
            auto *slot = pool_ != nullptr ? pool_->FindSendSlotByJettyId(evt.ctx, evt.jetty_id) : nullptr;
            if (slot == nullptr || slot->state.LoadState() != JettyHealthState::RECOVERING || slot->jetty == nullptr ||
                slot->jetty->JettyId() != evt.jetty_id) {
                UBS_VLOG_TRACE("House keeper drops stale pseudo CQE: jetty_id(%u), cr_status(%d)", evt.jetty_id,
                               evt.cr_status);
                break;
            }
            slot->tx_flush_done = true;
            FinishRecovery(*slot);
            break;
        }
        case URMA_CR_LOC_LEN_ERR:
        case URMA_CR_LOC_ACCESS_ERR:
        case URMA_CR_ACK_TIMEOUT_ERR:
        case URMA_CR_UNSUPPORTED_OPCODE_ERR:
        case URMA_CR_LOC_OPERATION_ERR:
        case URMA_CR_REM_RESP_LEN_ERR:
        case URMA_CR_REM_UNSUPPORTED_REQ_ERR:
        case URMA_CR_REM_OPERATION_ERR:
        case URMA_CR_REM_ACCESS_ABORT_ERR:
        case URMA_CR_RNR_RETRY_CNT_EXC_ERR:
        case URMA_CR_WR_FLUSH_ERR:
        case URMA_CR_WR_UNHANDLED:
        case URMA_CR_LOC_DATA_POISON:
        case URMA_CR_REM_DATA_POISON: {
            auto *slot = LocateFaultySlot(evt);
            if (slot != nullptr) {
                StartRecovery(*slot);
            }
            break;
        }
        default:
            UBS_VLOG_TRACE("House keeper ignores jetty event: fd(%u), jetty_id(%u), cr_status(%d), flag(0x%hhx)",
                           evt.fd, evt.jetty_id, evt.cr_status, evt.cr_flag.value);
            break;
    }
}

void UrmaJettyPoolHouseKeeper::StartRecovery(UrmaSendJettySlot &slot) noexcept
{
    if (slot.state.ExchangeState(JettyHealthState::RECOVERING) != JettyHealthState::HEALTHY) {
        UBS_VLOG_TRACE("House keeper drops duplicated jetty event: slot state(%d), jetty_id(%u)",
                       static_cast<int>(slot.state.LoadState()), slot.jetty != nullptr ? slot.jetty->JettyId() : 0U);
        return;
    }
    slot.tx_flush_done = false;
    slot.rebuild_attempts = 0;
    slot.recovery_deadline = ubsocket_get_timeNs() + RECOVERY_TIMEOUT_NS;
    if (slot.jetty != nullptr) {
        /* Best effort: a jetty that already entered ERROR returns failure here, which is fine. */
        slot.jetty->MarkError();
    }
}

void UrmaJettyPoolHouseKeeper::FinishRecovery(UrmaSendJettySlot &slot) noexcept
{
    if (slot.state.LoadState() != JettyHealthState::RECOVERING || !slot.tx_flush_done) {
        return;
    }
    /* Retry backoff window: a deferred retry is driven by TickRecovering after the interval,
     * and a racing stale pseudo CQE must not bypass it into an in-place retry. */
    if (slot.rebuild_attempts > 0 && ubsocket_get_timeNs() < slot.recovery_deadline) {
        return;
    }
    const uint32_t old_jetty_id = slot.jetty != nullptr ? slot.jetty->JettyId() : 0U;
    /* RebuildSendJetty derives the ctx and the jfs options from the old jetty itself, so it
     * serves data and isolated ctrl send slots alike */
    Result result = pool_ != nullptr ? pool_->RebuildSendJetty(slot) : UBS_ERROR;
    if (result == UBS_OK) {
        const unsigned attempts_used = static_cast<unsigned>(slot.rebuild_attempts) + 1U;
        slot.tx_flush_done = false;
        slot.rebuild_attempts = 0;
        slot.state.ResetPostCount();
        slot.state.ExchangeState(JettyHealthState::HEALTHY);
        UBS_VLOG_WARN("House keeper rebuilt send slot: old jetty id(%u), bucket(%u), attempts(%u)", old_jetty_id,
                      slot.bucket_index, attempts_used);
        return;
    }
    if (++slot.rebuild_attempts > MAX_REBUILD_RETRIES) {
        slot.tx_flush_done = false;
        slot.state.ExchangeState(JettyHealthState::RETIRED);
        UBS_VLOG_ERR("House keeper failed to rebuild send slot, marked RETIRED after %u retries: old jetty id(%u), "
                     "result(%d)",
                     static_cast<unsigned>(MAX_REBUILD_RETRIES), old_jetty_id, result);
        return;
    }
    slot.recovery_deadline = ubsocket_get_timeNs() + REBUILD_RETRY_INTERVAL_NS;
    UBS_VLOG_WARN("House keeper deferred the send slot rebuild retry(%u/%u): old jetty id(%u), result(%d)",
                  static_cast<unsigned>(slot.rebuild_attempts), static_cast<unsigned>(MAX_REBUILD_RETRIES),
                  old_jetty_id, result);
}

void UrmaJettyPoolHouseKeeper::TickRecovering() noexcept
{
    if (pool_ == nullptr) {
        return;
    }
    const uint64_t now = ubsocket_get_timeNs();
    auto sweep = [this, now](std::vector<UrmaSendJettySlotBucket> &buckets) {
        for (auto &bucket : buckets) {
            for (auto &slot : bucket.slots) {
                if (slot.state.LoadState() != JettyHealthState::RECOVERING) {
                    continue;
                }
                if (slot.tx_flush_done) {
                    FinishRecovery(slot);
                } else if (now >= slot.recovery_deadline) {
                    UBS_VLOG_ERR("House keeper drain timeout, mark slot RETIRED: jetty_id(%u)",
                                 slot.jetty != nullptr ? slot.jetty->JettyId() : 0U);
                    slot.state.ExchangeState(JettyHealthState::RETIRED);
                }
            }
        }
    };
    sweep(pool_->SendBuckets());
    sweep(pool_->CtrlSendBuckets());
}

UrmaSendJettySlot *UrmaJettyPoolHouseKeeper::LocateFaultySlot(const HousekeepingEvent &evt) noexcept
{
    if (UNLIKELY(pool_ == nullptr)) {
        return nullptr;
    }
    auto *slot = pool_->FindSendSlotByJettyId(evt.ctx, evt.jetty_id);
    if (slot == nullptr) {
        UBS_VLOG_TRACE("House keeper drops jetty event not on a pooled send slot: fd(%u), jetty_id(%u), cr_status(%d)",
                       evt.fd, evt.jetty_id, evt.cr_status);
    }
    return slot;
}

} // namespace urma
} // namespace ubs
} // namespace ock

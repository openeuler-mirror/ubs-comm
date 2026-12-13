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

#ifndef UBS_COMM_URMA_JETTY_POOL_HOUSE_KEEPER_H
#define UBS_COMM_URMA_JETTY_POOL_HOUSE_KEEPER_H
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "common/ubsocket_leaky_singleton.h"
#include "common/ubsocket_logger.h"
#include "urma_jetty_shared_types.h"
#include "urma_jetty_types.h"

namespace ock {
namespace ubs {
namespace urma {

/*
 * House keeper for the shared jetty pool. Error CQEs on pooled send jetties are
 * turned into HousekeepingEvent(s) and submitted from the CQE dispatch thread (Poller);
 * this singleton owns one background thread that waits on cv_ and drains the event queue
 * off the poller path. The heavy handling (send slot rebuild) runs here, so a jetty failure
 * never blocks the IO threads.
 *
 * Lifecycle: the shared pool owns it — Start() in UrmaSharedJettyPool::Init(), Stop() in
 * UrmaSharedJettyPool::UnInit() before the slots are destroyed. Events submitted while not
 * running are dropped: without the shared pool there is no slot to rebuild, and the legacy
 * HandleErrorCqe path still handles the socket-level semantics.
 *
 * LeakySingleton: intentionally leaked (the keeper holds a Ref to the shared jetty pool,
 * whose static destruction order relative to the urma api is unspecified); explicit
 * lifecycle management via Start()/Stop(), never rely on static destruction.
 */
class UrmaJettyPoolHouseKeeper : LeakySingleton<UrmaJettyPoolHouseKeeper> {
    friend class LeakySingleton<UrmaJettyPoolHouseKeeper>;

public:
    ALWAYS_INLINE static UrmaJettyPoolHouseKeeper &Instance() noexcept
    {
        return LeakySingleton<UrmaJettyPoolHouseKeeper>::Instance();
    }

    Result Start(const UrmaSharedJettyPoolPtr &pool) noexcept;
    void Stop() noexcept;

    /*
     * Enqueue one housekeeping event and wake the keeper thread
     */
    ALWAYS_INLINE void SubmitEvent(HousekeepingEvent &&evt) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (UNLIKELY(!inited_ || stopping_)) {
                UBS_VLOG_DEBUG("Drop housekeeping event as the house keeper is not running");
                return;
            }
            if (UNLIKELY(events_.size() >= kMaxQueuedEvents)) {
                ++dropped_events_;
                UBS_VLOG_WARN("House keeper event queue is full, drop event: queued(%zu), dropped(%llu)",
                              events_.size(), static_cast<unsigned long long>(dropped_events_));
                return;
            }
            events_.push_back(std::move(evt));
        }
        cv_.notify_one();
    }

private:
    UrmaJettyPoolHouseKeeper() noexcept = default;
    ~UrmaJettyPoolHouseKeeper(); /* leaked by LeakySingleton, never runs; defined in the cpp
                                  * where UrmaSharedJettyPool is complete */

    UrmaJettyPoolHouseKeeper(const UrmaJettyPoolHouseKeeper &) = delete;
    UrmaJettyPoolHouseKeeper &operator=(const UrmaJettyPoolHouseKeeper &) = delete;

    void Run() noexcept;
    void DrainEvents() noexcept;
    void HandleJettyError(const HousekeepingEvent &evt) noexcept;
    UrmaSendJettySlot *LocateFaultySlot(const HousekeepingEvent &evt) noexcept;
    void StartRecovery(UrmaSendJettySlot &slot) noexcept;
    void FinishRecovery(UrmaSendJettySlot &slot) noexcept;
    void TickRecovering() noexcept;

private:
    std::mutex mutex_;    /* protect all members below */
    bool inited_ = false; /* inited or not */
    bool stopping_ = false;
    std::condition_variable cv_;
    std::deque<HousekeepingEvent> events_;
    static constexpr size_t kMaxQueuedEvents = 256;
    uint64_t dropped_events_ = 0;
    std::thread thread_;
    UrmaSharedJettyPoolPtr pool_;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif //UBS_COMM_URMA_JETTY_POOL_HOUSE_KEEPER_H

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_URMA_PERIODIC_MANAGER_H
#define UBS_COMM_URMA_PERIODIC_MANAGER_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_spin_lock.h"

namespace ock {
namespace ubs {
namespace urma {

class UrmaSocket;

struct TxAckTimerState {
    std::atomic<uint64_t> tx_last_time_{0};
    std::atomic<uint64_t> tx_ack_time_{0};
    std::atomic<uint32_t> tx_inflight_count_{0};
    std::atomic<bool> tx_timer_added_{false};
    UrmaSocket *next_for_tx_timer_{nullptr};
    SpinLock timer_spin_lock_;
};

class PeriodicManager {
public:
    static PeriodicManager &Instance() noexcept;
    ~PeriodicManager();
    Result Start(uint32_t timeoutMs) noexcept;
    void Stop() noexcept;
    void Register(UrmaSocket &socket) noexcept;

private:
    void Run() noexcept;
    UrmaSocket *Scan(UrmaSocket *&active) noexcept;

    uint32_t timeout_ms_{0};
    std::mutex list_mutex_;
    std::thread worker_;
    UrmaSocket *pending_head_{nullptr};
    bool accepting_{false};
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_PERIODIC_MANAGER_H

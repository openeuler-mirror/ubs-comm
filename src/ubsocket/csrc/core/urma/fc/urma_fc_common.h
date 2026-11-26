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
#ifndef UBS_COMM_URMA_FC_COMMON_H
#define UBS_COMM_URMA_FC_COMMON_H

#include <atomic>

namespace ock {
namespace ubs {
namespace urma {

/*
 * Shared enabled/active gate of the flow-control limiters.
 *
 * enabled_ is written once at startup (before worker threads exist) and read-only afterwards.
 * active_ is the only runtime gate: opened by Init when enabled, closed first thing by teardown so
 * every reader (release/wake/drain paths) early-exits; the hooks stay installed and are never
 * cleared.
 *
 * Both limiters are leaky singletons (LeakySingleton<T>, see common/ubsocket_leaky_singleton.h)
 * and share this lifecycle skeleton for the gate flags only.
 */
class FcLimiter {
public:
    bool Enabled() const noexcept
    {
        return enabled_;
    }

    bool Active() const noexcept
    {
        return active_.load(std::memory_order_acquire);
    }

protected:
    /* teardown closes the gate: no further reader walks the wait table. */
    void Deactivate() noexcept
    {
        active_.store(false, std::memory_order_release);
    }

    /* startup-only one-shot: install the switch and open the gate when enabled; must run before
     * any poller/connection thread starts (afterwards both are read-only). */
    void OpenGate(bool enabled) noexcept
    {
        enabled_ = enabled;
        active_.store(enabled, std::memory_order_release);
    }

    bool enabled_{false};
    std::atomic<bool> active_{false};
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_COMMON_H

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
#include <cstdint>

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

/*
 * Whether bytes fit a connection's own share (UBS_FC_TX_CREDIT_PER_CONN_BYTES). One rule for
 * admission and for wake matching: a registration its own share blocks must not be woken for
 * pool bytes it cannot take. perConnBytes == 0 means no share; a batch larger than the share
 * fits only while nothing is in flight.
 */
inline bool TxCreditFitsShare(uint64_t heldBytes, uint64_t bytes, uint64_t perConnBytes) noexcept
{
    if (perConnBytes == 0) {
        return true;
    }
    return (bytes <= perConnBytes) ? (heldBytes + bytes <= perConnBytes) : (heldBytes == 0);
}

/*
 * One TX-credit wait registration, embedded in its socket (UrmaSocket::fc_tx_credit_.waiter).
 *
 * While it is registered (parkEpoch != 0) UrmaFcTxCreditLimiter links it into its wait queue and
 * guards every field with its mutex_. The node lives as long as the socket: the socket must call
 * UrmaFcTxCreditLimiter::UnparkSocket before its memory goes away.
 */
struct UrmaTxCreditWaiter {
    uint64_t parkEpoch{0}; /* token of the registration; 0 = not registered */
    uint64_t wantBytes{0}; /* demand of the parked batch; drives the wake matching */
    uint64_t parkTime{0};  /* first park of this registration, in ns: its age in the queue */
    uint64_t sockGeneration{0};
    int32_t fd{-1};                    /* for the notify hook and the logs; never used to find the registration */
    bool queued{false};                /* waiting for a wake-up; false = woken, its writer has not answered */
    /* The socket's un-acked bytes and its share when it parked: the wake matcher steps over a
     * registration its own share blocks (no pool release can let it proceed). */
    const std::atomic<int32_t> *inflightCredit{nullptr};
    uint64_t perConnBytes{0};
    UrmaTxCreditWaiter *prev{nullptr}; /* queue links, valid while registered */
    UrmaTxCreditWaiter *next{nullptr};
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_FC_COMMON_H

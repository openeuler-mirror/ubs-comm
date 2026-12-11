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
#include "urma_periodic_manager.h"

#include <algorithm>
#include <chrono>
#include <system_error>

#include "common/ubsocket_logger.h"
#include "profiling/ubsocket_prof.h"
#include "urma_socket.h"

namespace ock {
namespace ubs {
namespace urma {

namespace {

void UnlinkTimer(UrmaSocket *&link, TxAckTimerState &timer) noexcept
{
    link = timer.next_for_tx_timer_;
    timer.next_for_tx_timer_ = nullptr;
    timer.tx_timer_added_.store(false, std::memory_order_relaxed);
}

} // namespace

PeriodicManager &PeriodicManager::Instance() noexcept
{
    static PeriodicManager instance;
    return instance;
}

PeriodicManager::~PeriodicManager()
{
    Stop();
}

Result PeriodicManager::Start(uint32_t timeoutMs) noexcept
{
    std::lock_guard<std::mutex> lock(list_mutex_);
    timeout_ms_ = timeoutMs;
    try {
        worker_ = std::thread(&PeriodicManager::Run, this);
    } catch (const std::system_error &error) {
        UBS_SLOG_ERR("Starting the URMA ACK timeout monitor failed: " << error.what());
        return UBS_ERROR;
    }
    accepting_ = true;
    return UBS_OK;
}

void PeriodicManager::Stop() noexcept
{
    {
        std::lock_guard<std::mutex> lock(list_mutex_);
        accepting_ = false;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void PeriodicManager::Register(UrmaSocket &socket) noexcept
{
    std::lock_guard<std::mutex> lock(list_mutex_);
    if (!accepting_) {
        return;
    }
    auto &timer = socket.tx_ack_timer_;
    SpinLockGuard guard(timer.timer_spin_lock_);
    if (timer.tx_timer_added_.load(std::memory_order_relaxed) ||
        timer.tx_inflight_count_.load(std::memory_order_relaxed) == 0 || !socket.CanMonitorTxAck()) {
        return;
    }
    socket.IncreaseRef();
    timer.next_for_tx_timer_ = pending_head_;
    pending_head_ = &socket;
    timer.tx_timer_added_.store(true, std::memory_order_relaxed);
}

void PeriodicManager::Run() noexcept
{
    const std::chrono::milliseconds interval(std::min(1000U, std::max(1U, timeout_ms_ / 4U)));
    UrmaSocket *active = nullptr;
    UrmaSocket *activeTail = nullptr;
    while (true) {
        {
            std::lock_guard<std::mutex> lock(list_mutex_);
            auto &link = activeTail == nullptr ? active : activeTail->tx_ack_timer_.next_for_tx_timer_;
            link = pending_head_;
            pending_head_ = nullptr;
            if (!accepting_) {
                break;
            }
        }
        activeTail = Scan(active);
        std::this_thread::sleep_for(interval);
    }

    while (active != nullptr) {
        UrmaSocket *socket = active;
        {
            auto &timer = socket->tx_ack_timer_;
            SpinLockGuard guard(timer.timer_spin_lock_);
            UnlinkTimer(active, timer);
        }
        socket->DecreaseRef();
    }
}

UrmaSocket *PeriodicManager::Scan(UrmaSocket *&active) noexcept
{
    const uint64_t timeoutNs = timeout_ms_ * UBSOCKET_MS_TO_NS;
    UrmaSocket *tail = nullptr;
    for (UrmaSocket *socket = active; socket != nullptr;) {
        auto &timer = socket->tx_ack_timer_;
        UrmaSocket *next = timer.next_for_tx_timer_;
        uint64_t waitedNs = 0;
        uint64_t lastTx = 0;
        uint64_t lastAck = 0;
        uint32_t inflight = 0;
        const auto keepRegistered = [&] {
            waitedNs = 0;
            inflight = timer.tx_inflight_count_.load(std::memory_order_acquire);
            if (inflight == 0 || !socket->CanMonitorTxAck()) {
                return false;
            }
            lastTx = timer.tx_last_time_.load(std::memory_order_relaxed);
            if (lastTx == 0) {
                return true;
            }
            lastAck = timer.tx_ack_time_.load(std::memory_order_relaxed);
            waitedNs = ubsocket_get_timeNs() - std::max(lastTx, lastAck);
            return waitedNs < timeoutNs;
        };
        bool keep = keepRegistered();
        bool broken = false;
        if (!keep) {
            SpinLockGuard guard(timer.timer_spin_lock_);
            keep = keepRegistered();
            if (!keep) {
                broken = waitedNs != 0 && socket->TryMarkTxAckBroken();
                auto &link = tail == nullptr ? active : tail->tx_ack_timer_.next_for_tx_timer_;
                UnlinkTimer(link, timer);
            }
        }
        if (broken) {
            socket->RecordBrokenConn();
            /* Return the TX credit this connection still holds, as the connection-error path does: a
             * broken socket never charges again (WriteVOnce answers EPIPE). */
            socket->FcTxCredit().IsolateTxCredit();
            UBS_SLOG_WARN("URMA data ACK timed out ( "
                          << socket->LogInfo() << ", inflight=" << inflight
                          << ", ack_wait_ms=" << waitedNs / UBSOCKET_MS_TO_NS << ", timeout_ms=" << timeout_ms_
                          << ", last_tx_ns=" << lastTx << ", last_ack_ns=" << lastAck << " )");
        }
        if (keep) {
            tail = socket;
        } else {
            socket->DecreaseRef();
        }
        socket = next;
    }
    return tail;
}

} // namespace urma
} // namespace ubs
} // namespace ock

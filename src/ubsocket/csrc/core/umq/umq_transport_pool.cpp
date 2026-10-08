/*
* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "umq_transport_pool.h"
#include "core/ubsocket_event_epoll.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "umq_conn_helper.h"
#include "umq_eid_table.h"
#include "umq_errno_converter.h"
#include "umq_tp_event_epoll_runner_ops.h"
#include "umq_tp_tx_epoll_runner_ops.h"
#include "under_api/dl_libc_api.h"
#include "under_api/dl_umq_api.h"

#include <sys/timerfd.h>

namespace ock {
namespace ubs {
namespace umq {

Result UmqTransportPool::WarmUp(uint64_t main_umqh)
{
    // TX/TX CQE 收割归一时不再需要 1ms 定时器
    const bool unifiedEnabled = GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED;
    const bool fcEnabled = UmqSetting::UMQ_FLOW_CONTROL_ENABLE;
    const bool separated = GlobalSetting::UBS_TX_RX_SEPARATED;
    const bool skipRunner = unifiedEnabled || separated; // B4: separated also skips TRANSPORT_POOL_TX_RUNNER
    if (!skipRunner) {
        EpollRunnerBase &epoll_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_TX_RUNNER);
        uint64_t result = epoll_runner.Start();
        if (result != UBS_OK) {
            UBS_VLOG_ERR("Failed to start tx epoll runner.");
            return result;
        }
    }
    // RM模式 + 池化模式才开启
    if (UmqSetting::UMQ_UB_TP_MODE != UMQ_TM_RM || UmqSetting::UMQ_TP_TYPE != POOL) {
        return UBS_OK;
    }

    if (umq_tp_pool.count(main_umqh)) {
        UBS_VLOG_WARN("Umq transport pool is already warmed up, size: %zu.\n", PoolSize(main_umqh));
        return UBS_OK;
    }

    umq_eid_t bonding_eid = UmqSetting::UMQ_LOCAL_EID;
    if (UmqConnHelper::GetRouteList(route_list_tp_, bonding_eid, bonding_eid) != UBS_OK) {
        UBS_VLOG_ERR("Failed to get urma route info.\n");
        return UBS_ERROR;
    }

    int ret = CreatePool(main_umqh, static_cast<int>(UmqSetting::UMQ_TP_POOL_SIZE));
    if (ret != UBS_OK) {
        Clean();
        return ret;
    }
    UBS_VLOG_DEBUG("Umq transport pool finished to warm up, size: %zu.\n", PoolSize(main_umqh));

    if (unifiedEnabled || separated) {
        /* K5: Both unified and separated modes need RegisterOrphanSweep —
         * SweepOrphanPools reaps orphan CQEs from retired sockets. Without
         * this, SQ-full (status:12) / jetty leak occurs. */
        TxCqePoller::Instance().RegisterOrphanSweep(main_umqh);
    } else {
        /* flag=OFF: keep the 1ms TP_TX_TIMER (legacy path). */
        if (AddTimerEvent(main_umqh) != UBS_OK) {
            UBS_VLOG_ERR("Failed to add tx poll timer event for the main umq: %llu\n", main_umqh);
            Clean();
            return UBS_ERROR;
        }
    }

    // 当前 EMLINK 事件在归一后未处理，无需此事件
    if (!skipRunner) {
        if (AddTransportEpollEvent(main_umqh) != UBS_OK) {
            UBS_VLOG_ERR("Failed to add transport event for fd %llu\n", main_umqh);
            Clean();
            return UBS_ERROR;
        }
    }

    if (separated) {
        /* Issue 3: Register per-jetty TX interrupt fds to TxCqePoller's
         * own epoll. Ensure TxCqePoller is started first (own_epoll_fd_
         * ready). Start() is idempotent. */
        TxCqePoller::Instance().Start();
        if (RegisterAllTxInterrupts(main_umqh) != UBS_OK) {
            /* H4: Registration failure degrades to 1ms timer-driven TX
             * polling (not 100ms) to preserve bigdata READ E2E latency. */
            TxCqePoller::Instance().SetTimerPeriod(1);
            UBS_VLOG_ERR("TX interrupt registration failed, degraded to 1ms timer-driven TX polling\n");
        }
    }

    return UBS_OK;
}

Result UmqTransportPool::CreatePool(uint64_t main_umqh, int pool_size)
{
    Locker slock(mutex_);
    int success_cnt = 0;
    for (int i = 0; i < pool_size; ++i) {
        if (CreateOneTp(main_umqh) != UBS_OK) {
            UBS_VLOG_ERR("Failed to create tp resources, umq: %llu, pool_size: %d, failed_idx: %d, success_cnt: %d\n",
                         main_umqh, pool_size, i, success_cnt);
        } else {
            ++success_cnt;
        }
    }
    return UBS_OK;
}

Result UmqTransportPool::Clean()
{
    if (umq_tp_pool.empty()) {
        UBS_VLOG_DEBUG("Umq transport pool is already empty.\n");
        return UBS_OK;
    }
    Locker lock(mutex_);
    for (const auto &umq_pair : umq_tp_pool) {
        uint64_t umq_handle = umq_pair.first;
        const auto &tp_map = umq_pair.second;

        if (GlobalSetting::UBS_TX_RX_SEPARATED) {
            /* Issue 3: Unregister TX interrupt fds from TxCqePoller's epoll.
             * Per-UMQ precise unregister — does not affect other UMQ devices. */
            TxCqePoller::Instance().UnregisterTxInterrupts(umq_handle);
        }

        for (const auto &tp_pair : tp_map) {
            uint32_t tp_idx = tp_pair.first;
            int ret = UmqApi::umq_transport_pool_resource_modify(umq_handle, tp_idx);
            if (ret < 0) {
                UBS_VLOG_ERR("Failed to modify transport node state to err.\n");
                continue;
            }
            if (UmqApi::umq_transport_pool_resource_destroy(umq_handle, tp_idx) < 0) {
                UBS_VLOG_ERR("Failed to destroy tp (idx: %u) of umq %llu\n", tp_idx, umq_handle);
            }
        }
    }
    umq_tp_pool.clear();
    return UBS_OK;
}

Result UmqTransportPool::CreateOneTp(uint64_t main_umqh)
{
    umq_tp_resource_create_option_t tp_create_cfg;
    memset(&tp_create_cfg, 0, sizeof(tp_create_cfg));

    // 声明在分支外，避免悬垂指针导致 umq 创建时，取不到正确的port信息
    std::vector<umq_port_id_t> used_ports{};

    if (GlobalSetting::LINK_SELECTION_POLICY == LinkSelectionPolicy::BONDING_BACKUP) {
        tp_create_cfg.create_flag |= UMQ_TP_CREATE_FLAG_USED_PORTS;
        uint32_t targetChipId = UINT32_MAX;
        bool use_round_robin = true;

        if (UmqSetting::UMQ_DEV_SCHEDULE_POLICY != dev_schedule_policy::ROUND_ROBIN) {
            std::set<uint32_t> unique_chip_ids;
            for (uint32_t i = 0; i < route_list_tp_.route_num; ++i) {
                unique_chip_ids.insert(route_list_tp_.routes[i].src_port.bs.chip_id);
            }
            std::vector<uint32_t> chipId_list(unique_chip_ids.begin(), unique_chip_ids.end());
            targetChipId = UmqConnHelper::GetTargetChipId(UmqSetting::UMQ_ALL_SOCKET_IDS, chipId_list,
                                                          UmqSetting::UMQ_PROCESS_SOCKET_ID);
            if (targetChipId != UINT32_MAX) {
                use_round_robin = false;
            }
        }

        if (use_round_robin == false) {
            std::vector<umq_port_id_t> aff_ports, non_aff_ports;
            for (uint32_t i = 0; i < route_list_tp_.route_num; ++i) {
                if (route_list_tp_.routes[i].src_port.bs.chip_id == targetChipId) {
                    aff_ports.push_back(route_list_tp_.routes[i].src_port);
                } else {
                    non_aff_ports.push_back(route_list_tp_.routes[i].src_port);
                }
            }

            if (aff_ports.empty()) {
                UBS_VLOG_ERR("CreateOneTp failed, no affinity port found for target chip: %u\n", targetChipId);
                return UBS_ERROR;
            }

            aff_rr_num_ %= aff_ports.size();
            used_ports.insert(used_ports.end(), aff_ports.begin() + aff_rr_num_, aff_ports.end());
            used_ports.insert(used_ports.end(), aff_ports.begin(), aff_ports.begin() + aff_rr_num_);
            used_ports.insert(used_ports.end(), non_aff_ports.begin(), non_aff_ports.end());
            aff_rr_num_ += 1;
        } else {
            std::vector<umq_port_id_t> all_ports;
            for (uint32_t i = 0; i < route_list_tp_.route_num; ++i) {
                all_ports.push_back(route_list_tp_.routes[i].src_port);
            }

            if (all_ports.empty()) {
                UBS_VLOG_ERR("CreateOneTp failed, route list is empty\n");
                return UBS_ERROR;
            }

            rr_num_ %= all_ports.size();
            used_ports.insert(used_ports.end(), all_ports[rr_num_]);
            all_ports.erase(all_ports.begin() + rr_num_);
            used_ports.insert(used_ports.end(), all_ports.begin(), all_ports.end());
            rr_num_ += 1;
        }

        UBS_VLOG_DEBUG("[1m3b] CreateOneTp before unique, num=%zu\n", used_ports.size());
        for (size_t i = 0; i < used_ports.size(); ++i) {
            UBS_VLOG_DEBUG("[1m3b]   before[%zu]: chip=%u, die=%u, port=%u, value=0x%lx\n", i, used_ports[i].bs.chip_id,
                           used_ports[i].bs.die_id, used_ports[i].bs.port_idx,
                           static_cast<unsigned long>(used_ports[i].value));
        }

        // 保持主备顺序去重，避免改变 used_ports[0] 的主路
        std::vector<umq_port_id_t> unique_ports;
        unique_ports.reserve(used_ports.size());
        for (const auto &port : used_ports) {
            auto iter = std::find_if(unique_ports.begin(), unique_ports.end(),
                                     [&port](const umq_port_id_t &item) { return item.value == port.value; });
            if (iter == unique_ports.end()) {
                unique_ports.push_back(port);
            }
        }
        used_ports.swap(unique_ports);

        UBS_VLOG_DEBUG("[1m3b] CreateOneTp after unique, num=%zu (final order passed to umq)\n", used_ports.size());
        for (size_t i = 0; i < used_ports.size(); ++i) {
            UBS_VLOG_DEBUG("[1m3b]   final[%zu]: chip=%u, die=%u, port=%u, value=0x%lx\n", i, used_ports[i].bs.chip_id,
                           used_ports[i].bs.die_id, used_ports[i].bs.port_idx,
                           static_cast<unsigned long>(used_ports[i].value));
        }

        UBS_VLOG_DEBUG("CreateOneTp: used_ports.num=%zu (expect 1 main + up to 3 backup)\n", used_ports.size());
        for (size_t i = 0; i < used_ports.size(); ++i) {
            UBS_VLOG_DEBUG("  used_ports[%zu]: src_port(chip=%u,die=%u,port=%u)\n", i, used_ports[i].bs.chip_id,
                           used_ports[i].bs.die_id, used_ports[i].bs.port_idx);
        }

        tp_create_cfg.used_ports = {.port = used_ports.data(), .num = static_cast<uint8_t>(used_ports.size())};
    }

    // 调用创建接口，返回tp_idx
    uint32_t tp_idx = UmqApi::umq_transport_pool_resource_create(main_umqh, &tp_create_cfg);
    if (tp_idx == UINT32_MAX) {
        return UBS_ERROR;
    }

    std::vector<int> &fd_vec = umq_tp_pool[main_umqh][tp_idx];
    umq_interrupt_option_t tx_option = {UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX, UMQ_IO_TX,
                                        UMQ_FD_IO, tp_idx};
    // optimize: 待urma支持——umq_interrupt_fd_list_t fd_list = {};
    // optimize: 待urma支持——int ret = UmqApi::umq_interrupt_fd_list_get(main_umqh, &tx_option, &fd_list);
    int fd = UmqApi::umq_interrupt_fd_get(main_umqh, &tx_option);
    if (fd < UBS_OK) {
        UBS_VLOG_ERR("Failed to get fd list, umq: %llu\n", main_umqh);
        return UBS_ERROR;
    }
    // optimize: 待urma支持——fd_vec.insert(fd_vec.end(), fd_list.fd, fd_list.fd + fd_list.fd_num);
    fd_vec.push_back(fd);
    return UBS_OK;
}

Result UmqTransportPool::RebuildTp(uint64_t main_umqh, uint32_t old_tp_idx)
{
    Locker lock(mutex_);
    if (umq_tp_pool.empty()) {
        UBS_VLOG_DEBUG("Failed to rebuild tp, caused by umq transport pool is already empty.\n");
        return UBS_ERROR;
    }
    auto umq_pair = umq_tp_pool.find(main_umqh);
    if (umq_pair == umq_tp_pool.end()) {
        UBS_VLOG_ERR("Failed to rebuild tp, umq %llu not exist.\n", main_umqh);
        return UBS_ERROR;
    }
    auto &tp_map = umq_pair->second;
    auto tp_pair = tp_map.find(old_tp_idx);
    if (tp_pair == tp_map.end()) {
        UBS_VLOG_ERR("Failed to rebuild tp, tp_idx %u not exist.\n", old_tp_idx);
        return UBS_ERROR;
    }
    int ret = UmqApi::umq_transport_pool_resource_modify(main_umqh, old_tp_idx);
    if (ret < 0) {
        UBS_VLOG_ERR("Failed to modify transport node state to err.\n");
        return UBS_ERROR;
    }
    const auto fd_vec = tp_pair->second;
    /* Unregister from epoll BEFORE destroy: destroy closes fd internally (K8),
     * and kernel may recycle the fd number while epoll still watches it. */
    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        TxCqePoller::Instance().UnregisterTxInterruptFd(fd_vec[0]);
    } else {
        EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_TX_RUNNER).DelEpollEvent(fd_vec[0]);
    }
    if (UmqApi::umq_transport_pool_resource_destroy(main_umqh, old_tp_idx) < 0) {
        UBS_VLOG_ERR("Failed to destroy tp (idx: %u) of umq %llu\n", old_tp_idx, main_umqh);
        return UBS_ERROR;
    }
    /* K8: fd is owned by umq/urma — resource_destroy closes it internally.
     * Do NOT close fd_vec fds here (would be double-close). */
    tp_map.erase(tp_pair);
    CreateOneTp(main_umqh);
    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        /* K2: Register only the newly created tp_idx (avoid EEXIST on already
         * registered fds). RegisterNewTxInterrupt checks fd existence. */
        if (RegisterNewTxInterrupt(main_umqh) != UBS_OK) {
            UBS_VLOG_WARN("RegisterNewTxInterrupt failed after RebuildTp, degraded to timer\n");
            TxCqePoller::Instance().SetTimerPeriod(1);
        }
    }
    return UBS_OK;
}

size_t UmqTransportPool::PoolSize(uint64_t main_umqh) const
{
    Locker slock(mutex_);
    auto pos = umq_tp_pool.find(main_umqh);
    if (pos != umq_tp_pool.end()) {
        return pos->second.size();
    }
    return 0;
}

Result UmqTransportPool::AddTimerEvent(uint64_t main_umqh)
{
    Locker lock(mutex_);
    EpollRunnerBase &epoll_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_TX_RUNNER);

    int timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_fd < 0) {
        UBS_VLOG_ERR("timerfd_create failed: %d\n", errno);
        return UBS_ERROR;
    }
    auto timer_destroyer = MakeScopeExit([&timer_fd]() {
        LibcApi::close(timer_fd);
        timer_fd = -1;
    });

    // UMQ 要求在 poll 主 umq 时 tp_handle_idx=0
    auto *tx_epoll_event = new (std::nothrow)
        UmqTpTxEpollRunnerOps::TxEpollEvent{RUNNER_EVENT_TYPE_TP_TX_TIMER, main_umqh, 0, timer_fd};
    if (tx_epoll_event == nullptr) {
        UBS_VLOG_ERR("Unable to alloc TxEpollEvent for tx poll timer\n");
        return UBS_ERROR;
    }
    auto event_cleaner = MakeScopeExit([&tx_epoll_event]() {
        delete tx_epoll_event;
        tx_epoll_event = nullptr;
    });

    struct epoll_event ev = {
        .events = EPOLLIN,
        .data =
            {
                .u64 = reinterpret_cast<uintptr_t>(tx_epoll_event),
            },
    };

    // 设置定时器周期 1ms
    struct itimerspec interval;
    interval.it_value.tv_sec = 0;
    interval.it_value.tv_nsec = 1'000'000;
    interval.it_interval.tv_sec = 0;
    interval.it_interval.tv_nsec = 1'000'000;
    if (timerfd_settime(timer_fd, 0, &interval, nullptr) < 0) {
        UBS_VLOG_ERR("Failed to timerfd_settime, errno : %d.\n", errno);
        return -1;
    }

    // 注册定时器事件
    UmqTpTxEpollRunnerOps::TpTxExtContext ctx;
    ctx.umq_handle = main_umqh;
    ctx.tp_idx = 0;
    if (epoll_runner.AddEpollEvent(timer_fd, &ev, &ctx) < 0) {
        UBS_VLOG_ERR("Failed to register timerfd to tp tx epoll runner.\n");
        return UBS_ERROR;
    }

    timer_destroyer.Deactivate();
    event_cleaner.Deactivate();
    return UBS_OK;
}

Result UmqTransportPool::AddTransportEpollEvent(uint64_t umq_handle)
{
    Locker lock(mutex_);
    EpollRunnerBase &epoll_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_EVENT_RUNNER);
    uint64_t result = epoll_runner.Start();
    if (result != UBS_OK) {
        return result;
    }
    int event_fd = UmqApi::umq_transport_pool_eventfd_get(umq_handle);
    RunnerEventData runner_event{};
    runner_event.event_data.type = RUNNER_EVENT_TYPE_TP_EVENT;
    runner_event.event_data.data = event_fd;

    struct epoll_event event {
    };
    event.events = EPOLLIN | EPOLLET;
    event.data.u64 = runner_event.u64;
    UmqTpEventEpollRunnerOps::ExtContext ctx;
    ctx.umq_handle = umq_handle;
    if (UNLIKELY(epoll_runner.AddEpollEvent(event_fd, &event, &ctx))) {
        UBS_VLOG_ERR("async_epoll epoll_ctl(ADD) transport event fd failed: %d : %s\n", errno, strerror(errno));
        return UBS_ERROR;
    }
    return UBS_OK;
}

Result UmqTransportPool::RegisterAllTxInterrupts(uint64_t main_umqh)
{
    Locker lock(mutex_);
    auto umq_it = umq_tp_pool.find(main_umqh);
    if (umq_it == umq_tp_pool.end()) {
        return UBS_ERROR;
    }

    for (auto &tp_pair : umq_it->second) {
        uint32_t tp_idx = tp_pair.first;
        auto &fd_vec = tp_pair.second;
        if (fd_vec.empty() || fd_vec[0] < 0) {
            UBS_VLOG_WARN("Skip tp_idx %u: no valid TX interrupt fd\n", tp_idx);
            continue;
        }

        int fd = fd_vec[0];
        auto *tx_ev = new (std::nothrow) UmqTpTxEpollRunnerOps::TxEpollEvent{
            RUNNER_EVENT_TYPE_TP_TX, main_umqh, tp_idx, -1};
        if (tx_ev == nullptr) {
            return UBS_ERROR;
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN | EPOLLET;
        ev.data.u64 = reinterpret_cast<uintptr_t>(tx_ev);

        if (TxCqePoller::Instance().RegisterTxInterruptFd(fd, ev, tx_ev, main_umqh, tp_idx) != UBS_OK) {
            delete tx_ev;
            return UBS_ERROR;
        }

        /* Enable TX interrupt (solicited mode: only solicited WRs produce interrupts) */
        umq_interrupt_option_t tx_option = {
            UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX, UMQ_FD_IO, tp_idx};
        UmqApi::umq_rearm_interrupt(main_umqh, false, &tx_option);
    }
    return UBS_OK;
}

Result UmqTransportPool::RegisterNewTxInterrupt(uint64_t main_umqh)
{
    Locker lock(mutex_);
    auto umq_it = umq_tp_pool.find(main_umqh);
    if (umq_it == umq_tp_pool.end()) {
        return UBS_ERROR;
    }

    for (auto &tp_pair : umq_it->second) {
        uint32_t tp_idx = tp_pair.first;
        auto &fd_vec = tp_pair.second;
        if (fd_vec.empty() || fd_vec[0] < 0) {
            continue;
        }

        int fd = fd_vec[0];
        /* Check if this fd is already registered in TxCqePoller */
        if (TxCqePoller::Instance().IsTxInterruptFdRegistered(fd)) {
            continue; // already registered, skip (K2: avoid EEXIST)
        }

        auto *tx_ev = new (std::nothrow) UmqTpTxEpollRunnerOps::TxEpollEvent{
            RUNNER_EVENT_TYPE_TP_TX, main_umqh, tp_idx, -1};
        if (tx_ev == nullptr) {
            return UBS_ERROR;
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN | EPOLLET;
        ev.data.u64 = reinterpret_cast<uintptr_t>(tx_ev);

        if (TxCqePoller::Instance().RegisterTxInterruptFd(fd, ev, tx_ev, main_umqh, tp_idx) != UBS_OK) {
            delete tx_ev;
            return UBS_ERROR;
        }

        umq_interrupt_option_t tx_option = {
            UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX, UMQ_FD_IO, tp_idx};
        UmqApi::umq_rearm_interrupt(main_umqh, false, &tx_option);
    }
    return UBS_OK;
}

} // namespace umq
} // namespace ubs
} // namespace ock

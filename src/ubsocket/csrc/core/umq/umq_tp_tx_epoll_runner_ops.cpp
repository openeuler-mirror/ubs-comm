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

#include "umq_tp_tx_epoll_runner_ops.h"
#include "common/ubsocket_port_cooldown.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "umq_backend.h"
#include "umq_errno_converter.h"
#include "umq_transport_pool.h"
#include "umq_tx_helper.h"
#include "under_api/dl_libc_api.h"
#include "under_api/dl_umq_api.h"
#include <mutex>

namespace ock {
namespace ubs {
namespace umq {

UmqTpTxEpollRunnerOps::~UmqTpTxEpollRunnerOps()
{
    for (auto &item : socket_data_) {
        auto *event = item.second;
        if (event == nullptr) {
            continue;
        }

        if (event->type == RUNNER_EVENT_TYPE_TP_TX_TIMER && event->timer_fd >= 0) {
            LibcApi::close(event->timer_fd);
            event->timer_fd = -1;
        }

        delete event;
    }
    socket_data_.clear();

    for (auto *event : removed_events_) {
        if (event == nullptr) {
            continue;
        }

        if (event->type == RUNNER_EVENT_TYPE_TP_TX_TIMER && event->timer_fd >= 0) {
            LibcApi::close(event->timer_fd);
            event->timer_fd = -1;
        }

        delete event;
    }
    removed_events_.clear();

    if (mutex_ != nullptr) {
        LockRegistry::LOCK_OPS.destroy(mutex_);
        mutex_ = nullptr;
    }
}

int UmqTpTxEpollRunnerOps::ProcessOneEvent(const struct epoll_event &event)
{
    TxEpollEvent *tx_epoll_event = reinterpret_cast<TxEpollEvent *>(static_cast<uintptr_t>(event.data.u64));
    if (tx_epoll_event->type == RUNNER_EVENT_TYPE_TP_TX_TIMER) {
        /* Legacy 1ms round-robin TX poll of main umq (flag=OFF path).
         * When UBS_TX_UNIFIED_POLL_ENABLED=ON, this timer is no longer
         * registered (see UmqTransportPool::WarmUp); the equivalent
         * round-robin poll is performed by TxCqePoller::SweepOrphanPools
         * inside the unified ACTIVE loop at us-level cadence. This branch
         * is retained for the flag=OFF fallback and matches the
         * SweepOrphanPools implementation (umq_io_option_t with
         * FLAG_TP_HANDLE_IDX, tp_idx=0, umq_ctx-based error callback). */
        uint64_t expirations = 0;
        [[maybe_unused]] ssize_t s = LibcApi::read(tx_epoll_event->timer_fd, &expirations, sizeof(expirations));

        /* 将共享主 CQ 的轮询与 teardown（UmqSocket::DestroyLocalUmq /
         * UnbindAndFlushRemoteUmq）在 tx_pool_touch_mutex_ 下串行化：teardown
         * 会持该锁释放子队列 / 回收在途 WR。若无此串行化，legacy 定时器与
         * teardown 会并发轮询同一共享 CQ，导致同一条 TX 完成事件被两处重复释放
         * qbuf（UAF）。try_lock（非阻塞）与 TxCqePoller::PollAllSockets 同形：
         * 若 teardown/reaper 持锁则跳过本 1ms tick，下一周期重试——数据路径零
         * 额外时延。上方已 drain timerfd，避免跳过 tick 后其保持电平触发而忙等。 */
        std::unique_lock<std::mutex> pool_lk(TxCqePoller::Instance().tx_pool_touch_mutex(), std::try_to_lock);
        if (!pool_lk.owns_lock()) {
            return UBS_OK;
        }

        umq_io_option_t poll_option = {
            UMQ_IO_OPTION_FLAG_DIRECTION | UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX,
            tx_epoll_event->tp_idx,
        };

        ops_error_code err = ops_error_code::OK;
        UmqTxHelper::PollArgs args(tx_epoll_event->umq_handle, poll_option, err, nullptr);

        // 直到 poll tx 返回错误、或者 poll 空为止
        int poll_cnt = 0;
        do {
            poll_cnt = UmqTxHelper::PollUmqTx(args, [tx_epoll_event](umq_buf_t *qbuf) {
                auto buf_pro = (umq_buf_pro_t *)qbuf->qbuf_ext;
                auto socket_fd = static_cast<int>(buf_pro->umq_ctx);
                auto sock_ref = ArraySet<Socket>::GetInstance().GetItem(socket_fd);
                auto *socket_ptr = sock_ref.Get();
                if (socket_ptr == nullptr) {
                    UBS_VLOG_DEBUG("socket is NULL in socket fd=%d\n in TX CQE error", socket_fd);
                    return;
                }

                // 异步关闭. 等待下次 EPOLLIN 事件时关闭.
                // brpc 总是会关注 EPOLLIN 事件, 将读端关闭会产生一次 epoll 事件, 之后 brpc 会尝试从 m_fd 读
                // 取数据, 预期返回 0 表示 EOF. 之后 brpc 会自动处理 socket 的关闭.
                LibcApi::shutdown(socket_fd, SHUT_RD);
                UBS_VLOG_DEBUG("closing socket fd=%d\n in TX CQE error", socket_fd);
                socket_ptr->State(SOCK_STAT_CLOSE);

                // 光组网下，如果出现了异常 CQE 2/4/9 则说明底层 URMA 已将所有 port 都给重试了
                auto *umq_sock = static_cast<UmqSocket *>(socket_ptr);
                if (umq_sock->GetTopoType() == UMQ_TOPO_TYPE_CLOS) {
                    if (qbuf->status == UMQ_BUF_LOC_LEN_ERR || qbuf->status == UMQ_BUF_LOC_ACCESS_ERR ||
                        qbuf->status == UMQ_BUF_ACK_TIMEOUT_ERR || qbuf->status == UMQ_FAKE_BUF_FC_ERR ||
                        qbuf->status == UMQ_FAKE_BUF_FC_ERR_FATAL || qbuf->status == UMQ_BUF_RNR_RETRY_CNT_EXC_ERR) {
                        auto [ports, ports_num] = umq_sock->GetUsedPorts();
                        for (std::size_t i = 0; i < ports_num; ++i) {
                            UBS_VLOG_WARN("port is down, new UB connection will not use port(chip=%u,die=%u,port=%u)\n",
                                          ports[i].bs.chip_id, ports[i].bs.die_id, ports[i].bs.port_idx);
                            PortCooldownManager::MarkPortInCooldown(ports[i]);
                        }
                    }
                }
            });
        } while (poll_cnt > 0 && err == ops_error_code::OK);  // fatal CQE 错误立即停止 timer 收割

        return UBS_OK;
    } else if (tx_epoll_event->type == RUNNER_EVENT_TYPE_TP_TX) {
        Locker slock(mutex_);
        /* 与 TP_TX_TIMER 分支一致的共享 CQ 串行化。TX 中断轮询共享主 CQ；teardown
         * 在 tx_pool_touch_mutex_ 下释放子队列 / 回收在途 WR。try_lock 使中断路径
         * 非阻塞、与 unified poller 一致；竞争时本 tick 在下次 CQE 完成时重试。 */
        std::unique_lock<std::mutex> pool_lk(TxCqePoller::Instance().tx_pool_touch_mutex(), std::try_to_lock);
        if (!pool_lk.owns_lock()) {
            return UBS_OK;
        }
        umq_interrupt_option_t tx_option = {UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
                                            UMQ_IO_TX, UMQ_FD_IO, tx_epoll_event->tp_idx};
        auto events_cnt = UmqApi::umq_get_cq_event(tx_epoll_event->umq_handle, &tx_option);
        if (UNLIKELY(events_cnt < 0)) {
            int savedErrno = errno;
            errno = UmqErrnoConverter::Convert(UmqOperation::READV, events_cnt, savedErrno);
            UBS_VLOG_ERR("[UMQ_API] umq_get_cq_event() failed for share jfr TX, main umq: %llu, "
                         "ret: %d, mapped errno: %d(%s), original errno: %d\n",
                         static_cast<unsigned long long>(tx_epoll_event->umq_handle), events_cnt, errno,
                         UmqErrnoConverter::GetErrorDescription(UmqOperation::READV, events_cnt), savedErrno);
            return events_cnt;
        }
        umq_io_option_t poll_option = {UMQ_IO_OPTION_FLAG_DIRECTION | UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX, UMQ_IO_TX,
                                       tx_epoll_event->tp_idx};
        ops_error_code err_code = ops_error_code::OK;
        int poll_cnt = 0;
        do {
            UmqTxHelper::PollArgs poll_args(tx_epoll_event->umq_handle, poll_option, err_code, nullptr);
            poll_cnt = UmqTxHelper::PollUmqTx(poll_args, [tx_epoll_event](umq_buf_t *qbuf) {
                // 异步关闭. 当前处于 writev 尾部, 等待下次 EPOLLIN 事件时关闭
                // brpc 总是会关注 EPOLLIN 事件, 将读端关闭会产生一次 epoll 事件, 之后 brpc 会尝试从 m_fd 读
                // 取数据, 预期返回 0 表示 EOF. 之后 brpc 会自动处理 socket 的关闭.
                auto buf_pro = (umq_buf_pro_t *)qbuf->qbuf_ext;
                auto socket_fd = static_cast<int>(buf_pro->umq_ctx);
                auto sock_ref = ArraySet<Socket>::GetInstance().GetItem(socket_fd);
                auto *socket_ptr = sock_ref.Get();
                if (socket_ptr != nullptr) {
                    LibcApi::shutdown(socket_fd, SHUT_RD);
                    UBS_VLOG_DEBUG("closing socket fd=%d\n in TX CQE error for TP TX", socket_fd);
                    socket_ptr->State(SOCK_STAT_CLOSE);
                }

                // 销毁重建对应的Tp
                UmqTransportPool::Instance().RebuildTp(tx_epoll_event->umq_handle, tx_epoll_event->tp_idx);
            });
        } while (poll_cnt > 0 && err_code == ops_error_code::OK);
        int ret = UmqApi::umq_rearm_interrupt(tx_epoll_event->umq_handle, false, &tx_option);
        if (ret < 0) {
            int savedErrno = errno;
            errno = UmqErrnoConverter::Convert(UmqOperation::WRITEV, ret, savedErrno);
            UBS_VLOG_ERR("[UMQ_API] umq_rearm_interrupt() failed for TX, local umq: %llu, "
                         "ret: %d, mapped errno: %d(%s), original errno: %d\n",
                         static_cast<unsigned long long>(tx_epoll_event->umq_handle), ret, errno,
                         UmqErrnoConverter::GetErrorDescription(UmqOperation::WRITEV, ret), savedErrno);
            return UBS_ERROR;
        }
        return UBS_OK;
    } else if (tx_epoll_event->type == RUNNER_EVENT_TYPE_FC_TX) {
        Locker slock(mutex_);
        /* FC_TX 流控归还的轮询同样落在共享 CQ（flag=OFF 的
         * TRANSPORT_POOL_TX_RUNNER），与 teardown 的 umq_destroy / ForceDrainTx
         * 并发会双消费 CQE -> 双 free。复用 tx_pool_touch_mutex_（try_lock）与
         * TP_TX / TP_TX_TIMER 分支一致；下层 umq_handle==INVALID 守卫保留。 */
        std::unique_lock<std::mutex> pool_lk(TxCqePoller::Instance().tx_pool_touch_mutex(), std::try_to_lock);
        if (!pool_lk.owns_lock()) {
            return UBS_OK;
        }
        // 校验 umq_handle 有效，防止 in-flight poll 与 umq_destroy 并发
        // DelEpollEvent -> RemoveSocketEventData 会标记 umq_handle = UMQ_INVALID_HANDLE
        if (tx_epoll_event->umq_handle == UMQ_INVALID_HANDLE) {
            return UBS_OK; // 已被注销，跳过
        }
        int fctx_ret = UmqTxHelper::PollUmqTxForFcReturn(tx_epoll_event->umq_handle);  // TX-STAT
        return fctx_ret;
    } else {
        UBS_VLOG_ERR("async_epoll unknown event:(events:%x, data.type:%lu)\n", event.events, tx_epoll_event->type);
        return UBS_ERROR;
    }
}

int UmqTpTxEpollRunnerOps::AddEventToRunner(int epoll_fd, int fd, struct epoll_event *event, ExtContext *ctx)
{
    TpTxExtContext *tp_tx_ctx = dynamic_cast<TpTxExtContext *>(ctx);
    if (tp_tx_ctx == nullptr) {
        UBS_VLOG_ERR("Unsupported operation. Check context because context is null.\n");
        return UBS_ERROR;
    }

    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, event) < 0) {
        return UBS_ERROR;
    }

    TxEpollEvent *tx_epoll_event = reinterpret_cast<TxEpollEvent *>(static_cast<uintptr_t>(event->data.u64));
    if (tx_epoll_event->type == RUNNER_EVENT_TYPE_TP_TX) {
        // 持锁保护 socket_data_：DelEpollEvent 在另一线程持锁 erase，并发 emplace/erase 是 UB
        {
            Locker slock(mutex_);
            if (!InsertSocketEventData(fd, tx_epoll_event)) {
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
                UBS_VLOG_ERR("Failed to save TP TX event, fd: %d\n", fd);
                return UBS_ERROR;
            }
        }
        UBS_VLOG_DEBUG("[UMQ_API] Add Tx event, event type: %llu\n", static_cast<uint64_t>(tx_epoll_event->type));

        umq_interrupt_option_t tx_option = {UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
                                            UMQ_IO_TX, UMQ_FD_IO, tp_tx_ctx->tp_idx};
        // Jetty池化场景，开启TX中断
        int ret = UmqApi::umq_rearm_interrupt(ctx->umq_handle, false, &tx_option);
        if (ret < 0) {
            int savedErrno = errno;
            errno = UmqErrnoConverter::Convert(UmqOperation::CONNECT, ret, savedErrno);
            UBS_VLOG_ERR("[UMQ_API] umq_rearm_interrupt() failed for TX, local umq: %llu, "
                         "ret: %d, mapped errno: %d(%s), original errno: %d\n",
                         static_cast<unsigned long long>(ctx->umq_handle), ret, errno,
                         UmqErrnoConverter::GetErrorDescription(UmqOperation::CONNECT, ret), savedErrno);
            return UBS_ERROR;
        }
    } else if (tx_epoll_event->type == RUNNER_EVENT_TYPE_TP_TX_TIMER) {
        {
            Locker slock(mutex_);
            if (!InsertSocketEventData(fd, tx_epoll_event)) {
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
                UBS_VLOG_ERR("Failed to save tx timer event, fd: %d\n", fd);
                return UBS_ERROR;
            }
        }
        UBS_VLOG_DEBUG("Add poll tx timer event.\n");
    } else if (tx_epoll_event->type == RUNNER_EVENT_TYPE_FC_TX) {
        Locker slock(mutex_);
        if (!InsertSocketEventData(fd, tx_epoll_event)) {
            epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
            UBS_VLOG_ERR("Failed to save FC TX event, fd: %d\n", fd);
            return UBS_ERROR;
        }
    }
    return UBS_OK;
}

int UmqTpTxEpollRunnerOps::DelEpollEvent(int epoll_fd, int fd)
{
    auto ret = epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);

    {
        Locker sLock(mutex_);
        RemoveSocketEventData(fd);
    }

    if (UNLIKELY(ret < 0)) {
        UBS_VLOG_ERR("async_epoll del pure event for socket: %d not del: %d : %s\n", fd, errno, strerror(errno));
        return UBS_ERROR;
    }

    return UBS_OK;
}

} // namespace umq
} // namespace ubs
} // namespace ock
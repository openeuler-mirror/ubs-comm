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

#include "umq_tx_helper.h"
#include "common/ubsocket_port_cooldown.h"
#include "common/ubsocket_profiling.h"
#include "core/ubsocket_bigdata.h"
#include "core/ubsocket_tx_cqe_poller.h"
#include "core/umq/umq_share_jfr_epoll_runner_ops.h"
#include "iobuf/ubsocket_iobuf.h"
#include "profiling/stage/ubsocket_stage.h"
#include "profiling/statistics/tx_stat_block.h"
#include "profiling/trace/ubsocket_trace.h"
#include "profiling/trace/ubs_pkt_trace.h"
#include "umq_errno_converter.h"
#include "umq_qbuf_list.h"
#include "umq_setting.h"
#include "umq_socket.h"

namespace ock {
namespace ubs {
namespace umq {

int UmqTxHelper::PollUmqTxInternal(PollArgs &poll_args, ICallback &error_cb)
{
    /* TX CQE 收割的全部调用方都持有 tx_pool_touch_mutex_（TxSweepOnce /
     * PollAllSockets / RetireSweep 的 RetireStep drain / UnbindAndFlushRemoteUmq
     * / TX 中断路径），收割过程中 DeleteIoUctx 可能 drop socket 的最后一个引用
     * （ctx->recv_sock）——内联 drop 会在本线程触发 ~UmqSocket -> DestroyLocalUmq
     * -> 再锁同一把非递归池锁 = 永久自死锁。此处用 RAII 标记本线程处于收割临界区，DeleteIoUctx 据此把
     * 最后引用延迟到锁外释放。
     * 此处用RAII做状态标记*/
    const bool reaping_prev = TxCqePoller::Instance().TxReapingInProgress();
    TxCqePoller::Instance().SetTxReapingInProgress(true);
    struct ReapingScope {
        bool prev;
        ~ReapingScope() noexcept
        {
            TxCqePoller::Instance().SetTxReapingInProgress(prev);
        }
    } reaping_scope{reaping_prev};
    Socket *sock_raw = poll_args.sock;
    int raw_socket = poll_args.sock ? poll_args.sock->raw_socket_ : -1;
    const bool trace_enabled = UbsPktTraceEnabled();
    umq_buf_t *buf[POLL_BATCH_MAX];
    STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_UMQ_POLL_BEGIN);
    PROF_START(UMQ_POLL_WRITE);
    int poll_num = UmqApi::umq_poll(poll_args.umq_handle, &poll_args.poll_option, buf, GlobalSetting::UBS_POLL_BATCH_MAX);
    if (poll_num > 0 && sock_raw != nullptr) {
        for (int i = 0; i < poll_num; i++) {
            if (buf[i] == nullptr) {
                continue;
            }
            umq_buf_pro_t *buf_pro = (umq_buf_pro_t *)buf[i]->qbuf_ext;
            if (buf_pro == nullptr) {
                continue;
            }
        }
    }
    STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_UMQ_POLL);

    if (poll_num == 0) {
        PROF_END(UMQ_POLL_WRITE, true);
        return poll_num;
    }

    if (poll_num < 0) {
        PROF_END(UMQ_POLL_WRITE, false);
        if (poll_args.silent_poll_err && poll_num < 0) {
            int savedErrno = errno;
            errno = UmqErrnoConverter::Convert(UmqOperation::WRITEV, poll_num, savedErrno);
            // EMLINK indicates no available jetty; the periodic TX poll will handle this case, no error handling is needed here.
            if (errno == EMLINK) {
                UBS_VLOG_DEBUG("[Debug] tx umq_poll() suspended: no available jetty. Queued for automatic retry, "
                               "umq handle: %lu.\n",
                               poll_args.umq_handle);
            } else {
                UBS_VLOG_ERR("[UMQ_API] umq_poll() failed for TX, local umq: %llu, ret: %d, "
                             "mapped errno: %d(%s), original errno: %d\n",
                             static_cast<unsigned long long>(poll_args.umq_handle), poll_num, errno,
                             UmqErrnoConverter::GetErrorDescription(UmqOperation::WRITEV, poll_num), savedErrno);
            }
        }
        return poll_num;
    }
    PROF_END(UMQ_POLL_WRITE, true);

    int wr_cnt = 0;
    int cur_wr_cnt;
    umq_buf_t *first_qbuf = nullptr;
    std::unordered_map<int, int> socket_wr_cnt_map{};
    std::unordered_set<int> rnr_notify_fds{};
    for (int i = 0; i < poll_num; ++i) {
        // bigdata control-SEND / READ completion (additive: returns false for
        // ordinary SEND_IMM traffic so the normal path below is unchanged).
        uint32_t bigdata_span = 0;
        int bigdata_progress_fd = -1;
        if (UbsBigdata::HandleTxCompletion(poll_args.sock, buf[i], &bigdata_span, &bigdata_progress_fd)) {
            auto *cqe_pro = (umq_buf_pro_t *)buf[i]->qbuf_ext;
            if (cqe_pro != nullptr) {
                if (trace_enabled) {
                    UbsStageTrace(raw_socket, cqe_pro->imm.user_data, STAGE_TX_CQE_BIGDATA, UbsPktTraceNowNs());
                }
            }
            wr_cnt += bigdata_span;
            if (bigdata_progress_fd >= 0) {
                socket_wr_cnt_map[bigdata_progress_fd] += bigdata_span;
            }
            continue;
        }
        // RNR 软反压通知：URMA 透传 RNR 但仍在重传 WR，这里不做断链，而是
        // 置位反压状态（抑制 EPOLLOUT / writev 返回 EAGAIN），数据 WR 仍在途。
        if (buf[i] != nullptr && buf[i]->status == UMQ_BUF_RNR_RETRY_CNT_EXC &&
            GlobalSetting::UBS_RNR_BACKPRESSURE_ENABLED) {
            HandleRnrNotify(poll_args.sock, buf[i], rnr_notify_fds);
            continue;
        }
        // 关闭背压开关时，SEND 继续走下面的错误分支做 legacy 断链；但 bigdata READ
        // 的通知 CQE 必须无条件跳过：READ 的 user_ctx 是 UbsBigQbufSlot*，不是
        // umq_buf_t*，落到 HandleTxCqeError 会按 qbuf 解引用/释放（越界），且会让
        // 同一个 READ WR 在通知 CQE 与终态 CQE 上各扣一次 inflight_wr_count_。
        // 通知 CQE 不代表 WR 完成，两个计数都不动，由终态 CQE 统一扣减
        // （HandleTxCompletion 已按 completion_span 处理 READ 计数）。
        if (buf[i] != nullptr && buf[i]->status == UMQ_BUF_RNR_RETRY_CNT_EXC) {
            auto *read_pro = reinterpret_cast<umq_buf_pro_t *>(buf[i]->qbuf_ext);
            if (read_pro != nullptr && read_pro->opcode == UMQ_OPC_READ) {
                continue;
            }
        }
        if (buf[i] == nullptr || buf[i]->status != 0 ||
            (first_qbuf = (umq_buf_t *)((umq_buf_pro_t *)(buf[i]->qbuf_ext))->user_ctx) == nullptr) {
            // set err_code to true to force a quick exit from current function.
            poll_args.err_code = ops_error_code::NORMAL_ERROR;

            if (buf[i] == nullptr) {
                UBS_VLOG_DEBUG("TX CQE is invalid, umq buffer is empty\n");
                continue;
            }

            if (buf[i]->status != 0) {
                error_cb.invoke(buf[i]);
                HandleTxCqeError(buf[i], wr_cnt, poll_args.sock);
                continue;
            }

            UBS_VLOG_DEBUG("TX CQE is invalid, status: %d%s\n", buf[i]->status,
                           first_qbuf == nullptr ? ", and umq buffer list is empty" : "");
            continue;
        }
        // 探测包
        if (HandleProbePacket(buf[i])) {
            continue;
        }
        // 正常业务包 (SMALL_DATA SEND completion)
        auto *cqe_pro = (umq_buf_pro_t *)buf[i]->qbuf_ext;
        if (cqe_pro != nullptr) {
            if (trace_enabled) {
                UbsStageTrace(raw_socket, cqe_pro->imm.user_data, STAGE_TX_CQE_SMALL_DATA, UbsPktTraceNowNs());
            }
        }
        // Cache socket_fd before ProcessTxCqe frees buf[i]
        int socket_fd = raw_socket >= 0 ? raw_socket :
            (cqe_pro != nullptr ? static_cast<int>(cqe_pro->umq_ctx) : -1);

        cur_wr_cnt = ProcessTxCqe(first_qbuf, buf[i], poll_args.sock, i == 0);
        if (cur_wr_cnt < 0) {
            STRACE_RESET(PATH_UB_TX_ASYNC);
            // set err_code to true to force a quick exit from current function.
            poll_args.err_code = ops_error_code::FATAL_ERROR;
            return wr_cnt;
        }

        wr_cnt += cur_wr_cnt;

        // buf[i] was freed inside ProcessTxCqe, use cached socket_fd
        if (socket_fd >= 0) {
            socket_wr_cnt_map[socket_fd] += cur_wr_cnt;
        }
    }
    STRACE_RESET(PATH_UB_TX_ASYNC);

    for (const auto &[fd, count] : socket_wr_cnt_map) {
        auto sock = ArraySet<Socket>::GetInstance().GetItem(fd);
        if (sock.Get() == nullptr) {
            UBS_VLOG_DEBUG("Socket %d has been removed.\n", fd);
            continue;
        }

        auto umq_sk = RefStaticCast<UmqSocket>(sock);
        auto tx_ops = umq_sk->GetTxOps();

        if (tx_ops == nullptr) {
            UBS_VLOG_DEBUG("Socket %d tx_ops is null, skipping tx_queue_avail update\n", fd);
            continue;
        }

        // jetty node 被 poll 空，它"可能"会被其他 socket 绑定
        tx_ops->IncTxAvail(count);

        // 本批有成功 CQE 且无新的 RNR 反压通知，说明接收端已恢复，解除反压。
        if (rnr_notify_fds.count(fd) == 0 && umq_sk->IsRnrBlocked()) {
            umq_sk->SetRnrBlocked(false);
            umq_sk->OnRnrRecover();
            UBS_VLOG_DEBUG("RNR backpressure released, socket fd: %d\n", fd);
        }

        // socket 会因为 ENOBUFS 而 EAGAIN、阻塞，这种情况下会被唤醒；但也有可能 socket 只是发送了一些数据未遇
        // 到阻塞，这时的 NotifyWritable() 不会生效，后续 brpc 也不会主动调用 EpollCtlMod 来触发。
        umq_sk->NotifyWritable();
    }

    PROC_EVENT_RECORD(STAGE_POINT_PROC_EVENT_TX_AND_TIMER, poll_num);

    // 唤醒因为 EMLINK 而被挂起的 socket. jetty node 被 poll 空不代表之前与它绑定的 socket 就不会占用它了，因
    // 此可能会存在多唤醒 socket 的情况。
    const int freed_jettys = std::exchange(poll_args.poll_option.tp_handle_free_num, 0);
    if (freed_jettys > 0) {
        UmqTpWaitQueue::Instance().WakeUp(freed_jettys);
    }

    if (wr_cnt > 0) {
        TxCqePoller::Instance().NotifyReaped(static_cast<uint32_t>(wr_cnt));
    }
    return wr_cnt;
}

int UmqTxHelper::ProcessTxCqe(umq_buf_t *start_qbuf, umq_buf_t *end_qbuf, Socket *sock, bool is_first_cqe)
{
    /* 链首已被前一轮 CQE/rollback 归还（重复 CQE / 重发轮次）：立即整体跳过。
     * 已归还链的 qbuf_next/data_size 均为 pool 元数据或新主数据，继续遍历
     * 得到的 wr_cnt 是垃圾值（污染 avail 记账），尾部 QBUF_LIST_NEXT 置空
     * 还会写坏 pool free-list / 新主的链。第一轮已完整回收，本轮零副作用。 */
    if (start_qbuf != nullptr && start_qbuf->alloc_state == 0) {
        UBS_VLOG_WARN("skip TX CQE processing: chain already returned to pool (head %p)\n", start_qbuf);
        return 0;
    }
    int wr_cnt = 0;
    int raw_socket = sock ? sock->raw_socket_ : -1;
    umq_buf_t *cur_qbuf = start_qbuf;
    umq_buf_t *last_qbuf = nullptr;
    umq_buf_t *wr_first_buf;

    do {
        wr_first_buf = cur_qbuf;
        int64_t left_size = (int64_t)wr_first_buf->total_data_size;
        while (cur_qbuf != nullptr && left_size > 0) {
            left_size -= cur_qbuf->data_size;
            if (!cur_qbuf->mempool_without_data) {
                /* with_data qbuf (e.g. coalesced SMALL_DATA with umq-allocated
                 * data): no brpc Block to DecRef, just umq_buf_free below. */
                last_qbuf = cur_qbuf;
                cur_qbuf = QBUF_LIST_NEXT(cur_qbuf);
                continue;
            }
            Block *block = DataToBlock(cur_qbuf->buf_data);
            if (block != nullptr) {
                /* 双释放修复：同一发送链在 bonding/RNR 重发后可能被 CQE 重复回收。
                 * 若当前 qbuf 节点已被前一轮归还（alloc_state==FREE），
                 * 继续 DecRef 会把 brpc Block 引用计数多减到 0，触发
                 * UmqZeroCopyAllocator::deallocate → umq_buf_free 二次归还。
                 * 修复：DecRef 前校验当前 qbuf 节点存活，已归还则跳过。 */
                if (cur_qbuf->alloc_state != 0) {
                    block->DecRef();
                }
            } else {
                UBS_VLOG_ERR("failed to locate brpc block for TX CQE data %p\n", cur_qbuf->buf_data);
            }
            last_qbuf = cur_qbuf;
            cur_qbuf = QBUF_LIST_NEXT(cur_qbuf);
        }
        wr_cnt++;
    } while (cur_qbuf != nullptr && wr_first_buf != end_qbuf);

    STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_PROCESS_CQE);
    uint32_t seq_no = 0;
    if (sock != nullptr && is_first_cqe) {
        auto *buf_pro = (umq_buf_pro_t *)start_qbuf->qbuf_ext;
        if (buf_pro != nullptr) {
            seq_no = buf_pro->imm.user_data;
        }
    }

    if (wr_first_buf == nullptr) {
        UBS_VLOG_ERR("TX umq buffer list is in error, TX user context does not contain the right list\n");
        return -1;
    }

    // 如果是一个 read OP, 那么它的 left_size=0.
    if (last_qbuf != nullptr) {
        QBUF_LIST_NEXT(last_qbuf) = nullptr;
    }

    /* 同一发送链被 bonding/RNR 重发复用 user_ctx 后，可能有两个 CQE 先后指向
     * 同一 start_qbuf。第一个 CQE 已整链 umq_buf_free，第二个 CQE 若再次
     * umq_buf_free 会把已归还的 without_data 头块再释放一次
     * （日志形态：qbuf %lu detect in without pool double free）。
     * 通过 alloc_state 判别：链首已被归还则整体跳过本次释放。 */
    if (start_qbuf != nullptr && start_qbuf->alloc_state != 0) {
        PROF_START(UMQ_BUF_FREE);
        UmqApi::umq_buf_free(start_qbuf);
        PROF_END(UMQ_BUF_FREE, true);
    } else if (start_qbuf != nullptr) {
        UBS_VLOG_WARN("skip chain release: TX CQE chain already returned to pool (head %p)\n", start_qbuf);
    }

    if (seq_no != 0) {
        /* TX_POST_ASYNC runs on the SHARE_JFR_RX_RUNNER epoll thread, not a
         * bthread, so ubs_get_thread_rpc_id() is always 0 here. Use seq_no
         * as trace_id — the visualizer keys by (source, local, remote, seq_no)
         * so per-direction seq_no reuse won't cause false cross-direction
         * pairing. */
        STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_BUF_FREE);
        STRACE_END(raw_socket, static_cast<uint64_t>(seq_no), PATH_UB_TX_ASYNC);
    }

    return wr_cnt;
}

void UmqTxHelper::HandleTxCqeError(umq_buf_t *qbuf, int &wr_cnt, Socket *sock)
{
    // 探测包错误处理
    if (HandleProbePacket(qbuf)) {
        return;
    }

    // 正常错误处理流程
    LogTxCqeErrorMsg(qbuf, sock);
    ProcessErrorTxCqe(qbuf);
    wr_cnt++;
}

bool UmqTxHelper::HandleProbePacket(umq_buf_t *qbuf)
{
    umq_buf_pro_t *buf_pro = reinterpret_cast<umq_buf_pro_t *>(qbuf->qbuf_ext);
    if (buf_pro->opcode == UMQ_OPC_SEND_IMM && buf_pro->imm.user_data == UmqSetting::UMQ_PROBE_USER_DATA_ID) {
        PROF_START(UMQ_BUF_FREE);
        UmqApi::umq_buf_free(qbuf);
        PROF_END(UMQ_BUF_FREE, true);
        return true; // 已处理
    }
    return false; // 不是探测包
}

void UmqTxHelper::LogTxCqeErrorMsg(umq_buf_t *buf, Socket *sock)
{
    auto bufStatus = static_cast<umq_buf_status_t>(buf->status);
    int mappedErrno = UmqErrnoConverter::ConvertBufStatus(UmqOperation::WRITEV, bufStatus, errno);
    const char *desc = UmqErrnoConverter::GetBufStatusDescription(UmqOperation::WRITEV, bufStatus);
    UBS_VLOG_ERR("cqe error: buf status %lu, mapped errno: %d, desc: %s\n", buf->status, mappedErrno, desc);

    if (bufStatus == UMQ_BUF_SUCCESS) {
        return;
    }
    ::ock::ubs::txstat::CqeErr cqe_bucket;
    switch (bufStatus) {
        case UMQ_BUF_RNR_RETRY_CNT_EXC_ERR:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_RNR;
            break;
        case UMQ_BUF_ACK_TIMEOUT_ERR:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_ACK_TIMEOUT;
            break;
        case UMQ_FAKE_BUF_FC_ERR:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_FC;
            break;
        case UMQ_BUF_REM_RESP_LEN_ERR:
        case UMQ_BUF_REM_UNSUPPORTED_REQ_ERR:
        case UMQ_BUF_REM_OPERATION_ERR:
        case UMQ_BUF_REM_ACCESS_ABORT_ERR:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_REMOTE;
            break;
        case UMQ_BUF_LOC_LEN_ERR:
        case UMQ_BUF_LOC_OPERATION_ERR:
        case UMQ_BUF_LOC_ACCESS_ERR:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_LOCAL;
            break;
        default:
            cqe_bucket = ::ock::ubs::txstat::CQE_ERR_OTHER;
            break;
    }

    UmqTxOps *tx_ops = nullptr;
    if (sock != nullptr) {
        auto *umq_sock = static_cast<UmqSocket *>(sock);
        tx_ops = umq_sock->GetUmqTxOps();
    }
    UMQ_CQE_ERR_ADD(tx_ops, cqe_bucket);

    switch (buf->status) {
        case UMQ_BUF_SUCCESS:
            return;

        case UMQ_FAKE_BUF_FC_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: flow control failed\n");
            break;

        case UMQ_FAKE_BUF_FC_ERR_FATAL:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: flow control fatal failed\n");
            break;

        case UMQ_BUF_UNSUPPORTED_OPCODE_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: unsupported opcode\n");
            break;

        case UMQ_BUF_LOC_LEN_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: local length too long\n");
            break;

        case UMQ_BUF_LOC_OPERATION_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: local op err\n");
            break;

        case UMQ_BUF_LOC_ACCESS_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: access to local memory error\n");
            break;

        case UMQ_BUF_REM_RESP_LEN_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: remote rx buffer length error\n");
            break;

        case UMQ_BUF_REM_UNSUPPORTED_REQ_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: remote does not support req\n");
            break;

        case UMQ_BUF_REM_OPERATION_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: remote jetty can not complete op\n");
            break;

        case UMQ_BUF_REM_ACCESS_ABORT_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: remote jetty access memory error\n");
            break;

        case UMQ_BUF_ACK_TIMEOUT_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: remote jetty does not send ack\n");
            break;

        case UMQ_BUF_RNR_RETRY_CNT_EXC_ERR:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: RNR retry exhausted (fatal), status=%lu\n",
                         static_cast<unsigned long>(buf->status));
            {
                auto *buf_pro = reinterpret_cast<umq_buf_pro_t *>(buf->qbuf_ext);
                int rnr_fd = static_cast<int>(buf_pro->umq_ctx);
                auto rnr_sock = ArraySet<Socket>::GetInstance().GetItem(rnr_fd);
                if (rnr_sock.Get() != nullptr) {
                    static_cast<UmqSocket *>(rnr_sock.Get())->OnRnrTimeout();
                }
            }
            break;

        case UMQ_BUF_RNR_RETRY_CNT_EXC:
            /* URMA 透传的 RNR 软反压信号（status=99）：正常由 PollUmqTxInternal
             * 的软反压拦截处理（HandleRnrNotify，不断链）。仅在
             * UBS_RNR_BACKPRESSURE_ENABLED=false 时落此（旧行为断链），仅打日志。 */
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: RNR soft backpressure signal (backpressure disabled), status=%lu\n",
                         static_cast<unsigned long>(buf->status));
            break;

        case UMQ_BUF_WR_FLUSH_ERR:
            break;

        case UMQ_BUF_WR_SUSPEND_DONE:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: suspend done\n");
            break;

        case UMQ_BUF_WR_FLUSH_ERR_DONE:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: flush err done\n");
            break;

        case UMQ_BUF_WR_UNHANDLED:
            // See umq_ub_flush_seq
            UBS_VLOG_ERR("[UMQ_CQE] It wont be here.\n");
            break;

        case UMQ_BUF_LOC_DATA_POISON:
        case UMQ_BUF_REM_DATA_POISON:
            UBS_VLOG_ERR("[UMQ_CQE] cqe error: not supported yet\n");
            break;

        default:
            UBS_VLOG_ERR("[UMQ_CQE] unreachable! status=%d\n", buf->status);
            break;
    }
}

void UmqTxHelper::ProcessErrorTxCqe(umq_buf_t *first_qbuf)
{
    if (first_qbuf->status >= UMQ_FAKE_BUF_FC_UPDATE) {
        if (first_qbuf->alloc_state != 0) {
            UmqApi::umq_buf_free(first_qbuf);
        } else {
            UBS_VLOG_WARN("skip FC UPDATE release: qbuf already returned to pool (head %p)\n", first_qbuf);
        }
        return;
    }
    umq_buf_t *cur_qbuf = first_qbuf;
    umq_buf_t *last_qbuf = nullptr;
    /* 与 ProcessTxCqe 同源：链首已归还则整体跳过，不再走已污染的链 */
    if (first_qbuf->alloc_state == 0) {
        UBS_VLOG_WARN("skip error TX CQE processing: chain already returned to pool (head %p)\n", first_qbuf);
        return;
    }
    int64_t left_size = (int64_t)cur_qbuf->total_data_size;
    while (cur_qbuf != nullptr && left_size > 0) {
        left_size -= cur_qbuf->data_size;
        if (!cur_qbuf->mempool_without_data) {
            /* with_data qbuf: no brpc Block to DecRef, just umq_buf_free. */
            last_qbuf = cur_qbuf;
            cur_qbuf = QBUF_LIST_NEXT(cur_qbuf);
            continue;
        }
        Block *block = DataToBlock(cur_qbuf->buf_data);
        if (block != nullptr) {
            /* 与 ProcessTxCqe 同源的双释放修复：当前 qbuf 节点已被前一轮归还则跳过 DecRef */
            if (cur_qbuf->alloc_state != 0) {
                block->DecRef();
            }
        } else {
            UBS_VLOG_ERR("failed to locate brpc block for error TX CQE data %p\n", cur_qbuf->buf_data);
        }
        last_qbuf = cur_qbuf;
        cur_qbuf = QBUF_LIST_NEXT(cur_qbuf);
    }
    // 如果是一个 read OP, 那么它的 left_size=0.
    if (last_qbuf != nullptr) {
        QBUF_LIST_NEXT(last_qbuf) = nullptr;
    }
    /* 同一发送链被重发复用 user_ctx 后可能二次回收：链首已在 pool 中则整体跳过 */
    if (first_qbuf->alloc_state != 0) {
        PROF_START(UMQ_BUF_FREE);
        UmqApi::umq_buf_free(first_qbuf);
        PROF_END(UMQ_BUF_FREE, true);
    } else {
        UBS_VLOG_WARN("skip chain release: error TX CQE chain already returned to pool (head %p)\n", first_qbuf);
    }
}

void UmqTxHelper::HandleRnrNotify(Socket *sock, umq_buf_t *buf, std::unordered_set<int> &rnr_notify_fds)
{
    Socket *target = sock;
    SocketPtr sock_holder;
    if (target == nullptr && buf != nullptr) {
        auto *buf_pro = reinterpret_cast<umq_buf_pro_t *>(buf->qbuf_ext);
        int fd = static_cast<int>(buf_pro->umq_ctx);
        sock_holder = ArraySet<Socket>::GetInstance().GetItem(fd);
        target = sock_holder.Get();
    }

    if (target != nullptr) {
        auto *umq_sk = static_cast<UmqSocket *>(target);
        const bool first_entry = !umq_sk->IsRnrBlocked();
        umq_sk->SetRnrBlocked(true);
        // 清空可写就绪位，避免 EpollCtlMod 期间补发 EPOLLOUT 事件
        umq_sk->ReadyAndExchange();
        rnr_notify_fds.insert(target->raw_socket_);
        // 反压异常事件：首次进入打 WARN 便于跟踪；重传中重复上报 status=10 仅打 DEBUG 防刷屏。
        if (first_entry) {
            umq_sk->OnRnrEnter();
            UBS_VLOG_WARN("RNR backpressure entered, socket fd: %d, status: %lu\n", target->raw_socket_,
                          static_cast<unsigned long>(buf != nullptr ? buf->status : 0));
        } else {
            UBS_VLOG_DEBUG("RNR backpressure notification repeated, socket fd: %d\n", target->raw_socket_);
        }
    }

    // RNR 软反压通知 buffer：数据 WR 仍在途（URMA 持续重传 / bonding 路径切换
    // 可能复用该 userctx 重发），不能提前释放。若此处 umq_buf_free，bonding
    // 重发完成后新 CQE 携带同一已释放 buf 回来 → double free。buf 及 qbuf 链表
    // 保持完整，由最终 CQE（重传成功 status=0，或重试耗尽 status=99）走正常
    // 释放路径处理；若此处切断 QBUF_LIST_NEXT，最终 CQE 遍历链表时会因
    // total_data_size 未归零而误判 FATAL。
}

Block *UmqTxHelper::DataToBlock(void *data)
{
    umq_buf_t *qbuf = UmqApi::umq_data_to_head(data);
    if (qbuf == nullptr || qbuf->buf_data == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Block *>(qbuf->buf_data);
}

int UmqTxHelper::PollUmqTxForFcReturn(uint64_t umq_handle)
{
    umq_io_option_t poll_option = {UMQ_IO_OPTION_FLAG_DIRECTION, UMQ_IO_TX,
                                   UmqSetting::UMQ_IO_OPTION_DEFAULT_TP_HANDLE_IDX};
    ops_error_code err_code = ops_error_code::OK;
    PollArgs poll_args(umq_handle, poll_option, err_code, nullptr);
    poll_args.silent_poll_err = UmqSetting::UMQ_TP_TYPE == POOL;

    int ret = PollUmqTx(poll_args, [](umq_buf_t *qbuf) {
        auto buf_pro = (umq_buf_pro_t *)qbuf->qbuf_ext;
        auto socket_fd = static_cast<int>(buf_pro->umq_ctx);
        auto sock_ref = ArraySet<Socket>::GetInstance().GetItem(socket_fd);
        auto *socket_ptr = sock_ref.Get();
        if (socket_ptr == nullptr) {
            UBS_VLOG_DEBUG("socket is NULL in socket fd=%d\n in TX CQE error for FC", socket_fd);
            return;
        }

        // 异步关闭. 等待下次 EPOLLIN 事件时关闭.
        // brpc 总是会关注 EPOLLIN 事件, 将读端关闭会产生一次 epoll 事件, 之后 brpc 会尝试从 m_fd 读
        // 取数据, 预期返回 0 表示 EOF. 之后 brpc 会自动处理 socket 的关闭.
        LibcApi::shutdown(socket_fd, SHUT_RD);
        UBS_VLOG_DEBUG("closing socket fd=%d\n in TX CQE error for FC", socket_fd);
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
    if (poll_args.silent_poll_err && ret < 0) {
        int savedErrno = errno;
        errno = UmqErrnoConverter::Convert(UmqOperation::WRITEV, ret, savedErrno);
        if (errno == EMLINK) {
            UBS_VLOG_DEBUG(
                "[Debug] fc tx umq_poll() suspended: no available jetty. Dropped and will retry at next umq scan, "
                "umq handle: %lu.\n",
                umq_handle);
        } else {
            UBS_VLOG_ERR("[UMQ_API] umq_poll() failed for fc tx, local umq: %llu, ret: %d, "
                         "mapped errno: %d(%s), original errno: %d\n",
                         static_cast<unsigned long long>(umq_handle), ret, errno,
                         UmqErrnoConverter::GetErrorDescription(UmqOperation::WRITEV, ret), savedErrno);
            return UBS_ERROR;
        }
    }
    return UBS_OK;
}

int UmqTxHelper::PollUmqTxByTpIdx(uint64_t umq_handle, uint32_t tp_idx)
{
    umq_io_option_t poll_option = {UMQ_IO_OPTION_FLAG_DIRECTION | UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
                                   UMQ_IO_TX, tp_idx, 0, 0};
    ops_error_code err_code = ops_error_code::OK;
    PollArgs poll_args(umq_handle, poll_option, err_code, nullptr);
    poll_args.silent_poll_err = true;

    return PollUmqTx(poll_args, [](umq_buf_t *qbuf) {
        auto buf_pro = (umq_buf_pro_t *)qbuf->qbuf_ext;
        if (buf_pro == nullptr) {
            UBS_VLOG_ERR("PollUmqTxByTpIdx: TX CQE error, buf_pro is NULL, status: %lu\n",
                         static_cast<unsigned long>(qbuf->status));
            return;
        }
        auto socket_fd = static_cast<int>(buf_pro->umq_ctx);
        auto sock_ref = ArraySet<Socket>::GetInstance().GetItem(socket_fd);
        auto *socket_ptr = sock_ref.Get();
        if (socket_ptr == nullptr) {
            UBS_VLOG_DEBUG("PollUmqTxByTpIdx: socket fd=%d not found, status: %lu\n",
                           socket_fd, static_cast<unsigned long>(qbuf->status));
            return;
        }
        LibcApi::shutdown(socket_fd, SHUT_RD);
        UBS_VLOG_WARN("PollUmqTxByTpIdx: closing socket fd=%d on TX CQE error, status: %lu\n",
                      socket_fd, static_cast<unsigned long>(qbuf->status));
        socket_ptr->State(SOCK_STAT_CLOSE);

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
}

} // namespace umq
} // namespace ubs
} // namespace ock

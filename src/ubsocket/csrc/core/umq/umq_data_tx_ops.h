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
#ifndef UBS_COMM_UMQ_DATA_TX_H
#define UBS_COMM_UMQ_DATA_TX_H

#include <cstdint>
#include <memory>

#include "core/ubsocket_data_tx.h"
#include "profiling/statistics/tx_stat_defs.h"
#include "umq_backend.h"
#include "umq_setting.h"

namespace ock {
namespace ubs {
namespace umq {

class UmqTxOps : public DataTxOps {
public:
    explicit UmqTxOps(int fd, uint64_t umq_handle = UMQ_INVALID_HANDLE) : local_umqh_(umq_handle)
    {
        fd_ = fd;
        // 初始化链表头尾为空
        QBUF_LIST_INIT(&head_buf_);
        QBUF_LIST_INIT(&tail_buf_);
        // 初始化流控与统计计数器为 0
        unsolicited_bytes_ = 0;
        unsolicited_wr_num_ = 0;
        unsignaled_wr_num_ = 0;
        if (GlobalSetting::UBS_STAT_ENABLE) {
            tx_stat_counters_.reset(new txstat::TxStatCounters());
            std::memset(tx_stat_counters_.get(), 0, sizeof(txstat::TxStatCounters));
        }
    }

    ~UmqTxOps() override = default;

    txstat::TxStatCounters *GetTxStatCounters() const { return tx_stat_counters_.get(); }

    ConverterPtr BuildIovConverter(const struct iovec *iov, int iovcnt) override;

    ConverterPtr BuildBufferConverter(const void *buf, size_t size) override;

    // 分配发送缓冲区
    uintptr_t AllocTxBuf(uint32_t size, uint32_t count) override;

    // 发送请求
    int PostSend(const SocketPtr &sock, uintptr_t buf, uint32_t batch, const ConverterPtr &cvt) override;

    int PollTx(Socket *sock) override;

    uint32_t IOBufSize() override;

    // Flush
    void FlushTx(Socket *sock, uint32_t timeout_ms = FLUSH_TIMEOUT_MS) override;

    void WakeUpTx(Socket *sock);

    bool Writable(const SocketPtr &sock) override;

    /* Drain pending TX CQEs to completion regardless of the get_and_ack_event_
     * / tx_queue_avail_num_ state. Used by the background TxCqePoller (timer
     * triggered) to reclaim SQ slots that PollTx's third branch would only
     * poll once per call, leaving CQEs to accumulate under high throughput
     * and eventually stall the SQ (status: 12). */
    void ForceDrainTx(Socket *sock) override;

    /* Single-shot TX CQE poll: reclaim at most POLL_BATCH_MAX CQEs in one
     * umq_poll call, without drain-to-empty. Bounded latency per socket
     * in the RX active loop; remaining CQEs reclaimed by TX-only events. */
    void QuickPollTx(Socket *sock) override;

    /* Poll TX CQEs once and return the number of CQEs reclaimed. Used by
     * DoReadOffer's inline READ-completion wait loop to check if READ WRs
     * have completed without the full poll-to-empty semantics of
     * ForceDrainTx. */
    int PollUmqTxOnce(Socket *sock);

private:
    // 处理 umq_post 失败时的坏 buffer
    uint32_t HandleBadQBuf(const SocketPtr &sock, umq_buf_t *head_qbuf, umq_buf_t *bad_qbuf, umq_buf_t *last_head_qbuf,
                           uint32_t batch, uint16_t unsolicited_wr_num, uint32_t unsolicited_bytes,
                           uint16_t unsignaled_wr_num, uint32_t *buf_num);
    Block *DataToBlock(void *data);
    int PollUmqTx(Socket *sock, bool poll_to_empty);
    int DoUmqTxPoll(Socket *sock, ops_error_code &err_code);
    int GetAndAckEvent();
    int DpRearmTxInterrupt();
    void ProcessTracePacket(const SocketPtr &sock, umq_buf_t *cur_buf, int seq_no, int i, uint64_t tx_total_len);

private:
    // --- 私有成员变量 ---
    // umq 相关的句柄
    uint64_t local_umqh_ = UMQ_INVALID_HANDLE;

    /* m_tx.m_head_buf -> |umq_buf 0| -> |umq_buf 1| -> ... -> |umq_buf n| <- m_tx.m_tailbuf */
    umq_buf_list_t head_buf_ = {0};
    umq_buf_list_t tail_buf_ = {0};

    uint32_t unsolicited_bytes_ = 0;  // length of accumulated work request without setting solicited
    uint16_t unsolicited_wr_num_ = 0; // number of accumulated work request without setting solicited
    uint16_t unsignaled_wr_num_ = 0;  // number of accumulated work request without setting signaled

    std::unique_ptr<txstat::TxStatCounters> tx_stat_counters_;
};
} // namespace umq
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_UMQ_DATA_TX_H

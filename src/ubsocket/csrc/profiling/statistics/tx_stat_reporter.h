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

/*
 * TX-STAT: 采样与落盘。
 * 复用 tx poller 线程（POOL: ubs_tp_tx 1ms / SINGLE: ubs_tx_poller 100ms），
 * 通过 OnTick(expirations) 三级过滤后，按需聚合并裸 write 落盘。
 */
#ifndef UBS_COMM_TX_STAT_REPORTER_H
#define UBS_COMM_TX_STAT_REPORTER_H

#include <atomic>
#include <cstdint>

#include "profiling/statistics/tx_stat_block.h"

namespace ock {
namespace ubs {
namespace txstat {

/* 一次聚合快照（全局计数求和）。含发送方向两类埋点：提交侧 post + 完成侧 cqe。 */
struct TxStatSnapshot {
    uint64_t post_ok = 0;
    uint64_t post_err[POST_ERR_MAX] = {0};
    uint64_t cqe_err[CQE_ERR_MAX] = {0};

    /* 相对 prev 的增量（计数单调，结果 >=0）。 */
    TxStatSnapshot Delta(const TxStatSnapshot &prev) const noexcept;
};

/* 聚合所有线程块（实现见 tx_stat_block.cpp）。 */
void Aggregate(TxStatSnapshot &out) noexcept;

/* 所有异常计数之和（脏标记，见 tx_stat_block.cpp 的 g_err_total）。 */
uint64_t TotalErrSeq() noexcept;

class TxStatReporter {
public:
    static TxStatReporter &Instance() noexcept
    {
        static TxStatReporter inst;
        return inst;
    }

    /* ubsocket_init 中、UBS_INITED=true 之前调用（单线程，处于 GlobalSetting::MUTEX 保护下）。 */
    void Init() noexcept;
    /* ubsocket_uninit 中、所有 TX 收割线程 Stop 之后调用。 */
    void Finalize() noexcept;

    /* 由 tx poller 线程每个 timer tick 调用。expirations 为该次 timer 触发的次数（0 亦可）。 */
    void OnTick(uint64_t expirations) noexcept;

    /* 暴露给单测/调试：当前聚合快照。 */
    void Snapshot(TxStatSnapshot &out) const noexcept { Aggregate(out); }

private:
    TxStatReporter() = default;
    ~TxStatReporter() = default;
    TxStatReporter(const TxStatReporter &) = delete;
    TxStatReporter &operator=(const TxStatReporter &) = delete;

    void SlowPathReport(uint64_t now_ns) noexcept;
    int FormatLine(const TxStatSnapshot &d, uint64_t now_ns, const char *tag) noexcept;
    bool heartbeat_due(uint64_t now_ns) noexcept;

    /* 配置（Init 后只读） */
    uint64_t interval_ms_ = 1000;
    uint64_t interval_ns_ = 1000ULL * 1000000ULL;
    uint64_t max_bytes_ = 64ULL * 1024 * 1024;
    uint64_t heartbeat_ns_ = 0;
    uint64_t tick_gate_ = 10;
    uint64_t start_ns_ = 0;

    /* 运行期状态（多 timer 线程并发，需同步） */
    std::atomic<uint64_t> tick_{0};
    std::atomic<uint64_t> last_ns_{0};
    std::atomic_flag report_lock_ = ATOMIC_FLAG_INIT;

    uint64_t prev_err_seq_ = 0;

    TxStatSnapshot prev_{};

    char line_[8192] = {0};
};

}  // namespace txstat
}  // namespace ubs
}  // namespace ock

#endif  // UBS_COMM_TX_STAT_REPORTER_H

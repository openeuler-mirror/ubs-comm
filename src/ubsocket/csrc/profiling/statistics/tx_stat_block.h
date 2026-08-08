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
 * TX-STAT: 全局计数 + 热路径自增宏。
 *
 * 设计要点（性能）：
 *  - 热路径只做：1 次 bool 读(g_tx_stat_on) + 1 次 ++ 自增。
 *  - 用 volatile uint64_t 而非 std::atomic：本统计只看失败率趋势、绝对计数允许失真，
 *    因此并发 ++ 在多核下的丢更新（read-modify-write 无原子保证）可接受——分子分母按
 *    相近比例丢失，比值趋势基本保留。volatile 仅用于强制每次 ++ 都落真实内存，防止编译器
 *    把计数缓存进寄存器造成大块丢失。
 *  - 不追求精确：快照读亦为普通读，读到的值可能略滞后，窗口增量基本准确。
 *  - 默认开启：g_tx_stat_on 初值 true，除非 GlobalSetting 显式关闭或日志文件打开失败。
 *  - 发送方向两类埋点：A) PostSend 提交侧 umq_post 失败；B) tx poll 线程处理 TX CQE 完成异常。
 *    不含接收方向（RX 数据面 umq_poll）。
 */
#ifndef UBS_COMM_TX_STAT_BLOCK_H
#define UBS_COMM_TX_STAT_BLOCK_H

#include <cstdint>
#include "common/ubsocket_defines.h"  // LIKELY 宏（热路径分支预测）
#include "profiling/statistics/tx_stat_defs.h"

namespace ock {
namespace ubs {
namespace txstat {

/* 总开关（单线程 Init/Finalize 写，运行期多埋点线程只读；初值 true=默认开启）。 */
extern volatile bool g_tx_stat_on;

/*
 * 全局计数。定义见 tx_stat_block.cpp。
 * POST 系列单独 alignas(64) 缓解 false sharing（提交侧多发送线程争抢同一计数器）。
 * volatile 强制每次 ++ 落真实内存，防止编译器寄存器缓存导致大块丢失；
 * 绝对计数在多核并发下会丢更新，本统计只看失败率趋势，可接受。
 */
alignas(64) extern volatile uint64_t g_post_ok;
alignas(64) extern volatile uint64_t g_post_err[POST_ERR_MAX];

/* 脏标记：任一异常计数自增时同步 ++（O(1) 读，用于稳态零 IO 短路）。 */
alignas(64) extern volatile uint64_t g_err_total;

/* 发送完成侧异常计数（埋点 B）：TX CQE 完成状态 != 0 的桶计数。 */
alignas(64) extern volatile uint64_t g_cqe_err[CQE_ERR_MAX];

/*
 * 语义化热路径宏（领域专用，调用点只用这些，不暴露底层数组）。
 * 命名：UMQ_<域>_<动作>_ADD。
 *   - POST：提交侧 umq_post 计数（埋点 A）
 *   - CQE ：发送完成侧异常计数（埋点 B，tx poll 线程处理 TX CQE 完成事件）
 * 带 ERR 的宏同时打脏标记 g_err_total++（异常计数），用于稳态零 IO 短路。
 * 全部为 volatile ++，保证每次自增都落真实内存。
 */
#define UMQ_POST_OK_ADD()                                                                      \
    do {                                                                                       \
        if (LIKELY(::ock::ubs::txstat::g_tx_stat_on)) {                                        \
            ++::ock::ubs::txstat::g_post_ok;                                                   \
        }                                                                                      \
    } while (0)

#define UMQ_POST_ERR_ADD(k)                                                                    \
    do {                                                                                       \
        if (LIKELY(::ock::ubs::txstat::g_tx_stat_on)) {                                        \
            ++::ock::ubs::txstat::g_post_err[(k)];                                             \
            ++::ock::ubs::txstat::g_err_total;                                                 \
        }                                                                                      \
    } while (0)

#define UMQ_CQE_ERR_ADD(k)                                                                     \
    do {                                                                                       \
        if (LIKELY(::ock::ubs::txstat::g_tx_stat_on)) {                                        \
            ++::ock::ubs::txstat::g_cqe_err[(k)];                                              \
            ++::ock::ubs::txstat::g_err_total;                                                 \
        }                                                                                      \
    } while (0)

}  // namespace txstat
}  // namespace ubs
}  // namespace ock

#endif  // UBS_COMM_TX_STAT_BLOCK_H

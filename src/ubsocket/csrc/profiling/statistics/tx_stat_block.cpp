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

#include "profiling/statistics/tx_stat_block.h"
#include "profiling/statistics/tx_stat_reporter.h"  // TX-STAT: TxStatSnapshot (Aggregate 产出/消费)

#include <cstring>

namespace ock {
namespace ubs {
namespace txstat {

/* 总开关：初值 true = 默认开启（除非 GlobalSetting 显式关闭或日志打开失败）。 */
volatile bool g_tx_stat_on = true;

/*
 * 全局计数（进程内共享，无 TLS）。
 * POST 系列单独 alignas(64) 缓解 false sharing（提交侧多发送线程争抢同一计数器）。
 * volatile：每次 ++ 强制落真实内存，防编译器寄存器缓存造成大块丢失；
 * 多核并发 ++ 会丢更新（read-modify-write 无原子保证），本统计只看失败率趋势，可接受。
 */
alignas(64) volatile uint64_t g_post_ok = 0;
alignas(64) volatile uint64_t g_post_err[POST_ERR_MAX] = {0};
alignas(64) volatile uint64_t g_cqe_err[CQE_ERR_MAX] = {0};

/* 脏标记：任一异常计数自增时同步 ++（O(1) 读，用于稳态零 IO 短路）。 */
alignas(64) volatile uint64_t g_err_total = 0;

/* 所有异常计数之和（脏标记，用于稳态零 IO 短路）。O(1) 读。 */
uint64_t TotalErrSeq() noexcept
{
    return g_err_total;
}

/* 聚合全局计数到快照（普通读，可能读到滞后值，下一窗口自动补齐）。 */
void Aggregate(TxStatSnapshot &out) noexcept
{
    std::memset(&out, 0, sizeof(out));

    out.post_ok = g_post_ok;
    for (int i = 0; i < POST_ERR_MAX; ++i) {
        out.post_err[i] = g_post_err[i];
    }
    for (int i = 0; i < CQE_ERR_MAX; ++i) {
        out.cqe_err[i] = g_cqe_err[i];
    }
}

}  // namespace txstat
}  // namespace ubs
}  // namespace ock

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
#include "urma_tx_plan.h"

#include "common/ubsocket_defines.h"
#include "urma_setting.h"
#include "urma_socket_types.h"

namespace ock {
namespace ubs {
namespace urma {

TxPlan &TxPlan::Local() noexcept
{
    /* 函数级 thread_local: 每线程惰性驻留一份; TxPlan 为平凡类型, 无析构登记开销 */
    static thread_local TxPlan localPlan;
    return localPlan;
}

void TxPlan::Reset() noexcept
{
    count = 0;
    totalBytes = 0;
}

void TxPlan::Append(int16_t endPos, TxBatchPath path, size_t bytes) noexcept
{
    /* 容量安全性见 TxPlan 类注释: 批数 ≤ 有效 iov 数 ≤ CAPACITY, 无需边界检查 */
    TxBatch &batch = batches[count];
    batch.endPos = endPos;
    batch.path = path;
    batch.bytes = bytes;
    ++count;
}

ThresholdTxPlanBuilder &ThresholdTxPlanBuilder::Instance() noexcept
{
    static ThresholdTxPlanBuilder instance;
    return instance;
}

bool ThresholdTxPlanBuilder::Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept
{
    plan.Reset();
    if (UNLIKELY(iov == nullptr || iovcnt <= 0)) {
        return true; /* 空输入: 产出空策略, totalBytes == 0 */
    }
    if (UNLIKELY(iovcnt > TxPlan::CAPACITY)) {
        return false; /* 超容: 由调用方翻译为 EINVAL(对齐 writev(2) 的 IOV_MAX 语义) */
    }

    const uint32_t threshold = UrmaInlineDataThreshold(UrmaSetting::UBS_SND_BUFF_ALLOC_UNIT);
    const size_t largeLimit = static_cast<size_t>(UrmaSetting::UBS_WRITE_LARGE_THRESHOLD);

    /* 状态机与 WriteVOnce 原分批逻辑逐条等价。同一时刻至多一个未切分的批, 由四个状态变量描述:
     * hasUnsplitBatch(是否存在)、batchIsLarge(路径类型)、batchCount/batchBytes(累积量)。
     * 不变量: hasUnsplitBatch == false ⇒ 累积量已清零(初始即零, 或随切分清零), 故开新批只需置标志位。
     * 批只在有效 iov 入批时开启, 开启的批必有有效内容, 因此每个策略批区间内至少含一个有效 iov
     * (批数 ≤ 有效 iov 数 ≤ CAPACITY, Append 无需越界守卫)。 */
    bool hasUnsplitBatch = false;
    bool batchIsLarge = false;
    /* 当前批有效 iov 计数, 仅大包批用于阈值判定; 不能用区间长度代替: 区间内夹杂的 null/空 iov 不应计入 */
    size_t batchCount = 0;
    /* 当前批有效字节运行和 */
    size_t batchBytes = 0;

    /* 切分当前批: 固化 [前批 endPos, endPos) 为一个策略条目, 批从此不可再追加 iov;
     * LARGE/INLINE 在此唯一决断; 切分同时清零累积量(维持头部不变量) */
    const auto splitBatch = [&](int16_t endPos) noexcept {
        plan.Append(endPos, batchIsLarge ? TxBatchPath::LARGE : TxBatchPath::INLINE, batchBytes);
        hasUnsplitBatch = false;
        batchCount = 0;
        batchBytes = 0;
    };

    for (int i = 0; i < iovcnt; ++i) {
        const size_t len = iov[i].iov_len;
        if (iov[i].iov_base == nullptr || len == 0) {
            continue; /* 与 SumValidIov 口径一致: 稀疏 iov 不计入任何批与 totalBytes */
        }
        plan.totalBytes += len;
        const bool isLarge = len > threshold;

        /* 路径切换: 未切分的异类批立即切分(即使只含 1 个 iov 也先走, 顺序优先于攒批),
         * 接收端尽早感知已累积消息, wire 顺序随切换点切批天然保持 */
        if (hasUnsplitBatch && batchIsLarge != isLarge) {
            splitBatch(static_cast<int16_t>(i));
        }
        if (!hasUnsplitBatch) { /* 开新批(涵盖"无批"与"刚切分"两种来源); 累积量已由不变量保证为零 */
            hasUnsplitBatch = true;
            batchIsLarge = isLarge;
        }

        batchBytes += len;
        /* 维护陷阱: ++batchCount 是条件内副作用, 只允许大包路径执行(&& 短路保证小包路径不触
         * 发自增); 下方 else if 的 !isLarge 守卫不可省 —— 大包 iov(len > threshold)必然使
         * batchBytes 超过 threshold, 缺守卫时会误走小包切分分支, 把 LARGE 批错标为 INLINE
         * 且切点错位, 改变 wire 行为。 */
        if (isLarge && ++batchCount > largeLimit) {
            /* 大包批: 计数超过 largeLimit 即整批切分(含当前 iov), 待下一个有效 iov 开新批
             * (尾部切分据此跳过空区间) */
            splitBatch(static_cast<int16_t>(i + 1));
        } else if (!isLarge && batchBytes > threshold) {
            /* 小包批: 字节溢出时在 i 处切分(不含当前 iov), 当前 iov 就地重启新一轮累积,
             * 批保持开启, 无需再走开新批路径 */
            plan.Append(static_cast<int16_t>(i), TxBatchPath::INLINE, batchBytes - len);
            batchBytes = len;
        }
    }

    /* 尾部切分: hasUnsplitBatch 时批内必有有效 iov(开启即入批), 无空区间风险 */
    if (hasUnsplitBatch) {
        splitBatch(static_cast<int16_t>(iovcnt));
    }
    return true;
}

} // namespace urma
} // namespace ubs
} // namespace ock

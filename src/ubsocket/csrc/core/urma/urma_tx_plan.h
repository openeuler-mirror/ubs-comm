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
#ifndef UBS_COMM_URMA_TX_PLAN_H
#define UBS_COMM_URMA_TX_PLAN_H

#include <cstdint>
#include <sys/uio.h>

namespace ock {
namespace ubs {
namespace urma {

/* 批次发送路径: 由策略条目携带, 执行接口据此分发 */
enum class TxBatchPath : uint8_t {
    INLINE = 0, /* 小包路径: ctrl 头 + payload 内联拷入 send_buf, WRITE_IN_BAND (WriteInline) */
    LARGE = 1   /* 大包路径: 页缓冲描述符 + PRE_WRITE, 接收端 RDMA READ 主动拉取 (WriteLargePath) */
};

/*
 * 发送策略条目: 逻辑格式 [endPos, path]。
 * 策略按序切分整个 iov 数组: 首批区间 [0, endPos), 后续批区间 [前批 endPos, 本批 endPos),
 * 批间首尾相接、互不重叠; 区间可夹带 null/空 iov(各写路径内部自动跳过, 不影响字节流)。
 * bytes 为单趟遍历顺带累计的批内有效字节总数(与 SumValidIov 口径一致), 供执行层免二次回扫。
 */
struct TxBatch {
    int16_t endPos;   /* 本批结束位置(iov 数组开区间下标); writev iovcnt 上限 IOV_MAX=1024, int16 可完全表示 */
    TxBatchPath path; /* 本批发送路径 */
    size_t bytes;     /* 本批有效字节总数(派生数据) */
};

/*
 * 发送策略容器: 固定容量数组, 借 ThreadLocal 栈变量复用, 热路径零堆分配。
 * 容量安全性: 每个策略批区间至少含一个有效 iov(批只在有效 iov 入批时开启)且批区间互不重叠,
 * 故批数 ≤ 有效 iov 数 ≤ iovcnt ≤ CAPACITY, Append 无需越界守卫。
 * 非重入约定: WriteVOnce 全程持用一份, 写路径无同线程嵌套调用。
 */
class TxPlan {
public:
    static constexpr int CAPACITY = 1024; /* == IOV_MAX: 单次 writev 的 iov 数组容量上限 */

    /* ThreadLocal 实例: 每线程一份, 首次访问时惰性驻留 */
    static TxPlan &Local() noexcept;

    void Reset() noexcept;
    void Append(int16_t endPos, TxBatchPath path, size_t bytes) noexcept;

    TxBatch batches[CAPACITY];
    int32_t count = 0;     /* 已生成批数 */
    size_t totalBytes = 0; /* 全量有效字节总数 */
};

/*
 * 发送策略生成接口: 负责划分整个 iov 数组, 产出有序批切分, 作为执行接口
 * (UrmaTxOps::ExecuteTxPlan) 的输入。要求单趟遍历并顺带累计 totalBytes。
 * 后续场景(优先级调度、自适应融合等)提供各自实现。
 * 契约: Build 重置 plan 后从头生成; 返回 false 表示输入超容(iovcnt > TxPlan::CAPACITY)。
 */
class TxPlanBuilder {
public:
    virtual ~TxPlanBuilder() = default;

    virtual bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept = 0;
};

/*
 * 缺省策略实现: 阈值切分, 与 WriteVOnce 原内联分批逻辑逐条等价(完整规则见 Build 实现)。
 * 无状态, 进程级单例。
 */
class ThresholdTxPlanBuilder : public TxPlanBuilder {
public:
    static ThresholdTxPlanBuilder &Instance() noexcept;

    bool Build(const struct iovec *iov, int iovcnt, TxPlan &plan) noexcept override;

private:
    ThresholdTxPlanBuilder() = default;
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_TX_PLAN_H

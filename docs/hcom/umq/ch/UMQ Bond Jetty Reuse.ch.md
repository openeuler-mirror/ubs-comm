# UMQ Bond 模式 Jetty 异步重建复用设计

| 项 | 内容 |
|---|---|
| 模块 | `src/hcom/umq/src/umq_ub/`（jetty pool / poll/post 数据面 / 符号加载）+ `src/ubsocket/csrc/core/umq/`（配套） |
| 状态 | 已实现（hcom/umq 侧步骤 1-6；ubsocket 侧步骤 7 待配套实现） |
| 日期 | 2026-09-07 |

## 1. 背景与问题

### 1.1 现状：ACK_TIMEOUT 的两条处理路径

TX 方向 poll 到错误 CQE 后，`umq_ub_poll_tx_single` / `umq_ub_poll_fc_tx` 在跳过良性状态（`URMA_CR_WR_FLUSH_ERR_DONE` / `URMA_CR_WR_SUSPEND_DONE` / `BOND_CR_FLOW_CONTROL_NOTIFY`）后调用
`umq_ub_process_cr_err_for_jetty_pool`（`umq_pro_ub.c`）：

```c
static void umq_ub_process_cr_err_for_jetty_pool(ub_queue_t *queue, urma_cr_t *cr,
    uint32_t tp_handle_idx, umq_io_option_t *option)
{
    // bond vjetty will rebuild pjetty
    if (cr->status != URMA_CR_ACK_TIMEOUT_ERR ||
        is_umq_ub_bonding_dev(umq_ub_queue_cfg_get(queue)->dev_ctx->urma_ctx->dev->name)) {
        return;
    }
    umq_ub_jetty_node_list_t *jetty_node_list = umq_ub_queue_jetty_node_list_get(queue);
    if (is_umq_ub_main_queue(queue->create_flag) && is_umq_ub_share_transport(queue->create_flag) &&
        ((option->flag & UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX) != 0 && jetty_node_list != NULL &&
        tp_handle_idx < jetty_node_list->list_len)) {
        umq_ub_jetty_node_mark_err(jetty_node_list->node_list[tp_handle_idx]);
    } else if (is_umq_ub_logic_queue(queue->create_flag)) {
        umq_ub_jetty_node_mark_err((jetty_pool_node_t *)(uintptr_t)queue->jetty_node);
    }
}
```

- **非 bond 模式**：`umq_ub_jetty_node_mark_err(node)` 置 `is_jetty_err = true`。此后
  post 侧在 `umq_ub_post_tx` 的 `is_jetty_err` 预检（`umq_pro_ub.c:504`）处被拦截并走
  `RECOVER_JETTY_NODE` 重建借用；node 归还池时经 `umq_ub_jetty_node_free` 的 err 分支路由到
  `relay_q`（终态隔离，不再参与分配）。ubsocket 侧每个 ACK_TIMEOUT 错误 buf 还会触发
  `UmqTransportPool::RebuildTp`（modify → unregister → destroy → CreateOneTp），断链重建以
  保证数据正确性（ACK_TIMEOUT 意味着 RPC 丢包、数据可能混乱）。
- **bond 模式**：函数直接 return。urma bond 层的 vjetty 会在 pjetty 故障时异步重建
  pjetty（`urma_jetty_t` 句柄保持有效），umq 侧不做任何标记。

### 1.2 问题

1. **bond 模式 umq 侧无保护**：urma 重建失败时 node 仍留在 `active_q` / 线程 cache 继续被
   分配使用，故障以持续 post 失败 / 错误 CQE 的形式反复出现。
2. **bond 模式缺少资源复用手段**：ACK_TIMEOUT 意味着 RPC 已丢包、数据可能混乱，ubsocket
   侧对受影响的连接做断链拆除（`RebuildTp`：modify → unregister → destroy → CreateOneTp）
   是**必要的正确行为**——保证数据正确性。但断链拆除后，被拆除的 jetty 资源中可能有部分
   已被 urma 异步重建恢复，直接整体丢弃会浪费这些可复用资源。当前缺少探测手段，无法区分
   "已恢复可用"与"仍故障"的 jetty。
3. **缺少恢复探测手段**：`is_jetty_err` 是单向标记，一旦置位只能等 `RebuildTp` 拆除重建，
   无法探测"urma 侧已重建完成、jetty 可继续使用"并复用。

### 1.3 新增接口

urma bond 模式新增查询接口（当前仓库尚未集成，需随 URMA SDK 头文件更新）：

```c
bool bondp_jetty_is_available(const urma_jetty_t *jetty);
```

语义：对 bond vjetty 查询其内部 pjetty 重建状态，仅返回可用与否（`true`/`false`），直接
表示 urma 重建结果。urma 内部有异步状态机在重试，umq 无需关心重建进度细节——`true` 即
重建完成、jetty 可用；`false` 即仍在重建或重建失败，umq 保留 node 在 recover_q 等待后续
探测。

## 2. 设计目标

1. bond 模式 ACK_TIMEOUT 时**先乐观查询** `bondp_jetty_is_available(node->jetty[IO])`：
   - 若返回 `true`（urma 重建已完成），node **继续保留在 `active_q`**，不移动、不标记，
     立即可继续 post/poll，零迁移成本最大化复用；
   - 仅在返回 `false`（仍在重建或重建失败）时，才将 node 移入 jetty pool 内**独立的
     故障链表** `recover_q`（区别于终态 `relay_q`），与 urma 异步重建并行，等待恢复。
2. `umq_post` 申请不到空闲 jetty（EMLINK miss）时，主动调用 `bondp_jetty_is_available`
   探测故障链表，恢复完成的 node 回到 `active_q` 复用，进一步最大化 Jetty 复用率。
3. **无 probe 上限、全故障返回特定错误码**：探测 `bondp_jetty_is_available` **不设单 node
   失败次数上限**——recover_q 中持续不可用的 node **不转** `is_jetty_err`/`relay_q`，而是继续
   留在 recover_q 等待。当 EMLINK miss 触发 probe、**`active_count == 0`（整池无任何健康可
   分配节点，所有 jetty 都在 recover_q）且一个批次（≤`UMQ_UB_JETTY_PROBE_BATCH` 个 node）内
   未复活任何 node**时，`umq_ub_post_tx` 返回特定错误码 `UMQ_ERR_ENOSR`（"Out of streams
   resources"）通知应用层**整个 Jetty 池已损坏，需降级通信，不再使用 umq 通信**。`active_count > 0`
   时（池中仍有健康可分配节点，如 probe 持锁期间有其他线程归还健康节点入 active_q）即使 probe
   无果也只返回 `UMQ_ERR_EMLINK` 瞬态重试，**绝不降级**。该错误码经 `UmqErrnoConverter` 映射为
   `ENOSR` 透传至应用。
4. 非 bond 模式行为完全不变；应用保证 umq 与 liburma.so 配套升级，新符号一定存在。
5. 数据面关键路径零新增锁竞争：故障捕获的乐观查询仅在错误 CQE 路径（非热路径）发生，
   miss 探测仅在 EMLINK miss 时发生，正常流量不感知。
6. **恢复 node 降优先级**（可延后）：经历过 ACK_TIMEOUT（即 urma bond 内部做过资源重建）
   的 node，即使已恢复可用，归还池时放到 `active_q` **链表尾**，使后续分配优先命中"从未
   出过故障"的 node，减少性能抖动（重建后的 jetty 可能存在路径切换 / cache 冷启动等
   瞬态开销）。此项为优化项，若实现难度大（涉及 `umq_ub_jetty_node_free` TLS cache 溢出
   归还路径的分标记分支逻辑）可**放低实现优先级**，延后到后续迭代，不影响核心复用与
   降级机制的可用性。
7. **ubsocket 侧最小改动**：umq 内部闭环全部新逻辑，ubsocket 仅对 `UMQ_ERR_ENOSR`/`ENOSR`
   新增一个错误分支（致命降级），不参与 recovering/recover_q/probe 的任何状态管理。

## 3. 总体思路

```
                    TX poll 错误 CQE (ACK_TIMEOUT / LOC_LEN_ERR / LOC_ACCESS_ERR)
                                 │
              ┌──────────────────┴──────────────────┐
              │  is_umq_ub_bonding_dev == false     │  is_umq_ub_bonding_dev == true
              ▼                                     ▼
     umq_ub_jetty_node_mark_err          bondp_jetty_is_available(node->jetty[IO])  (optimistic probe)
     (is_jetty_err = true)                          │
              │                          ┌──────────┴──────────┐
              │                          ▼                     ▼
              │                    available              not available
              │                          │                     │
              │                          ▼                     ▼
              │                  留在 active_q        umq_ub_jetty_node_mark_recovering (new)
              │                  (零迁移, 立即可用)      (is_jetty_recovering = true)
              │                                                │
              │                                                ▼
              │                                free / 归还时路由到 recover_q (new)
              │                                (独立故障链表, 等待 urma 重建结果; 无 probe 上限)
              │                                                │
              │                                                │  umq_post → umq_ub_jetty_node_alloc
              │                                                │  EMLINK miss (active_q + TLS cache 空)
              │                                                ▼
              │              probe: 从游标 probe_cursor 起，遍历 recover_q 最多 UMQ_UB_JETTY_PROBE_BATCH 个 node
              │                 调 bondp_jetty_is_available(node->jetty[IO])
              │                                      ┌───────┴────────┐
              │                                      ▼                ▼
              │                                available          batch 内无可用
              │                                      │                │
              │                                      ▼                ▼
              │                          clear recovering;     active_count == 0 ?
              │                          push active_q;          ┌─────┴────┐
              │                          eventfd + avail_cb      ▼           ▼
              │                          唤醒 EMLINK 等待者     是          否(active_q 仍有健康节点)
              │                                              │           │
              │                                              ▼           ▼
              │                              errno = UMQ_ERR_ENOSR   errno = UMQ_ERR_EMLINK
              │                              整池损坏, 降级通信       瞬态重试, 等健康节点归还唤醒
              │                              (应用层可重试)          (绝不降级)
              ▼
   free 时路由到 relay_q (终态, 不再分配)
```

三条主线：

1. **故障捕获**（第 5.1 节）：`umq_ub_process_cr_err_for_jetty_pool` 的 bond 分支先乐观查询
   `bondp_jetty_is_available`：可用则 node 留在 `active_q`（零迁移，立即可用）；不可用才打
   recovering 标记，node 归还池时路由到 `recover_q`。
2. **探测复用与全故障降级**（第 5.3-5.4 节）：`umq_ub_jetty_node_alloc` 的 miss 路径从池级
   游标 `probe_cursor` 起遍历 recover_q 最多 `UMQ_UB_JETTY_PROBE_BATCH` 个 node，探测成功即
   复活；**仅当 `active_count == 0`（整池无任何健康可分配节点）且 probe 批次未恢复任何 node
   时，才返回降级信号** `UMQ_ERR_ENOSR` 通知应用层整池损坏需降级。`active_count > 0`（probe
   持锁期间有其他线程归还健康节点入 active_q）时即使 probe 无果也只返回 `UMQ_ERR_EMLINK`
   瞬态重试，绝不降级。应用层若选择重试，游标继续推进，后续 probe 仍可能复活已恢复的 node。
3. **终态兼容**（第 6 节）：`modify_err_and_to_relay` / `RebuildTp` / `node_remove` 等既有
   拆除路径统一识别 recovering 节点，保证拆除语义不被新状态破坏。

## 4. 数据结构变更

### 4.1 `jetty_pool_t`（`umq_ub_jetty_pool.c`）

```c
typedef struct jetty_pool {
    ...
    urpc_list_t recover_q;          // NEW: bond ACK_TIMEOUT nodes awaiting urma async rebuild
    uint32_t recover_count;         // NEW: current count in recover_q (protected by lock)
    jetty_pool_node_t *probe_cursor; // NEW: 游标——上次 probe 停止位置, 下次从此继续 (protected by lock)
    uint64_t acc_probe_count;       // NEW: cumulative bondp_jetty_is_available probes
    uint64_t acc_revive_count;      // NEW: cumulative nodes revived from recover_q
    uint64_t acc_all_dead_count;    // NEW: cumulative all-recover-dead 事件 (整池损坏触发次数)
    ...
} jetty_pool_t;
```

- `init`：`urpc_list_init(&pool->recover_q)`，`probe_cursor = NULL`，计数清零。
- `uninit`：与 `relay_q` 一同释放（节点逐个 `free(node)`，与现有 relay_q 处理相同）。

### 4.2 `jetty_pool_node_t`（`umq_ub_private.h`）

```c
typedef struct jetty_pool_node {
    ...
    bool is_jetty_recovering;    // NEW: bond ACK_TIMEOUT, urma async rebuild in flight
    ...
} jetty_pool_node_t;
```

- 状态语义（与既有字段对齐）：

| 字段 | 置位者 | 含义 | 归属链表 | 可再分配 |
|---|---|---|---|---|
| `is_jetty_recovering` | bond ACK_TIMEOUT 错误路径 | urma 异步重建中 | `recover_q` | 探测恢复后是 |
| `is_jetty_err` | 非 bond 错误路径 / `modify_err_and_to_relay` / `node_remove` | 终态错误 | `relay_q` | 否 |

- `umq_ub_jetty_pool_get_free_node` 现有 `memset(node, 0, sizeof)` 已保证新字段初始为
  false/0，无需额外初始化代码。
- recover_q 中持续不可用的 node **不转终态**（不转 `is_jetty_err`/`relay_q`），始终保留
  在 recover_q 等待 urma 异步重建结果；整池损坏由"批次探测无可用"统一判定（见 5.4）。

> **延后项（低优先级，不纳入本期 plan）**：`ever_recovered` 粘性历史标记 + 归还时降优先级
> （push_back active_q）。该优化项不影响核心复用与降级机制，完整设计见 5.6 节，实施时若难
> 度大可延后到后续迭代。

### 4.3 统计扩展（`umq_ub_jetty_pool.h`）

```c
typedef struct umq_ub_jetty_pool_stats {
    ...
    uint64_t recovering_num;     // NEW: nodes currently in recover_q
    uint64_t acc_probe_num;      // NEW: cumulative bondp_jetty_is_available calls
    uint64_t acc_revive_num;     // NEW: cumulative nodes revived from recover_q
    uint64_t acc_all_dead_num;   // NEW: cumulative all-recover-dead events (整池损坏触发次数)
} umq_ub_jetty_pool_stats_t;
```

`umq_ub_transport_pool_stats_get_impl`（`umq_ub_impl.c:3539`）同步增加字段映射。

### 4.4 符号加载（`umq_symbol_private.h/.c`）

```c
// umq_symbol_private.h — typedef 与表项
typedef bool (*bondp_jetty_is_available_t)(const urma_jetty_t *jetty);
struct umq_symbol_urma_t {
    ...
    bondp_jetty_is_available_t bondp_jetty_is_available;
};
```

- **配套保证**：应用保证 umq 与 liburma.so 配套升级，新符号 `bondp_jetty_is_available`
  一定存在。dlopen 路径直接用现有 `LOAD_SYMBOL` 加载（缺符号即 `return -1`，符合配套保证
  语义——版本不匹配直接加载失败，而非降级运行）；UMQ_STATIC_LIB 路径链接期绑定。**无需**
  `LOAD_SYMBOL_OPT` 可选加载宏，**无需**调用点 NULL 检查。
- 调用点直接走函数指针：
  ```c
  static bool umq_ub_bondp_jetty_is_available(const urma_jetty_t *jetty)
  {
      return umq_symbol_urma()->bondp_jetty_is_available(jetty);
  }
  ```
- 头文件依赖：`urma_ubagg.h` 已在 `umq_ub_private.h` include（第 27 行），bondp 接口声明
  由 URMA SDK 提供，无需仓库侧改动。

## 5. 核心路径变更

### 5.1 故障捕获：`umq_ub_process_cr_err_for_jetty_pool`

**入参简化**：函数新增 `jetty_pool_node_t *node` 入参，**调用点直接传入已持有的 node**，函数内部
不再通过 `jetty_node_list` / `queue->jetty_node` 重复解析。**竞态安全依据**：poll 期间 node 的
引用计数由 `umq_ub_poll_get_jetty_node` → `umq_ub_is_jetty_node_owner` 的 CAS（`umq_ref` +1）
持有，在 `umq_ub_poll_release_jetty_node` 释放前（即本函数处理完成前）node 不会被归还池中，
调用点持有的 node 及其 `jetty[]` 指针在本函数执行期间恒有效。main+share_transport 队列的
`node_list[idx]` 为 main 队列长期持有（非池化借用），同样安全。

bond 分支**先乐观查询 `bondp_jetty_is_available`，可用则保留在 active_q，不可用才打 recovering 标记**（非 bond 路径保持不变）：

> **触发错误码（2026-09-30 刷新）**：原设计仅 `URMA_CR_ACK_TIMEOUT_ERR` 触发 bond 乐观查询。
> 刷新为 bond 模式下三种 CQE 错误码均触发隔离 + 可用性查询：
> `URMA_CR_ACK_TIMEOUT_ERR`（重传超限）、`URMA_CR_LOC_LEN_ERR`（本地数据过长）、
> `URMA_CR_LOC_ACCESS_ERR`（本地内存访问错误）——三者均预示 pjetty 路径可能处于 urma 异步重建中。
> 非 bond 路径**不变**：仍仅 `URMA_CR_ACK_TIMEOUT_ERR` 走 `mark_err`（终态隔离 relay_q），
> 两种本地错误在非 bond 下为不可处置（bail out，既有行为）。

```c
static void umq_ub_process_cr_err_for_jetty_pool(ub_queue_t *queue, urma_cr_t *cr,
    jetty_pool_node_t *node, ub_queue_jetty_index_t jetty_idx)
{
    if (node == NULL) {
        return;
    }
    bool is_bond = is_umq_ub_bonding_dev(umq_ub_queue_cfg_get(queue)->dev_ctx->urma_ctx->dev->name);
    if (!is_bond) {
        if (cr->status != URMA_CR_ACK_TIMEOUT_ERR) {
            return;
        }
        umq_ub_jetty_node_mark_err(node);
        return;
    }
    if (cr->status != URMA_CR_ACK_TIMEOUT_ERR &&
        cr->status != URMA_CR_LOC_LEN_ERR &&
        cr->status != URMA_CR_LOC_ACCESS_ERR) {
        return;
    }
    if (umq_symbol_urma()->bondp_jetty_is_available(node->jetty[jetty_idx])) {
        return;
    }
    urma_jetty_t *jetty = node->jetty[jetty_idx];
    urma_eid_t *eid = &jetty->jetty_id.eid;
    uint32_t jid = jetty->jetty_id.id;
    UMQ_LIMIT_VLOG_ERR(VLOG_UMQ_URMA_CQE, "UMQ(ID:%u), bond jetty[%d] get cqe err status[%d], eid: " EID_FMT
        ", jetty_id: %u, mark recovering\n", queue->umq_id, jetty_idx, (int)cr->status, EID_ARGS(*eid), jid);
    umq_ub_jetty_node_mark_recovering(node);
}
```

**实现结构说明**：非 bond 分支在前（`!is_bond` → ACK_TIMEOUT-only `mark_err`），bond 分支在后（三状态 guard → 乐观查询 → `mark_recovering`）。日志打印 `(int)cr->status` 覆盖三种错误码（不再硬编码 "URMA_CR_ACK_TIMEOUT_ERR"）。

**调用点适配**（两处调用点均已持有 node，直接传入即可）：

- TX poll 路径（`umq_ub_poll_tx_single`）：传入已有的 `polling_node`（`umq_pro_ub.c:2172/2177`，
  main+share 时 = `node_list[tp_handle_idx]`，logic 时 = `queue->jetty_node`，非池化时 = NULL），
  cr 来自 IO jfc，故 `jetty_idx = UB_QUEUE_JETTY_IO`：
  ```c
  umq_ub_process_cr_err_for_jetty_pool(queue, &cr[i], polling_node, UB_QUEUE_JETTY_IO);
  ```
- FC poll 路径（`umq_ub_poll_fc_tx`）：该路径现有 `jfs_jfc` 解析时已取到
  `jetty_node_list->node_list[tp_handle_idx]`（`umq_pro_ub.c:2021-2024`），提取为局部变量传入；
  logic 队列传 `(jetty_pool_node_t*)(uintptr_t)queue->jetty_node`；cr 来自 FC jfc，
  故 `jetty_idx = UB_QUEUE_JETTY_FLOW_CONTROL`（FC poll 调用点在 `queue->flow_control != NULL`
  守卫内，node 的 FC jetty 必然非空）：
  ```c
  jetty_pool_node_t *fc_node = (is_umq_ub_main_queue(...) && is_umq_ub_share_transport(...)) ?
      jetty_node_list->node_list[tp_handle_idx] : (jetty_pool_node_t*)(uintptr_t)queue->jetty_node;
  umq_ub_process_cr_err_for_jetty_pool(queue, &cr[i], fc_node, UB_QUEUE_JETTY_FLOW_CONTROL);
  ```

> **原 `tp_handle_idx` / `option` 入参移除**：node 定位已上移到调用点，函数内部不再需要
> `tp_handle_idx` 和 `option`（原用于 `option->flag & TP_HANDLE_IDX` 判断 + `tp_handle_idx`
> 索引 `node_list`）。`cr` 仍需保留（读 `cr->status`）。调用点 1/2 同步删除这两个实参。
>
> **per-jetty 查询（修正）**：node 作为一个整体被借用（IO + FC 两个 jetty），任一 jetty 坏则
> 整个 node 不可用。错误路径查**触发上述三种错误之一的那个 jetty**（`jetty_idx`）的
> `bondp_jetty_is_available`——FC poll 的 cr 来自 FC jfc，须查 `node->jetty[FC]` 而非 IO。
> 恢复路径要求 node 的**所有** jetty 都可用才复活（见 §5.3）。**流控未开启**（node 无 FC jetty，
> `node->jetty[FC] == NULL`）时恢复路径自然跳过 FC 检查，错误路径的 FC 调用点由
> `queue->flow_control != NULL` 守卫保证只在流控开启时进入。早期设计假设"查 IO 即可反映整个
> vjetty 重建状态"已被推翻：`bondp_jetty_is_available(jetty)` 反映的是该具体 jetty 的重建状态，
> IO 与 FC jetty 的可用性可能不一致。

> **乐观查询的并发安全**：查询时 node 可能正被其他线程 post（IN_USE）。`bondp_jetty_is_available`
> 是只读查询（读 urma 重建状态），对正在进行的 `urma_post_jetty_send_wr` / `urma_poll_jfc`
> 安全——urma bond 层保证 vjetty 重建期间 post 会被 urma 内部处理（重建未完成时 post
> 返回失败或排队，重建完成后 post 成功）。即查询结果为"可用"时，并发的 post 要么已经
> 成功、要么即将成功，node 无需隔离；查询结果为"不可用"时才进入 recover_q，此时 node
> 若正被借用（IN_USE），由 free 路径异步路由到 recover_q（见 5.2）。

### 5.2 新增池接口：`umq_ub_jetty_node_mark_recovering`

```c
// 语义：CAS 置位 is_jetty_recovering（幂等），统计 +1。
// 前置条件：调用方已通过 bondp_jetty_is_available 确认 node 不可用（仍在重建或重建失败）。
// 不移动节点：节点当前可能是 IN_USE（logic queue 正在借用）或 IDLE-in-pool。
//   - IN_USE：由 umq_ub_jetty_node_free 的 recovering 分支路由到 recover_q（与
//     umq_ub_jetty_node_free 现有 is_jetty_err 分支同构）。
//   - IDLE 且 in_global_pool（active_q）：加锁取出并 push recover_q，active_count--。
//   - IDLE 且在 TLS cache（in_global_pool == false）：置位标记即可，节点下次被
//     umq_ub_jetty_node_alloc 从 cache 取出时因标记命中而走 recycle 分支（见 5.3）。
void umq_ub_jetty_node_mark_recovering(jetty_pool_node_t *node);
```

IN_USE → free 路由的实现（在 `umq_ub_jetty_node_free` 内，紧邻现有 is_jetty_err 分支）：

```c
if (node->is_jetty_recovering) {
    (void)pthread_spin_lock(&pool->lock);
    if (node->is_jetty_recovering) {          // re-check under lock（同 err 分支模式）
        pool->active_count++;                 // 对称补偿：alloc 时未计入 active，free 时补记
        recycle_node_to_recover_q(pool, node);
        (void)pthread_spin_unlock(&pool->lock);
        return UMQ_SUCCESS;
    }
    (void)pthread_spin_unlock(&pool->lock);
}
```

> `recycle_node_to_recover_q`（新增 inline，仿 `recycle_node_to_relay_q`）：置 IDLE、
> `in_global_pool = true`、push `recover_q`、`recover_count++`。
>
> **active_count 补偿说明**：`relay_q` 路径中 free 时 `pool->active_count++` 是补偿
> modify_err_and_to_relay 场景（等待 ref drain 期间节点已从 active_q 摘除、
> active_count 已减）。recovering 路径不走 modify 的摘除逻辑，若 mark_recovering 对
> active_q 中的节点也做了"摘除 + active_count--"，则 free 路由时同样需要 ++ 补偿。两条
> 路径（IN_USE 路由 / active_q 摘除）的计数对称性在实现时统一核对，原则：**节点离开
> active_q 才减 active_count，节点进入 active_q 才加**，recover_q/replay_q 内部不参与
> active_count。

### 5.3 探测复用：`umq_ub_jetty_node_alloc` miss 路径（游标步进 + 批量上限）

在第 3 步 "No available jettys"（`acc_miss_count++` 之后、`errno = UMQ_ERR_EMLINK` 之前）
插入 probe：

```c
// 3.5 Bond recovery probe: when normal channels are exhausted, try to revive nodes
//     parked in recover_q by asking urma whether the async rebuild finished.
//     游标步进：从上次停止位置继续，每轮最多探测 UMQ_UB_JETTY_PROBE_BATCH 个 node，
//     避免在 recover_q 很大时单次 miss 遍历全部造成长尾。
bool all_recover_dead = false;
jetty_pool_node_t *revived = umq_ub_jetty_pool_probe_recover_q(&all_recover_dead);
if (revived != NULL) {
    revived->borrow_limit = pool->baseline.tx_depth;
    (void)__atomic_add_fetch(&pool->in_use_count, 1, __ATOMIC_RELAXED);
    (void)__atomic_add_fetch(&pool->acc_alloc_count, 1, __ATOMIC_RELAXED);
    return revived;
}

// 3. No available jettys.
(void)__atomic_add_fetch(&pool->acc_miss_count, 1, __ATOMIC_RELAXED);
UMQ_LIMIT_VLOG_DEBUG(VLOG_UMQ, "No available jetty\n");
// all_recover_dead 仅在"probe 持锁末尾 active_count == 0 且本批次未复活任何 node"时为 true：
// probe 持锁期间若有其他线程归还健康节点入 active_q（active_count > 0），说明池中仍有可用
// 节点——此时仅返回 EMLINK 瞬态重试，不降级。
// 只有当整池所有 jetty 都在 recover_q 且批次探测全部不可用时，才判定整池损坏、返回 ENOSR。
if (all_recover_dead) {
    errno = UMQ_ERR_ENOSR;
} else {
    errno = UMQ_ERR_EMLINK;
}
umq_perf_record_write(UMQ_PERF_RECORD_TRANSPORT_ALLOC_JETTY_NODE, start_timestamp);
return NULL;
```

**出口语义**：`all_recover_dead == true` 时返回 `UMQ_ERR_ENOSR`（整池损坏），否则仍
`UMQ_ERR_EMLINK`（暂无可用，等重试）。**降级前置条件**：`all_recover_dead` 为 true 的
必要条件是 probe **持锁末尾的即时快照 `active_count == 0`**。走到 miss 第 3 步时
`while (pool->active_count > 0)` 已退出（当前线程视角 active_count 为 0），但 probe 持锁
遍历期间其他线程可能正在归还节点（IN_USE→IDLE 入 active_q）使 active_count 回升——此时
池中仍有健康节点，绝不降级，仅返回 `EMLINK`。即 `active_count == 0` 守卫确保"整池确无任何
健康可分配节点"时才降级，排除"节点被借出或驻留他线程 TLS cache、当前线程拿不到"的误降级。

#### 游标步进机制

```c
#define UMQ_UB_JETTY_PROBE_BATCH  8   // 每轮 probe 最多探测的 node 数（bond 池规模 100，~13 轮覆盖全量）
```

- **动机**：recover_q 在极端场景下可能堆积较多故障节点（如批量 ACK_TIMEOUT）。若每次
  EMLINK miss 都从头全量遍历，单次 miss 的锁持有时间与 `bondp_jetty_is_available` 调用
  次数线性增长，造成 alloc miss 长尾。**游标步进**让每次 miss 只探测固定上限
  `UMQ_UB_JETTY_PROBE_BATCH` 个 node，从上次停止位置继续，多轮 miss 才覆盖全量。
- **覆盖保证**：连续多次 miss（应用层收到 ENOSR 后若选择重试）会逐步推进游标，最终
  覆盖 recover_q 全量；若期间某 node 恢复，立即复活并推进游标。
- **降级判定简化**：**不要求覆盖 recover_q 全量才判定 all-dead**——单次 probe 批次
  （≤BATCH 个 node）未复活任何 node，**且 `active_count == 0`**（整池无健康可分配节点）时
  即直接返回降级信号。这样去掉了"环形遍历回到起点"的复杂判定逻辑。`active_count == 0`
  守卫保证池中仍有健康节点（被他线程借出）时不误降级，仅返回 EMLINK。代价是：recover_q
  较大且整池确无健康节点时，可能在前几个 node 尚未恢复时提前返回 ENOSR，但应用层若选择
  重试，游标继续推进，后续 probe 仍能覆盖剩余 node。即降级是"尽早通知"，应用层决定是否
  立即降级或重试。
- **`UMQ_UB_JETTY_PROBE_BATCH` 取值**（基于 `bondp_jetty_is_available` 实现 + bond 池规模
  100）：
  - 该函数为**无锁纯内存读**：仅用 `atomic_load` 遍历 `bondp_comp_t` 内 20 个
    `p_jetty`/`valid` entry，无 mutex/spinlock、无 syscall、无 I/O，数据在 L1 cache 内。
    单次调用最坏路径（返回 false，遍历全部 20 entry）约 **30-50ns**（aarch64）；返回 true
    时首个 valid 即早返回，更快。
  - **bond 池典型规模 100**：全量覆盖需 `ceil(100 / BATCH)` 轮 miss。BATCH=8 需 13 轮，
    BATCH=16 需 7 轮，BATCH=32 需 4 轮。
  - **建议 `UMQ_UB_JETTY_PROBE_BATCH = 8`**：
    - 8 次 bondp 调用 ≈ 0.4μs（持 pool spinlock），锁持有时间极短，对 alloc/free 吞吐
      零影响。
    - "批次无果即降级"语义下（`active_count == 0` 守卫已排除池中仍有健康节点的误降级），
      BATCH=8 在整池确无健康节点时可能需多轮 miss 才覆盖到 recover_q 中已恢复 node，但
      应用层收到 ENOSR 后可自行重试，游标逐轮推进最终覆盖全量——降级准确性由重试保证，
      非单轮覆盖。
    - 单轮锁持有时间最短（0.4μs vs BATCH=32 的 1.6μs），数据面抖动最小；整池损坏感知
      时延略增（13 轮 vs 4 轮），但整池损坏是低频终态事件，感知时延非关键指标。
  - 可调性：宏定义便于实测调整。若实测误报频繁或整池损坏感知时延不可接受，可调大 BATCH
    （如 16/32）；若锁竞争敏感，可调小（如 4）。

`umq_ub_jetty_pool_probe_recover_q` 实现要点：

```c
static jetty_pool_node_t *umq_ub_jetty_pool_probe_recover_q(bool *all_recover_dead)
{
    *all_recover_dead = false;
    // fast path: 没有故障节点则直接返回，miss 路径零开销
    if (__atomic_load_n(&g_jetty_pool.recover_count, __ATOMIC_ACQUIRE) == 0) {
        return NULL;
    }

    (void)pthread_spin_lock(&g_jetty_pool.lock);
    uint32_t remaining = UMQ_UB_JETTY_PROBE_BATCH;
    jetty_pool_node_t *start = g_jetty_pool.probe_cursor;
    jetty_pool_node_t *node = (start != NULL) ? start :
        (jetty_pool_node_t *)urpc_list_front(&g_jetty_pool.recover_q);

    while (node != NULL && remaining > 0) {
        jetty_pool_node_t *next = (jetty_pool_node_t *)urpc_list_next(&g_jetty_pool.recover_q, &node->node);
        // node 作为一个整体被借用（IO + FC），所有 jetty 都可用才复活：IO 总查，FC 仅在
        // 流控开启（node->jetty[FC] != NULL）时查。&& 短路：IO 仍坏时跳过 FC 探测。
        if (umq_ub_bondp_jetty_is_available(node->jetty[UB_QUEUE_JETTY_IO]) &&
            (node->jetty[UB_QUEUE_JETTY_FLOW_CONTROL] == NULL ||
             umq_ub_bondp_jetty_is_available(node->jetty[UB_QUEUE_JETTY_FLOW_CONTROL]))) {
            // 恢复：摘出 recover_q，清标记，复活为可分配节点
            urpc_list_remove(&node->node);
            g_jetty_pool.recover_count--;
            node->is_jetty_recovering = false;
            g_jetty_pool.acc_revive_count++;
            g_jetty_pool.probe_cursor = next;      // 游标推进到下一个
            // 不 push active_q（当前线程马上要用），直接借出
            node->borrow_limit = g_jetty_pool.baseline.tx_depth;
            node->in_global_pool = false;
            __atomic_store_n(&node->state, JETTY_POOL_NODE_IN_USE, __ATOMIC_RELEASE);
            (void)pthread_spin_unlock(&g_jetty_pool.lock);
            // 唤醒其他 EMLINK 等待者
            umq_ub_jetty_fire_avail_callbacks();
            return node;
        }
        (void)__atomic_add_fetch(&g_jetty_pool.acc_probe_count, 1, __ATOMIC_RELAXED);
        remaining--;
        node = next;
    }

    // 批次内未复活任何 node：仅在整池已无任何健康可分配节点（active_count == 0，
    // 且当前批次 probe 无果）时才判定 all-dead。active_count > 0 说明 probe 持锁期间
    // 有其他线程归还了健康节点入 active_q（IN_USE→IDLE），池中仍有可用节点——此时只算
    // 瞬态 miss、返回 EMLINK 让应用层重试，绝不降级。无需覆盖 recover_q 全量。
    g_jetty_pool.probe_cursor = node;              // 推进游标（NULL 表示走到尾，下轮从头）
    if (g_jetty_pool.active_count == 0) {
        *all_recover_dead = true;
        (void)__atomic_add_fetch(&g_jetty_pool.acc_all_dead_count, 1, __ATOMIC_RELAXED);
    }
    (void)pthread_spin_unlock(&g_jetty_pool.lock);
    return NULL;
}
```

**唤醒机制**：probe 成功复活的 node 直接借出给当前 miss 的调用者。本设计默认**一次 probe
仅复活一个 node 自用**（调用者马上要 post），不做锁内批量复活，保持锁持有时间最短。其余
恢复节点在后续 miss 中由游标推进逐个复活。

### 5.3.1 主动回收：poll 路径归还 node 时批量复活入 active_q

§5.3 的 probe 仅在 EMLINK miss（active_q + TLS cache 均空）时触发，是**被动**回收——必须等
到分配失败才探测 recover_q。这留下一个效率缺口：urma 异步重建可能在池中仍有健康节点期间就
完成，但复活被推迟到下次 miss，期间多个 allocator 可能相继 EMLINK。

**主动回收**：在 `umq_ub_poll_tx` 排空 TX outstanding、归还 jetty node 的流程
（`umq_ub_poll_release_jetty_node` → `umq_ub_jetty_node_free` 成功返回，`ret > 0`）中，顺带
调用 `umq_ub_jetty_pool_revive_recover_q()` 批量探测 recover_q，将所有可用 node 复活并推入
`active_q`（IDLE、`in_global_pool = true`），立即对任意 allocator 可分配。poller 本就在排空
completion，搭车探测让复活发生在分配需求出现之前，提升回收效率。

```c
// umq_ub_poll_release_jetty_node 末尾（ret > 0 表示 node 已归还入池）
if (ret > 0) {
    (void)umq_ub_jetty_pool_revive_recover_q();
}
```

`umq_ub_jetty_pool_revive_recover_q` 与 §5.3 的 miss probe 共享 `probe_cursor`/`recover_q`/
计数器，均持 `pool->lock` 序列化，区别在于：

| 维度 | §5.3 miss probe | §5.3.1 poll-path revive |
|------|----------------|------------------------|
| 触发 | EMLINK miss（active_q+cache 空） | poll 归还 node（`ret > 0`） |
| 复活数量 | 仅首个，直接借出（IN_USE） | 批次内全部，推入 active_q（IDLE） |
| `in_global_pool` | false（借出） | true（入 active_q） |
| `all_recover_dead` | 有（降级判定） | 无（不涉及降级） |
| 唤醒 avail_cb | 复活时 | 复活≥1 时 |

```c
uint32_t umq_ub_jetty_pool_revive_recover_q(void)
{
    if (__atomic_load_n(&g_jetty_pool.recover_count, __ATOMIC_ACQUIRE) == 0) {
        return 0;                       // fast path: 无故障节点，零开销
    }
    uint32_t revived = 0;
    (void)pthread_spin_lock(&g_jetty_pool.lock);
    uint32_t remaining = UMQ_UB_JETTY_PROBE_BATCH;
    urpc_list_t *head = &g_jetty_pool.recover_q;
    jetty_pool_node_t *node = g_jetty_pool.probe_cursor;
    if (node == NULL || !node->is_jetty_recovering) {      // 游标有效性守卫（同 §5.3）
        node = urpc_list_is_empty(head) ? NULL :
               CONTAINER_OF_FIELD(head->next, jetty_pool_node_t, node);
    }
    while (node != NULL && remaining > 0) {
        urpc_list_t *next_field = (node->node.next == head) ? NULL : node->node.next;
        jetty_pool_node_t *next = (next_field != NULL) ?
            CONTAINER_OF_FIELD(next_field, jetty_pool_node_t, node) : NULL;
        // 可用性判定抽取为 node_jettys_available（IO + FC，见 §5.1 per-jetty 查询）
        if (node_jettys_available(node)) {
            detach_from_recover_q(&g_jetty_pool, node);    // 摘链 + 推进游标（同 §5.3）
            node->is_jetty_recovering = false;
            g_jetty_pool.acc_revive_count++;
            node->borrow_limit = g_jetty_pool.baseline.tx_depth;
            node->in_global_pool = true;
            __atomic_store_n(&node->state, JETTY_POOL_NODE_IDLE, __ATOMIC_RELEASE);
            urpc_list_push_back(&g_jetty_pool.active_q, &node->node);
            g_jetty_pool.active_count++;
            revived++;
        } else {
            (void)__atomic_add_fetch(&g_jetty_pool.acc_probe_count, 1, __ATOMIC_RELAXED);
        }
        remaining--;
        node = next;
    }
    g_jetty_pool.probe_cursor = node;
    (void)pthread_spin_unlock(&g_jetty_pool.lock);
    if (revived > 0) {
        umq_ub_jetty_fire_avail_callbacks();   // 唤醒 EMLINK 等待者
    }
    return revived;
}
```

> **触发频率与锁竞争**：`ret > 0` 仅在 node 归还入池（`tx_outstanding == 0` 且 `ref_cnt == 0`，
> 即 logic UMQ 彻底排空借用）时为真，非每个 CQE 触发，频率与"UMQ 完成一次完整借用-归还周期"
> 同阶。fast path（`recover_count == 0`）无锁直接返回——仅在确有故障节点待探测时才持锁，与
> §5.3 miss probe 共享同一把 `pool->lock`，无嵌套。`bondp_jetty_is_available` 为无锁纯内存读
> （~50ns/次），批次 8 次约 0.4μs，锁持有时间与 miss probe 同量级（R3 分析沿用）。
>
> **与 miss probe 的协作**：两条路径共享游标与 recover_q，谁先持锁谁先推进。poll-path revive
> 将 node 推入 active_q 后，`active_count > 0`，后续 miss probe 的 `all_recover_dead` 判定自然
> 为 false（池中已有健康节点），不会误降级。即主动回收降低了 miss 概率，miss probe 退化为
> "active_q 真空时"的兜底。
>
> **抽取 `node_jettys_available` helper**：IO+FC 可用性判定（§5.1 per-jetty 查询）原在 miss
> probe 内联，现抽取为 `static ALWAYS_INLINE bool node_jettys_available(const jetty_pool_node_t *)`，
> miss probe 与 poll-path revive 共用，消除重复。

### 5.4 全故障降级（all-recover-dead → `UMQ_ERR_ENOSR`）

**recover_q 不设 probe 上限**：recover_q 中持续不可用的 node **不转 `is_jetty_err`/`relay_q`**，
保留在 recover_q 等待 urma 异步重建结果。理由：
1. urma bond 重建可能耗时较长（毫秒~秒级），单 node 探测失败 N 次不代表重建最终失败，
   设上限会过早放弃仍有恢复可能的 node；
2. node 进入 relay_q 后只能等 `RebuildTp` 拆除重建，丢弃 urma 重建成果；
3. 整池损坏的判定不应由单个 node 的失败次数决定，而应由"`active_count == 0` 且批次探测无
   可用"统一判定——池中仍有健康节点（被他线程借出）时不降级。

**全故障判定**（核心语义）：当 EMLINK miss 触发 probe，**仅当 `active_count == 0` 且 probe
遍历一个批次（≤`UMQ_UB_JETTY_PROBE_BATCH` 个 node）后未复活任何 node**，才判定"整池损坏"。
即"整池所有 jetty 都在 recover_q 且批次探测全部不可用"。**关键守卫**：`active_count > 0`
（probe 持锁期间有其他线程归还健康节点入 active_q）时即使 probe 批次无果，也**绝不降级**——
池中仍有健康可分配节点，仅返回 `EMLINK` 瞬态重试，等待健康节点归还后由 avail_cb/eventfd
唤醒。降级守卫的 TOCTOU 安全性论证见 7.5.1。
- `umq_ub_jetty_pool_probe_recover_q` 在 `active_count == 0` 守卫下置 `all_recover_dead = true`；
- `umq_ub_jetty_node_alloc` 据此设 `errno = UMQ_ERR_ENOSR`（而非 `UMQ_ERR_EMLINK`）；
- `UMQ_ERR_ENOSR` = `ENOSR`（"Out of streams resources"），语义为"流资源耗尽、整池损坏"，
  经 `UmqErrnoConverter` 映射为 `ENOSR` 透传至应用层（映射已存在于
  `umq_errno_converter.h:160`，无需新增映射）。

**"批次无果即降级"的设计权衡**：此策略的完整判定是"`active_count == 0` 且批次内无可用"——
两者缺一不可。`active_count == 0` 守卫排除了"池中仍有健康节点（被他线程借出）"的误降级；
"批次内无可用"排除了"recover_q 中已有 node 恢复"的正常恢复场景。仅当两个条件同时成立
（整池所有 jetty 都在 recover_q 且批次探测全部不可用）时才返回 ENOSR：
- 应用层收到 ENOSR 后**可自行决定**是立即降级通信还是重试 umq；
- 若应用层选择重试，下一次 post 的 miss 会再次触发 probe，游标继续推进，覆盖后续 node；
- 若游标走完链表尾（`node == NULL`），下轮从链表头重新开始，形成对 recover_q 的轮询覆盖。

**降级后的恢复路径**：应用层收到 `ENOSR` 后降级通信（不再用 umq）。若后续 urma 重建完成、
recover_q 中 node 恢复可用，下一次 umq 通信尝试（若应用层选择重试）的 probe 会复活 node、
返回成功，errno 不再是 ENOSR。即降级是"按需触发"而非"一次性永久禁用"，由应用层决定降级
策略。

**探测频率自约束**：probe 发生在 EMLINK miss 时（active_q + TLS cache 均空），本身即为
低频事件。游标步进 + `UMQ_UB_JETTY_PROBE_BATCH` 上限已限制单次 miss 的 bondp 调用数。
无需额外时间间隔退避——miss 风暴下每次 probe 只走 batch 个 node，锁持有时间有上界。

### 5.5 与 ubsocket 侧的配合（最小改动）

本设计核心原则：**umq 内部闭环全部新逻辑，ubsocket 仅新增一个致命错误码分支**，不参与
recovering/recover_q/probe 的任何状态管理。

#### ubsocket 侧唯一改动：`UMQ_ERR_ENOSR` / `ENOSR` 分支

`umq_ub_jetty_node_alloc` 整池损坏时返回 `errno = UMQ_ERR_ENOSR`，经
`UmqErrnoConverter::Convert`（`umq_errno_converter.h:160` 已有映射，无需新增）映射为
`ENOSR`。ubsocket 数据面 `UmqDataTxOps::WriteV`（`umq_data_tx_ops.cpp` 的 errno 分支链）
新增一个 `ENOSR` 分支：

```cpp
// umq_data_tx_ops.cpp — errno 分支链中, 紧跟 EMLINK / ENOBUFS 之后新增:
} else if (errno == ENOSR) {
    // 整个 Jetty 池损坏（所有 jetty 故障且 urma 重建未完成），不可恢复
    UMQ_POST_ERR_ADD(POST_ERR_ENOSR); // TX-STAT: 整池损坏致命错误
    UBS_VLOG_ERR("[UMQ_API] umq_post() fatal: entire jetty pool dead (ENOSR). "
                 "Degrade transport required. socket fd: %d\n", sock->raw_socket_);
    errno = EIO;
    return -1;
}
```

- **语义**：`ENOSR` 表示整池损坏，与 `EMLINK`（暂无可用 jetty，可重试）本质区别——
  `EMLINK` 是"等一下就有"，`ENOSR` 是"整个池子坏了，等也没用，需降级通信"。
- **ubsocket 行为**：映射为 `EIO` 返回应用层（与 `ETIMEDOUT`/`EFLOWCTL_FATAL` 等致命
  错误一致的处理模式，见 `umq_data_tx_ops.cpp:224-232`），由应用层决定降级策略。
- **与 RebuildTp 的关系**：单连接 ACK_TIMEOUT 的 RebuildTp 是必要的（数据正确性），
  但 `ENOSR` 表示整池损坏——所有 jetty 都在 recover_q 等 urma 重建且批次探测无可用
  （`active_count == 0`），此时对单个 tp 做 RebuildTp（destroy/CreateOneTp）无意义（新建的
  jetty 仍受同一 bond 设备重建进度制约）。`ENOSR` 分支不触发 RebuildTp，降级由应用层主导。

#### 既有 EMLINK 分支不变

ubsocket 对 `EMLINK` 的处理（`umq_data_tx_ops.cpp:233-244` 的 `SetNotWritableReadyIfUnchanged`
+ `UmqTpWaitQueue::Enqueue`）保持不变——EMLINK 仍表示"暂无可用 jetty，排队等重试"，由
eventfd 唤醒。本设计只在 umq 侧的 probe 复活后通过既有 eventfd 机制唤醒，ubsocket 无感。

#### RebuildTp 对 bond ACK_TIMEOUT 的处理（必要行为，不改）

ACK_TIMEOUT 意味着 RPC 已丢包、数据可能混乱，ubsocket 侧对受影响连接触发 `RebuildTp`
（`umq_tp_tx_epoll_runner_ops.cpp` 错误回调 → `UmqTransportPool::RebuildTp`：modify →
unregister → destroy → CreateOneTp）是**必要的正确行为**——保证数据正确性，本设计不改。

umq 侧的 recover_q 复用机制与 ubsocket 侧的 RebuildTp 拆除是**并行不悖**的两条路径：
- **RebuildTp 保证数据正确性**：受 ACK_TIMEOUT 影响的连接断链重建，消除丢包导致的数据
  混乱风险。
- **recover_q 保证资源最大化复用**：被 RebuildTp 拆除的 jetty 中，urma 已异步重建恢复的
  部分经 `modify_err_and_to_relay`（6.1 节，识别 recovering 节点）后不进 relay_q 终态废弃，
  而是保留在 recover_q 等待 probe 复用；其余故障 jetty 经 RebuildTp 的 destroy/CreateOneTp
  重建为新节点入池。两条路径各司其职，不冲突：RebuildTp 处理"连接数据正确性"，recover_q
  处理"jetty 资源复用率"。

### 5.6 恢复 node 降优先级（归还链表尾）—— 优化项，可延后

> **实现优先级**：本节为性能优化项，非核心机制。核心的 recover_q 复用（5.1-5.4）与
> 全故障降级（5.4）不依赖本节逻辑即可工作。若 `umq_ub_jetty_node_free` TLS cache 溢出
> 归还路径的分标记分支逻辑实现难度大，可**延后到后续迭代**，不影响主功能可用性。

**动机**：出现过 ACK_TIMEOUT 的 node 说明 urma bond 内部做过 pjetty 资源重建。即使
`bondp_jetty_is_available` 返回可用（乐观查询命中或 probe 复活），重建后的 jetty 可能存在：
- 路径切换（ACTIVE_BACKUP 从主端口切到备端口）带来的首包时延抖动；
- urma 内部 cache / credits 冷启动的瞬态开销；
- 重建窗口期残留的 pending flush 未完全排干（若 `bondp_jetty_is_available` 语义不含此
  前置条件，见 R1）。

让此类 node 在首次归还时降到 `active_q` 链表尾，使分配的 `urpc_list_move_n`（批量从
active_q 头部取）优先命中"从未出过故障"的 node，把恢复 node 的潜在瞬态开销排到队尾，
整体平滑性能抖动。

**实现位置**：`umq_ub_jetty_node_free` 在决定将 node 归还到 `active_q` 的两条路径上分支：

1. **TLS cache 溢出批量归还**（`umq_ub_jetty_pool.c:576-604`）：现有 `urpc_listmove_n_front`
   将 cache 节点从 cache_list 头部批量移到 `active_q`（默认 `push_front` 语义）。
   `ever_recovered == true` 的节点应使用 `urpc_list_push_back(&active_q, ...)`，单独追加到
   队尾，不与正常节点混在批量头部归还。
2. **TLS 析构期 `g_tls_dtors_running` 路径**：直接 `free(node)`，无 active_q 归还，无需处理。
3. **`recycle_node_to_recover_q` / `recycle_node_to_relay_q`**：不涉及 active_q，无需处理。

```c
// umq_ub_jetty_node_free 内，TLS cache 溢出归还分支扩展（伪代码）：
if (cache->cached_count > pool->cache_size) {
    (void)pthread_spin_lock(&pool->lock);
    // 正常节点：批量从头部归还（保持 hot 节点优先）
    // ever_recovered 节点：单独追加到尾部（降优先级）
    uint32_t normal_cnt = 0;
    jetty_pool_node_t *iter = NULL;
    URPC_LIST_FOR_EACH(iter, node, &cache->cache_list) {
        if (normal_cnt >= to_mark) {
            break;
        }
        if (!iter->ever_recovered) {
            iter->in_global_pool = true;
            normal_cnt++;
        }
    }
    // 批量移正常节点到 active_q 头部
    uint32_t cnt = urpc_listmove_n_front(&cache->cache_list, &pool->active_q, normal_cnt);
    pool->active_count += cnt;
    cache->cached_count -= cnt;
    // ever_recovered 节点逐个追加到 active_q 尾部
    jetty_pool_node_t *recov = NULL;
    jetty_pool_node_t *recov_next = NULL;
    URPC_LIST_FOR_EACH_SAFE(recov, recov_next, node, &cache->cache_list) {
        if (recov->ever_recovered) {
            urpc_list_remove(&recov->node);
            recov->in_global_pool = true;
            urpc_list_push_back(&pool->active_q, &recov->node);
            pool->active_count++;
            cache->cached_count--;
        }
    }
    (void)pthread_spin_unlock(&pool->lock);
    // eventfd / avail_cb 通知逻辑不变（active_count 增长一致）
}
```

> **实现简化选项**：若 `urpc_list` 提供 `move_n_back`（批量追加到尾部）API，可直接按
> `ever_recovered` 标记分两组批量移动；若无，逐个 `push_back` 即可（recovering 节点占比
> 低，逐个追加的额外开销可忽略）。实现时优先复用现有 list API，避免引入新原语。

**与 alloc 的配合**：`umq_ub_jetty_node_alloc` 第 1 步 `urpc_list_move_n(&pool->active_q,
&cache->cache_list, pool->batch_size)` 从 active_q **头部**批量取节点到 TLS cache，再从
cache 头部 pop 分配。队尾的 `ever_recovered` 节点只在正常节点耗尽后才被取到，天然实现
降优先级。无需改动 alloc 逻辑。

**边界情形**：
- `ever_recovered` 节点在 TLS cache 中时，alloc 从 cache 头部 pop——若 cache 中混有
  ever_recovered 与正常节点（如 cache 尚未溢出、归还时直接 `push_front`），可能先于
  active_q 队尾被取到。**这与降优先级目标略有偏差但可接受**：TLS cache 本身是线程局部
  热缓存，目的是减少锁竞争，混入少量恢复节点不会显著影响整体抖动；严格降优先级需在
  cache 归还时也按标记分头/尾插入，复杂度收益不划算。本设计只在"归还 active_q"这一跨
  线程边界做降优先级，是开销与收益的平衡点。
- `ever_recovered` 是粘性标记，多次故障复用后 node 会持续在队尾。若池中恢复节点占比
  升高，队尾会堆积恢复节点——此时"优先正常节点"退化为"恢复节点延后"，仍优于无差别分配。
  实测若发现队尾堆积影响吞吐，可考虑增加"恢复节点连续 N 次正常 post 后清除标记"的
  乐观恢复机制（作为可选后续优化，不纳入本期）。

### 6.1 `umq_ub_jetty_node_modify_err_and_to_relay`（RebuildTp 路径）

现有逻辑只识别 `in_global_pool`（active_q / free_q / TLS cache 归还后）两种归属。新增
recovering 分支：node 在 `recover_q` 时，`in_global_pool == true`（`recycle_node_to_recover_q`
已置位），现有 `urpc_list_remove(&node->node)` + `recycle_node_to_relay_q` 逻辑天然适用，
只需在移动前清掉 `is_jetty_recovering` 并将 `recover_count--`（在锁内）。即：

```c
(void)pthread_spin_lock(&g_jetty_pool.lock);
if (!node->in_global_pool) { ... unchanged ... }
if (node->is_jetty_recovering) {
    urpc_list_remove(&node->node);
    g_jetty_pool.recover_count--;
    node->is_jetty_recovering = false;
    // 注意：不重置 probe_cursor——若该 node 曾是游标位置，游标已被 probe 推进到 next
}
urpc_list_remove(&node->node);
recycle_node_to_relay_q(&g_jetty_pool, node);
(void)pthread_spin_unlock(&g_jetty_pool.lock);
```

（实现时注意避免 `urpc_list_remove` 双重调用——recovering 分支摘除后应直接 relay，走
统一出口。）

### 6.2 `umq_ub_jetty_node_remove`（destroy_jetty_node 路径）

`node_remove` 的 CAS IDLE→ERR 声明节点，随后 `in_global_pool` 分支只处理 active_q。
recover_q 中的节点 `in_global_pool == true` 但不在 active_q —— `urpc_list_remove` 是按
节点自指针摘除，与所在链表无关，天然兼容；`active_count--` 需要条件化：仅当节点确实
来自 active_q 时才减（实现时以 `recover_q` 成员资格判断或引入 `list_id` 字段，倾向
前者：判断 recover 成员资格本身在锁内，代价 O(1) `is_in_list` 检查）。

#### 6.3 ERR/Recover 状态与 poll/post 的关系

- **poll 不受 recovering 阻塞**：`umq_ub_poll_tx_round_robin` 按 `valid_idx` 遍历
  `node_list`，poll 会继续收割 recovering 节点的在途 CQE（`urma_poll_jfc` 对重建中的
  bond vjetty 安全，且必须 poll 才能让 `tx_outstanding` 归零、`ref_cnt` 排空，node 才能
  被路由/探测/复活）。这与 `is_jetty_err` 的既有语义一致（poll 不被 err 阻塞，注释见
  `modify_err_and_to_relay`）。
- **post 侧不需要新增检查**：recovering 节点不在 active_q / TLS cache，`umq_ub_jetty_node_alloc`
  分配不到它们，天然不会被 post。唯一入口是 probe 复活后借出——借出前已确认
  `bondp_jetty_is_available == true`。
- **SQE flush**：`tx_flush_done` 仅与 `is_jetty_err` 联动。recovering 节点在途 CQE 由
  urma 重建过程产生 flush CQE（urma bond 重建保证，见风险 R2），poll 收割后
  `tx_outstanding` 排空。若 urma 重建失败（probe 恒 false → 超限转 err），转 err 时节点
  在 recover_q（IDLE、无借用），后续 `RebuildTp` 的 `urma_modify_jetty(ERROR)` 触发 flush
  CQE 收尾——与现有 err 路径一致。

## 7. 并发与正确性论证

### 7.1 TOCTOU：probe 复活 vs. 并发 mark_recovering

probe 复活在锁内完成（摘链 + 清标记 + 置 IN_USE）。mark_recovering 的 CAS 只在
`is_jetty_recovering == false` 时成功；probe 持锁摘链后清标记前，并发的
mark_recovering：
- 若在摘链前置位：probe 持锁遍历可见（标记已置位）——此时 probe 查询
  `bondp_jetty_is_available` 返回 true 意味着重建已又完成，摘链复活仍然正确（urma
  再次重建完成，节点可用）。
- 若在摘链后置位（节点已不在 recover_q、标记已被 probe 清除且置 IN_USE）：CAS 成功，
  node 被再次标记 recovering——对应"复活后再次 ACK_TIMEOUT"场景，由下一次 free 路由
  重新进入 recover_q，语义正确（循环恢复）。

### 7.2 TOCTOU：post 的 `is_jetty_err` 预检（既有窗口，本设计不扩大）

`umq_ub_post_tx` 在 `umq_pro_ub.c:504` 读 `is_jetty_err` 后才 post，与并发 mark_err 存在
固有窗口。该窗口由 `umq_ref` 的 ref_cnt 排空语义兜底（`modify_err_and_to_relay` 等待
ref_cnt == 0 才移动节点）。本设计新增的 recovering 标记不参与该窗口：recovering 节点
从不被 alloc 分配（不在 active_q/cache），post 不可能命中；probe 复活是唯一入口且复活
时已确认可用。

### 7.3 ref_cnt / tx_outstanding 排空

node 进入 recover_q 的两条路径：
- **free 路由**（IN_USE → recover_q）：free 前提是 `umq_ub_post_release_jetty_node` /
  `umq_ub_poll_release_jetty_node` 已将 ref_cnt 减到自身持有之外；节点在 recover_q 期间
  `umq_ref == 0` 语义与 relay_q 相同（借用已归还，在途 CQE 已被 poll 收割完，
  tx_outstanding 已归零）。

  > 修正：tx_outstanding 归零不是 free 的前提——free 只在 ref_cnt == 0 时由
  > `umq_ub_poll_release_jetty_node` 对 `tx_outstanding == 0` 复核后触发（`umq_pro_ub.c:1942-1952`）。
  > 即：**先 ref drain，后 tx_outstanding drain，两者都归零才路由进 recover_q/relay_q**。
  > 修正后的时序保证：进入 recover_q 的节点绝无在途 WR，probe 复活即无残留。

- **mark_recovering 直接摘 active_q**（IDLE 节点）：IDLE 节点无借用、无在途 WR，天然
  安全。

### 7.4 TLS cache 交互

recovering 标记可能命中 TLS cache 中的 IDLE 节点（mark 时 in_global_pool == false）。
处理：**只置标记，不摘链**。该节点随后被 alloc 从 cache 取出时，CAS IDLE→IN_USE 前的
检查（5.3 节插入点之前，`umq_ub_jetty_node_alloc` 第 484-497 行现有逻辑）发现
`node->is_jetty_recovering` → 走 recycle 分支：`(lock) recycle_node_to_recover_q (unlock)`
（现有代码此处对 is_jetty_err 走 `recycle_node_to_relay_q`，recovering 走 recover_q，
同构扩展，见 5.3 中"err 分支同构"描述与 7.6）。

### 7.5 计数一致性

`active_count` 是 has_avail/eventfd 阈值通知的依据。recovering 路径的计数对称性：

| 事件 | active_count | recover_count |
|---|---|---|
| mark_recovering 摘 active_q 中节点 | -1 | +1 |
| free 路由 IN_USE→recover_q | +1 补偿 | +1 |
| probe 复活直接借出 | 0（未入 active_q） | -1 |
| probe 复活 push active_q | +1 | -1 |
| 全故障判定 all_recover_dead → ENOSR | 0 | 0（recover_q 不变，仅 acc_all_dead_count++） |
| modify_err_and_to_relay 处理 recovering 节点 | 0 | -1 |

free 路由的 `active_count++` 补偿与 relay_q 路径同理：mark 时不摘链（节点 IN_USE）、
free 时才路由——此时节点从未离开 active_count 统计（alloc 借出时不变动 active_count，
见 `umq_ub_jetty_node_alloc` 注释 "active_q never contains ERR nodes"——active_count
统计的是"链表内节点数"，IN_USE 节点不在链表也不计数，free 路由时 ++ 是为了维持
"recover_q/relay_q 节点曾来自 active_q"的守恒）。**实现时以 `active_count` 守恒律核对：
节点只在 active_q ↔ 借出 ↔ recover_q/relay_q 间迁移，每次迁移两侧计数对称变动。**

> 注：free 路由 relay 分支的 `active_count++`（`umq_ub_jetty_pool.c:544`）在节点从未进
> 过 active_q 减计的场景下会使 active_count 虚高。这是既有行为，本设计不修正，但
> recovering 分支实现时建议 review 此点（理想情形 free 路由不应增补 active_count，除非
> 对应 mark 路径曾减计）。

### 7.5.1 降级守卫的 TOCTOU 安全性（`active_count == 0` 快照）

降级判定 `all_recover_dead` 要求 probe **持锁末尾** `active_count == 0`。两个检查点存在
时序差，分析其安全性：

- **miss 入口**（`umq_ub_jetty_node_alloc`）：`while (pool->active_count > 0)` 退出时
  active_count == 0，此时**未持锁**。这是当前线程"拿不到健康节点"的判定依据，触发 probe。
- **probe 末尾**（`umq_ub_jetty_pool_probe_recover_q`）：持 `pool->lock` 检查
  `active_count == 0`，这是**持锁快照**。

关键性质：**节点入 active_q 必持 `pool->lock`**（free 路由 `recycle_node_to_*_q`、probe
复活 push active_q、TLS cache 溢出归还 `urpc_list_move_n` 均持锁）。因此 probe 持锁末尾的
`active_count` 是一致的快照——持锁期间任何其他线程归还健康节点入 active_q 都会使
active_count > 0，从而 `all_recover_dead` 保持 false，仅返回 EMLINK。

**不会误降级的场景**：线程 A 走到 miss（active_count==0）触发 probe；与此同时线程 B 归还
一个健康节点入 active_q（持锁 ++）。若 B 的归还发生在 A 的 probe 持锁区间内，A 持锁末尾
读到 active_count > 0 → 不降级、返回 EMLINK（正确：池中确有健康节点）。若 B 的归还发生
在 A 的 probe 解锁之后，A 已返回 EMLINK（正确：下次 miss 再探），B 归还的节点通过
`avail_cb` / eventfd 唤醒 A 的 WaitQueue（既有机制）。两种情况均不会误降级。

**会降级的场景**：整池所有 jetty 都在 recover_q（active_q 持续为空、无健康节点被借出或
归还），probe 持锁末尾 active_count == 0 且批次无果 → `all_recover_dead = true` → ENOSR
（正确：整池确已损坏）。

### 7.6 alloc 内 err/recovering 分支的对称扩展

`umq_ub_jetty_node_alloc` 从 TLS cache 取节点后的检查（现有代码 492-504 行）扩展为：

```c
if (expected == JETTY_POOL_NODE_ERR || node->is_jetty_err) {
    ... recycle_node_to_free_q / recycle_node_to_relay_q（现状）...
    continue;
}
if (node->is_jetty_recovering) {
    (void)pthread_spin_lock(&pool->lock);
    recycle_node_to_recover_q(pool, node);
    (void)pthread_spin_unlock(&pool->lock);
    continue;
}
```

（另一个对称点：CAS 成功但 is_jetty_recovering 已置位的分支同构处理——现有代码 498 行
`else if (node->is_jetty_err)` 的 recovering 版本。）

## 8. 备选方案与取舍

| 方案 | 描述 | 优点 | 缺点 | 结论 |
|---|---|---|---|---|
| A. 乐观查询 + recover_q 游标 probe + 全故障 ENOSR 降级 + 恢复降优先级（本设计） | bond ACK_TIMEOUT 先查 `bondp_jetty_is_available`，可用则留 active_q（置 ever_recovered），不可用才进 recover_q；miss 时从游标步进探测复用（每轮 ≤BATCH）；全量遍历无可用返回 `UMQ_ERR_ENOSR` 通知应用层降级；恢复 node 归还时降 active_q 链表尾 | 复用率最大：urma 已完成重建的场景零迁移成本；探测仅在错误 CQE / miss 时发生，正常流量零开销；游标步进避免 recover_q 大时长尾；无 probe 上限保留 urma 重建成果；整池损坏有明确降级出口；恢复 node 降优先级减少抖动；ubsocket 仅 1 个 errno 分支改动；非 bond/旧库自动降级 | 状态机复杂度增加（三链表 + recovering/ever_recovered 标记 + 游标）；错误 CQE 路径增加一次查询（非热路径，可接受）；free 归还路径按标记分支增加少量逻辑 | **采纳** |
| B. 保留在 active_q + post 前逐次 probe | 节点不离池，每次 post 前查 bondp 状态 | 无链表迁移 | 热路径每次 post 增加一次函数调用 + probe 持锁 | 否决：违反"数据面零新增开销"目标 |
| C. mark_err 直通 relay_q（现状 bond 补 mark_err） | bond 也走现有 err 路径 | 改动最小 | 每次故障都终态隔离，丢弃 urma 重建成果，可复用 jetty 被浪费 | 否决：正是本设计要解决的问题（RebuildTp 本身必要，但 jetty 资源不应浪费） |
| D. ubsocket 侧轮询恢复 | ubsocket 定时器探测 | 无 umq 改动 | 与 jetty pool 无接口关联；定时器周期与 miss 事件解耦，恢复延迟高 | 否决 |
| E. avail_cb 主动唤醒 | umq 注册 avail_cb，urma 恢复时回调 | 恢复零延迟 | urma 无此回调机制（`bondp_jetty_is_available` 仅查询语义，无事件注册接口） | 否决：接口能力不支持 |

## 9. 实施步骤

| 步骤 | 文件 | 内容 | 依赖 |
|---|---|---|---|
| 1 | `umq_symbol_private.h/.c` | `bondp_jetty_is_available` typedef + 表项 + 现有 `LOAD_SYMBOL` 加载（配套保证，无需可选加载/NULL 检查） | URMA SDK 头文件更新 |
| 2 | `umq_ub_private.h` | `jetty_pool_node_t` 新增 `is_jetty_recovering`；`jetty_pool_t` 新增 `recover_q` + `recover_count` + `probe_cursor` + `acc_all_dead_count`。（`ever_recovered` 为延后项，可随步骤 3b 一并加入） | — |
| 3a | `umq_ub_jetty_pool.c` | **核心**：`recover_q` 链表 + `recycle_node_to_recover_q` + `mark_recovering` + free/alloc/remove 分支扩展 + 游标步进 probe 函数（`UMQ_UB_JETTY_PROBE_BATCH`）+ all_recover_dead 判定 + 计数 | 1, 2 |
| 3b（延后） | `umq_ub_jetty_pool.c` | **优化项**：`ever_recovered` 字段 + free 归还按标记降优先级（push_back active_q）。若实现难度大可延后到后续迭代，不影响核心复用与降级 | 3a |
| 4 | `umq_ub_jetty_pool.h` | 接口声明 + stats 字段（含 `acc_all_dead_num`） | 3 |
| 5 | `umq_pro_ub.c` | `umq_ub_process_cr_err_for_jetty_pool` **入参简化**：新增 `jetty_pool_node_t *node` 入参，删除 `tp_handle_idx` / `option`（node 定位上移到调用点，竞态安全依据见 5.1）；bond 分支改造（bond/非 bond 分别乐观查询+mark_recovering / mark_err）；两处调用点（TX poll 传 `polling_node`、FC poll 提取局部 `fc_node`）同步适配。+ `umq_ub_jetty_node_alloc` miss 路径 probe 调用点 + `errno = UMQ_ERR_ENOSR` 出口。**降级判定语义（务必遵守）**：probe 函数从 `probe_cursor` 步进检查 ≤`UMQ_UB_JETTY_PROBE_BATCH`(8) 个 recover_q node，**任一恢复即取出复用、中断批次**；**整批无果时，仅在 `active_count == 0` 守卫下才判定 `all_recover_dead=true`、置 `errno=UMQ_ERR_ENOSR` 返回**——`active_count > 0`（probe 持锁期间有其他线程归还健康节点入 active_q）时**只返回 `UMQ_ERR_EMLINK` 瞬态重试、绝不降级**。不要求覆盖 recover_q 全量、不等 jetty 池循环遍历完。游标停在批次末尾，下次 miss 从此处续探，多轮渐进覆盖全量 | 3 |
| 6 | `umq_ub_impl.c` | stats 字段映射（`umq_ub_transport_pool_stats_get_impl`，含 `acc_all_dead_num`） | 4 |
| 7 | `umq_data_tx_ops.cpp` | **ubsocket 唯一改动**：errno 分支链新增 `ENOSR` → `EIO` 致命降级返回（不触发 RebuildTp） | 5 |
| 8 | 构建验证 | URMA SDK 环境编译（本地 stub 模式不含 umq_ub，需真机/CI） | 1-7 |
| 9 | 文档 | 本文档随实现更新状态 | — |

## 9.1 状态机全景

```
                     alloc() 借出 (从 active_q 头部 / TLS cache 头部)
       ┌──────────────────────────────────────────────────────┐
       │            (CAS IDLE→IN_USE)                         │
       ▼                                                      │
  active_q (头) ──── free ────► TLS cache ──── free ──────────┤
       │  ▲                                                   │
       │  │ 归还: push_front (高优先)                         │
       │  │ (降优先级为延后优化项, 见 5.6)                    │
       │                                                      │
       │ bond ACK_TIMEOUT + bondp_is_available                │
       │   == true  → 留在 active_q (零迁移, 立即可用)         │
       │   == false → mark_recovering                         │
       │ mark_err (非bond) / modify                           │
       ▼                                                      ▼
    relay_q ◄──终态── 摘链/路由                        (IN_USE 借出中)
       ▲                                    mark_err / mark_recovering
       │                                              │
       │ modify (RebuildTp)                           │ free 路由
       │                                              ▼
       │                                  recover_q ◄── mark 摘 active_q
       │                                     ▲    │ (无 probe 上限, 等待 urma 重建)
       │                                     │    │
       │                                     │    ▼ miss 时游标步进 probe (≤BATCH)
       │                                     │    bondp_jetty_is_available?
       │                                     │    ┌────┴────┐
       │                                     │    ▼         ▼
       │                                     │  available  批次内无可用
       │                                     │    │         │
       │                                     │    │    active_count == 0 ?
       │                                     │    │     ┌───┴───┐
       │  probe 复活                          │    │     ▼       ▼
       └─────────────────────────────────────┘────┘     是       否
                                                     │       │
                                          errno = UMQ_ERR_ENOSR  errno = UMQ_ERR_EMLINK
                                          → 应用层降级通信        → 瞬态重试(不降级)
                                            (应用层可重试, 游标继续)
```

## 10. 测试与验收

### 10.1 单元测试（jetty pool 层）

umq_ub 子目录在 stub 模式下不参与构建，UT 需在具备真 URMA SDK 头文件的 CI 环境（或引入
局部 bondp stub 头）进行，测试文件置于 umq_ub 对应 UT 目录：

| 用例 | 验证点 |
|---|---|
| bond_ack_timeout_optistic_available | bond ACK_TIMEOUT 时 bondp mock 返回 true：node 留在 active_q，无池化标记、无链表迁移、无计数变动（recover_count==0, err_count==0） |
| bond_ack_timeout_optistic_unavailable | bond ACK_TIMEOUT 时 bondp mock 返回 false：node 被 mark_recovering，按归属（active_q/IN_USE/TLS cache）路由到 recover_q |
| bond_loc_err_available | bond `URMA_CR_LOC_LEN_ERR` / `URMA_CR_LOC_ACCESS_ERR` 时 bondp mock 返回 true：node 留在 active_q，无标记、无链表迁移（与 ACK_TIMEOUT available 路径同构） |
| bond_loc_len_err_unavailable | bond `URMA_CR_LOC_LEN_ERR` 时 bondp mock 返回 false：node 被 mark_recovering，路由到 recover_q（验证刷新后本地错误也进 bond 复用路径） |
| bond_loc_access_err_unavailable | bond `URMA_CR_LOC_ACCESS_ERR` 时 bondp mock 返回 false：node 被 mark_recovering，路由到 recover_q |
| mark_recovering_IDLE_in_active_q | active_q 中 IDLE 节点 mark 后进入 recover_q，active_count--，recover_count == 1 |
| mark_recovering_IN_USE_via_free | IN_USE 节点 mark 后 free 路由进 recover_q |
| mark_recovering_in_tls_cache | TLS cache 中节点 mark 后，alloc 从 cache 取出时路由进 recover_q |
| probe_recover_q_revive | bondp mock 返回 true：节点复活、borrow_limit 刷新、in_use_count++、acc_revive_count++ |
| probe_batch_no_revive_all_dead | `active_count == 0` 且 bondp mock 对批次内全部 node 返回 false：`all_recover_dead == true`、`acc_all_dead_count++`、alloc 返回 `errno == UMQ_ERR_ENOSR`（无需覆盖全量） |
| probe_batch_no_revive_but_active_not_empty | `active_count > 0`（有健康节点被他线程 IN_USE 借出）且 bondp mock 批次无果：`all_recover_dead == false`、alloc 返回 `errno == UMQ_ERR_EMLINK`（**绝不降级**，瞬态重试） |
| probe_cursor_step | recover_q 有 >BATCH 个节点且 `active_count == 0`：首次 miss 只探测 BATCH 个、游标推进、返回 ENOSR；应用层重试后第二次 miss 从游标继续探测后续 node |
| probe_cursor_revive_on_retry | 游标在中段时后续 node 恢复：应用层重试的 miss probe 从游标继续、复活该 node、返回成功（errno 不再 ENOSR） |
| probe_cursor_wrap | 游标走到链表尾（node==NULL）：下轮 probe 从链表头重新开始，形成轮询覆盖 |
| modify_relay_from_recover_q | RebuildTp 路径：recover_q 中节点被 modify_err_and_to_relay 正确转 relay_q，recover_count-- |
| remove_node_in_recover_q | destroy 路径：recover_q 中节点被 node_remove 正确摘除回收 free_q 语义 |
| stats_new_fields | recovering_num / acc_probe_num / acc_revive_num / acc_all_dead_num 正确累加 |
| non_bond_unchanged | 非 bond `URMA_CR_ACK_TIMEOUT_ERR` 仍走 mark_err → relay_q，recover_q 不受影响；非 bond 下 `URMA_CR_LOC_LEN_ERR` / `URMA_CR_LOC_ACCESS_ERR` 仍 bail out（不隔离、不进 recover_q，既有行为不变） |
| free_deprioritize_ever_recovered **（延后项，随 5.6 实现）** | `ever_recovered == true` 的 node 归还时进入 active_q **链表尾**（而非 push_front）；正常节点仍 push_front |
| free_deprioritize_batch_order **（延后项）** | TLS cache 溢出批量归还：`ever_recovered` 节点 push_back、正常节点批量 move_n_front；active_count 总增量与归还总数一致 |
| alloc_skips_ever_recovered_first **（延后项）** | active_q 含正常 + ever_recovered 节点时，连续 alloc 先取尽正常节点（头部），再取 ever_recovered（尾部） |
| ever_recovered_sticky **（延后项）** | node 多次 free/alloc 后 `ever_recovered` 保持 true，仅 node_remove（memset）后重置 |
| ubsocket_enosr_to_eio | ubsocket `WriteV` 收到 `errno == ENOSR`：映射为 `EIO` 返回 -1、`POST_ERR_ENOSR` 统计递增、不触发 RebuildTp |
| ubsocket_emlink_unchanged | ubsocket 对 `EMLINK` 的既有处理（Enqueue + SetNotWritableReadyIfUnchanged）不变 |

### 10.2 功能与性能验收（真机 bond 环境）

| 项 | 指标 |
|---|---|
| bond ACK_TIMEOUT 后 jetty 复用率 | revive/miss 场景下 acc_revive_num / (acc_revive_num + acc_all_dead_num) ≥ 90%（urma 重建成功率决定上限） |
| EMLINK park 恢复时延 | probe 命中到 WaitQueue 唤醒 ≤ 1 个 poll 周期 + 游标步进覆盖延迟 |
| 正常流量性能 | 无 ACK_TIMEOUT 时 acc_probe_count == 0（miss 时 recover_q 空的快速路径），吞吐/p99 无退化（<1%） |
| 恢复 node 降优先级效果 **（延后项，随 5.6 实现）** | ACK_TIMEOUT 恢复后，后续 alloc 优先命中未故障 node；恢复 node 仅在正常节点耗尽后分配；同批流量 p99 抖动幅度低于"无差别分配"对照（实测对比） |
| 整池损坏降级准确性 | 仅当 `active_count == 0`（整池所有 jetty 都在 recover_q）且 probe 批次无果时返回 ENOSR；`active_count > 0`（仍有健康节点被借出）时只返回 EMLINK 不降级；acc_all_dead_num 与实际整池损坏事件一致；应用层收到 ENOSR 后降级通信 |
| 回归 | 非 bond 模式全量回归通过 |

## 11. 风险与缓解

| # | 风险 | 影响 | 缓解 |
|---|---|---|---|
| R1 | `bondp_jetty_is_available` 语义与假设不符（如对非 bond jetty 返回 true、或包含 pending flush 未排干的可用判定） | 复活后 post 继续失败；乐观查询误判导致故障 node 留在 active_q 继续出错 | probe 复活前增加本地守卫：仅 bond 设备路径调用（mark_recovering 只在 bond 分支置位，天然满足）；真机验证 urma 重建完成后 post 首发成功；若发现可用判定含 flush 残留，复活后在首次 post 失败时立即回退（清 recovering→mark_err）。按 §12 确认，接口仅返回可用与否、直接表示重建结果，urma 内部有异步状态机重试，umq 无需关心重建进度 |
| R2 | urma 重建失败不产生 flush CQE，recover_q 节点的 tx_outstanding 无法归零 | 节点悬在 recover_q 无法进终态 | tx_outstanding != 0 的节点不参与 probe 判定（probe 仅对 tx_outstanding == 0 节点查询）；持续不归零由 RebuildTp 兜底（modify + modify_jetty(ERROR) 触发 urma flush） |
| R3 | probe 持 pool lock 遍历 recover_q 与 mark/free/remove 路径竞争，锁竞争影响 alloc/free 吞吐 | 数据面抖动 | miss 触发 + 游标步进 `UMQ_UB_JETTY_PROBE_BATCH`（8）上限 + 快速路径 recover_count == 0 直接返回；bondp 调用为无锁纯内存读（~50ns/次，见 5.3 分析），8 次仅 ~0.4μs，锁内主要开销为 `urpc_list` 遍历 + CAS 摘链，总锁持有时间在微秒级，可接受 |
| R3' | bondp 调用若内部有锁或阻塞，持 pool lock 调用会放大 | alloc miss 长尾 | 实现时先在锁外调用 bondp、锁内只做摘链/复活（两阶段：先锁外快照链表节点指针，锁内复核成员资格）——若 bondp 确认无锁则可简化为锁内直调 |
| R5 | active_count 计数漂移（recovering 迁移路径多、手工补偿易错） | has_avail 误判 / eventfd 阈值通知失真 | 实现时按 7.5 守恒律逐迁移路径核对；UT 覆盖每条迁移的计数断言 |
| R6 | free 路由进 recover_q 与并发 mark_recovering 双重计数 / 悬挂 | recover_q 状态不一致 | 双检查模式（锁外读 + 锁内复核），与现有 free 的 err 分支 re-check 模式一致 |
| R6' | probe 复活借出后节点再次故障（循环恢复） | 无 | 语义正确（7.1），重新 mark_recovering 进 recover_q 等待，循环恢复 |
| R7 | ubsocket RebuildTp 与 probe 复活竞争同一节点 | 拆除与复活冲突 | modify_err_and_to_relay 持锁处理 recovering 节点（6.1），先到先得，后者幂等 |
| R8 | mermaid 渲染（本文档） | 文档显示 | 全部采用 ASCII 图，未用 mermaid |
| R9 **（延后项，随 5.6）** | `ever_recovered` 队尾堆积：大量节点经历 ACK_TIMEOUT 后恢复，active_q 队尾堆积低优先级节点 | 正常节点耗尽后分配恢复节点，吞吐抖动；极端情况池中多数为恢复节点 | 粘性标记导致队尾累积是设计预期权衡；实测若影响吞吐，后续引入"连续 N 次正常 post 后清除标记"的乐观恢复机制（5.6 边界情形，不纳入本期） |
| R10 **（延后项，随 5.6）** | TLS cache 内混入 ever_recovered 节点，未溢出时 alloc 仍按 cache 头部 pop，可能先于 active_q 队尾取到恢复节点 | 降优先级在 TLS cache 内未严格生效 | 接受：TLS cache 是线程局部热缓存，混入少量恢复节点影响有限；严格降优先级需 cache 内分头/尾插入，复杂度收益不划算（5.6 边界情形已论证） |
| R11 | 游标 probe_cursor 悬挂：游标指向的 node 被 modify_err_and_to_relay 摘除并转 relay_q 后，游标成为悬挂指针 | probe 解引用悬挂指针 → crash | probe 持锁遍历时 next 指针由 `urpc_list_next` 实时计算；若游标 node 已被摘除，`urpc_list_next` 返回链表头或 NULL；实现时验证 urpc_list 对已摘除节点 next 的安全性，或在 modify/remove 路径中若摘除的是 probe_cursor 则同步推进游标到 next |
| R12 | "批次无果即降级"的激进性：recover_q 较大且 `active_count == 0` 时，批次内 node 恰好都未恢复，会提前返回 ENOSR，而 recover_q 后续 node 可能已恢复 | 应用层可能误判整池损坏而降级，实际仅批次内无果 | `active_count == 0` 守卫已排除"池中仍有健康节点"的误降级；仅剩"整池确无健康节点但批次未覆盖到已恢复 node"的误报。应用层收到 ENOSR 后可自行决定立即降级或重试；若重试则游标继续推进，后续 probe 覆盖剩余 node，恢复的 node 仍可复活；BATCH=8 在池规模 100 下需 13 轮覆盖全量，单轮误报概率较高，但应用层重试逐轮推进可纠正；若实测误报频繁影响业务，可调大 BATCH（如 16/32） |
| R13 | 整池降级后恢复延迟：应用层收到 ENOSR 后停止 umq 通信，recover_q 中 node 后续恢复但无 miss 触发 probe | 已恢复的 node 闲置，降级后不复用 | 降级是"按需触发"非"永久禁用"（5.4）：应用层若选择重试 umq 通信，首次 post 的 miss 会触发 probe 复活；或由定时 RebuildTp 兜底重建（ubsocket 既有机制，非本设计新增） |

## 12. 接口语义与范围确认（已定论）

1. **`bondp_jetty_is_available` 语义**：接口仅返回可用与否（`bool`），直接表示 urma 重建
   结果——`true` 即重建完成、jetty 可用；`false` 即仍在重建或重建失败。urma 内部有异步
   状态机在重试，umq 无需关心重建进度细节，仅按返回值决定是否复用 node。因此本设计**无
   probe 上限**：recover_q 中持续返回 false 的 node 不转终态，保留等待，由 urma 内部重试
   驱动最终结果；整池持续不可用由"全故障降级"（5.4 节）统一判定返回 `UMQ_ERR_ENOSR`。
2. **probe 机制**：本设计采用游标步进 + `UMQ_UB_JETTY_PROBE_BATCH` 批量上限（5.3 节），
   无单 node 失败次数上限，无时间间隔退避。游标与 BATCH 已约束单次 miss 的锁持有时间
   与 bondp 调用次数。
3. **urma 事件通知机制**：urma 不提供重建完成的事件通知（无 async event / jfce 事件）。
   本设计完全基于 miss 驱动的拉取式 probe，不依赖任何事件回调机制。备选方案 E（avail_cb
   主动唤醒）因接口能力不支持，已否决。
4. **ubsocket 侧范围**：本方案中 ubsocket 仅需关心 `ENOSR` 的错误处理（5.5 节，errno 分支
   链新增 `ENOSR → EIO` 致命降级返回）。RebuildTp 对 bond ACK_TIMEOUT 的断链拆除是必要
   行为（保证数据正确性），不在此 plan 修改范围内。其他异常（ubsocket 层的故障恢复策略
   等）亦不在此 plan 范围内。

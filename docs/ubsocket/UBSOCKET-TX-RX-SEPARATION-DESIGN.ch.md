# UBSocket RX/TX Poller 分离设计

> **仓库**: `/home/gonglei/blue/ubscomm`
> **状态**: 已实施（E2E 验证通过）
> **修订记录**: 2026-09-13 评审后修订 v1.1 — 修复 4 个阻断级问题（Stop 死锁、pending socket UAF、RX 丢失中断兜底缺失、unified=false 双重 TX 轮询）与 ProcessOneEvent 分支事实不符；补充 rxQueue 临界区/单生产者不变量分析、并发安全验证计划。详见各节标注。
> **复审修订 v1.2**: 2026-09-13 复审 `pending_in_stack_` 幂等保护（77e1c22 新增）后修复数据滞留竞态（B6：drain 期间再次 push 被跳过 → RX 清标志后复查兜底，§4.4.3 step 6.1）；补齐 `UnregisterTxInterrupts`/`RegisterNewTxInterrupt` 方法定义与 §5.4.4/§5.4.5 论证（R5）。
>
> **严苛复审修订 v1.3**: 2026-09-13 严苛评审交叉核对代码现状后，确认方案方向最优（消除唯一真实锁竞争 `RxEnqueueLockFor`），但修复 2 个阻断级遗漏（B7 close 时 pending 无 drain → 泄漏/UAF；B8 READ_DONE 提前发送 → 丢失 ABORT 反悔通道）与 3 个高估/退化（C1 OOO"无关"论断降级、C2 rx_safe_timer 兜底粒度退化 100µs→100ms、C3 stop_fd_ 与现有 `exit_efd_` 重复）；补全 TP_TX 中断复活的 3 个已验证死代码坑（自死锁/不重注册/无失效检查）。定时器方案已实测不够，TP_TX 中断为必要路径。详见各节标注。
>
> **严苛复审修订 v1.4**: 2026-09-13 针对 TP_TX 中断复活链路的第二轮严苛评审，交叉核对 `ubsocket_tx_cqe_poller.cpp` / `umq_transport_pool.cpp` / `umq_tp_tx_epoll_runner_ops.cpp` 真实代码后新增 5 坑（K4-K8，§4.3.5）：K4 EPOLLET + try-lock 跳过 → 该 node 中断**永久丢失**（§4.2.5 改 ack+rearm 兜底）；K5 分离模式漏 `RegisterOrphanSweep` → 孤儿 CQE 无人收割 SQ-full（§4.3.1 恢复注册、§4.2.4 timer 分支补 `SweepOrphanPools`）；K6 `RebuildTp` 为死代码独有行为且 v1.3 锁序文案自相矛盾（改延迟重建 + 去重 + 锁序修正）；K7 `Stop` 清理先于 join 的并发窗口（改 join-first）；K8 中断 fd 所有权未证实（补 close 可能是 double-close，编码前强制 V15 验证）。另修 `RunInThread` 代码块缺 `removed_tx_events_` 轮末释放、`umq_get_cq_event` 失败不 rearm 两处一致性。
>
> **实施后修订 v2.0**: 2026-09-15 E2E 性能诊断后两项重大架构调整：
> 1. **inline delivery**：`DeliverToRxQueue` 在分离模式下不再走 pending list + eventfd 中转，直接调用 `AddQbuf + NotifyReadable`（与 unified 一致）。`FinalizeIo` 中 `READ_DONE/ABORT` 也改为 inline 发送。原因：pending list + eventfd 跨线程信号在 100KB 场景引入 ~9us 额外开销，且 `AddQbuf` 已有 `RxEnqueueLockFor` 锁保护、`NotifyReadable` 跨线程安全，中转无必要。Q3/Q5/Q9/Q10/Q11 决策随之修订。
> 2. **RunUnifiedActiveLoop + bigdata_inflight_count_ 门控**：分离模式 RX runner 使用 `RunUnifiedActiveLoop`（与 unified 相同的 spin 路径），使 bigdata READ CQE 在 spin loop 中被内联捕获，消除 ~50us TX poller 唤醒延迟。新增 `bigdata_inflight_count_` 原子计数器（`DoReadOffer` Inc / `FinalizeIo` Dec），`NotifyPosted` 在 count==0 时跳过 eventfd_write，阻止 small-data 无谓唤醒 TX poller。
> E2E 实测（30s 单连接）：15KB 75us vs Unified 74us (+1%)，1MB 513us vs Unified 521us (-2%，反超)。详见 §9.4 实测数据。
>
> **实施后修订 v2.1**: 2026-09-21 TX poller spin 阶段 + tri-state timer + UBS_TX_TIMER_INTERVAL_US 调优：
> 1. **TX poller spin 阶段**：separated 模式 TX poller `RunInThread` 在 epoll 事件处理后增加有界 spin——`AnyTxInflight()` 时 spin-poll `PollUmqTxByTpIdx`（O(CQE), 无 mutex, 32 轮 + 4 轮空闲退出），捕获 bigdata READ completion 不等中断/timer。此前 SEP 模式 TX poller 纯事件驱动（`epoll_wait`），bigdata READ completion 需等 TX 中断（5-15us）或 FAST timer（100us），导致 100KB 场景 SEP 比 UNIF 高 ~15-40%。spin 阶段补齐此差距。
> 2. **tri-state 自适应 timer**：FAST(100us, 有在途 WR) / MEDIUM(1ms, 活跃但无 WR) / SLOW(100ms, 空闲)，`inflight_wr_count_` 精确跟踪替代 bool `any_inflight_`。
> 3. **UBS_TX_TIMER_INTERVAL_US 默认值**从 20us 调为 100us（20us 在低 QPS 下产生不必要 doorbell 开销，100us 在 spin 阶段补偿下无延迟退化）。
> 4. 新增可配置参数：`UBSOCKET_TX_POLLER_SEP_SPIN_ROUNDS`（默认 32）/ `UBSOCKET_TX_POLLER_SEP_SPIN_IDLE`（默认 4）。
> E2E 实测（1打48, QD=10, 1000 QPS, 60s）：15KB SEP avg=104 vs UNIF 112（SEP 优 7%），100KB SEP avg=244 vs UNIF 240（持平, SEP P99.9 优 18%）。CPU: SEP 3.3% = UNIF 3.2%（spin 不增加可测 CPU 开销）。详见 §9.4 实测数据。

---

## 1. 问题与目标

### 1.1 统一单线程方案的实测缺陷

> **v2.0 注**: 以下缺陷在原始设计中是分离方案的动机。实施后通过 E2E 实测发现，远端 RX 优化 commit（批量入队降锁、sweep 消除固定成本）已部分缓解这些问题。分离方案的最终价值体现在 1MB 大包场景（p99 -12%，Max -23%），小包场景通过 `bigdata_inflight_count_` 门控持平 Unified。

统一方案把 TX CQE 收割并入 RX runner (`RunUnifiedActiveLoop` 内交织 `RxPollQuantum` + `TxSweepOnce`), 意图省一线程降低调度延迟。但实测 (brpc, 大流量) 出现:

1. **TX 全量收割阻塞 RX**: `TxSweepOnce` 的 `ForceDrainTx` (drain-to-empty) 在 TX 繁忙时单轮耗时无界, RX 保序入队被推迟;
2. **事件分发偏置**: `TX_WAKE`/`TX_CQE_TIMER` 高频触发 tx-only 循环, `SHARE_JFR` (RX) 事件在 `DrainReadyEvents` 中排在 TX 事件之后, RX/TX 混合路径被饿;
3. **E2E 时延劣化**: RX CQE 滞留 → 保序入队延迟 → brpc 上层读超时/重试, 整体时延反而差于 TCP。

即便 busy-poll (全轮询) 方案将二者改为逐轮同权轮询, 仍未改变**单线程内串行**的本质 — TX 突发必然挤占 RX 时间片, 无法根治。

### 1.2 目标

- RX 与 TX **物理分离到两个线程**, 各自独占 CPU, 互不阻塞;
- bigdata READ 完成链 (TX 线程产生) 与 RX 数据 (RX 线程产生) 放入**同一保序队列**时, 临界区/锁竞争可控, 保序正确;
- E2E 时延 >= TCP, 满足客户诉求。

### 1.3 现状代码路径

`UBS_TX_UNIFIED_POLL_ENABLED=true`（默认）时，`RunUnifiedActiveLoop` 在 `SHARE_JFR_RX_RUNNER` 线程中交替执行：

```
SHARE_JFR_RX_RUNNER (单线程):
  ├─ share_jfr_fd (RX 中断) → ProcessShareJfrEvent → RunUnifiedActiveLoop
  │   ACTIVE(64轮): RxPollQuantum + TxSweepOnce 交替
  │   BACKOFF(10-200µs) → DEEP_IDLE
  ├─ timer_fd (100µs FAST) → RunUnifiedActiveLoop (TX)
  └─ wake_fd (eventfd) → RunUnifiedActiveLoop (TX)
```

- 100µs FAST 定时器每秒 10,000 次空转 → CPU 开销高
- bigdata READ CQE 的 `FinalizeIo` → `DeliverToRxQueue` → `AddQbuf` 全部在同一线程执行 → 进一步加重负载
---

## 2. 设计决策汇总

本设计通过 12 轮问答确认以下决策：

| # | 决策 | 选择 | 理由 |
|---|------|------|------|
| Q1 | 线程模型 | 复用 `TxCqePoller` 独立线程，`SHARE_JFR_RX_RUNNER` 回归纯 RX | `TxCqePoller` 已有独立线程基础设施；改动最小 |
| Q2 | TX poller 触发 | TX 中断 + 定时器兜底（TX 侧 active 非空 1ms/空闲 100ms；RX 侧 100ms 兜底 timer） | bigdata READ CQE 延迟直接影响 E2E；中断驱动微秒级响应；RX 侧兜底防 POOL 模式 ack→rearm 丢失中断 |
| Q3 | rxQueue 保序 | **v2.0 修订：TX poller 直接 `AddQbuf`（inline delivery）**；不再走 pending list 中转 | `AddQbuf` 已有 `RxEnqueueLockFor` 锁保护生产者侧，`NotifyReadable` 跨线程安全（direct dispatch 或 eventfd fallback）。pending list + eventfd 中转引入 ~9us 跨线程开销且无额外安全性。原 v1.3 设计的"消除锁竞争/回归单生产者"目标被 E2E 实测否定——锁竞争开销远小于跨线程交付开销 |
| Q4 | 通知机制 | **v2.0：pending list 已废弃，`rx_notify_fd_` 保留但不再用于 bigdata 数据交付**；改用 `NotifyReadable` 直接唤醒 brpc | inline delivery 后无需跨线程 bigdata 数据交付；`rx_notify_fd_` 仅用于 `DrainPendingReadBufs` 的历史兼容路径（已无数据流动） |
| Q5 | `NotifyReadable` | **v2.0：由 TX poller 在 `AddQbuf` 后直接调用**（inline delivery） | `NotifyReadable` 设计为跨线程安全（direct dispatch 或 eventfd fallback）；TX poller 调用与 RX runner 调用均通过 `RxEnqueueLockFor` 序列化，无额外风险 |
| Q6 | TX poller 实现 | 保留 Active Set；定时器自适应：active 非空时 1ms（FAST），空闲时 100ms（SLOW）；**v2.0 新增 `bigdata_inflight_count_` 门控：`NotifyPosted` 在 count==0 时跳过 eventfd_write** | 中断驱动为主；sweep（READ 重试/过期 ctx/孤儿池）仍需周期兜底，1ms 快档避免重试路径时延回归。门控阻止 small-data 无谓唤醒 TX poller，消除 15KB 场景 +15% 回归 |
| Q7 | TX 中断 fd 粒度 | per-jetty-node 多 fd (每个 tp_idx 各注册) | `CreateOneTp` 已为每个 tp_idx 创建 fd 存入 `fd_vec`；`RUNNER_EVENT_TYPE_TP_TX` handler 已实现 per-tp_idx 逻辑；`RebuildTp` 已有 `DelEpollEvent(fd_vec[0])` 注销逻辑；per-jetty 精确中断，唤醒后只 poll 该 node CQE |
| Q8 | `DeliverToRxQueue` 拦截 | 运行时标志 `UBS_TX_RX_SEPARATED` | 保留 unified poller 回退能力 |
| Q9 | pending 容器 | **v2.0：已废弃**。原设计 per-socket atomic LIFO 栈 `PendingReadEntry*` 不再用于 bigdata 数据交付 | E2E 实测表明 pending list + eventfd 中转引入 ~9us 额外开销，且 `AddQbuf` 锁保护已足够安全。`PendingReadEntry` 结构、`pending_read_head_`/`pending_in_stack_`/`pending_sockets_` 成员保留但无数据流动（历史兼容） |
| Q10 | RX runner drain | **v2.0：已废弃**。`DrainPendingReadBufs` 保留但不再有 pending 数据可 drain | inline delivery 后 TX poller 直接 `AddQbuf`，无需 RX runner 代入队。`DrainPendingReadBufs` 调用保留为空操作（历史兼容） |
| Q11 | READ_DONE 发送 | **v2.0：改为 inline 发送**（TX poller `FinalizeIo` 中直接 `SendSimpleCtrl`） | inline delivery 后 `AddQbuf` 结果立即可得，无需延迟到 RX runner drain。`delivered` 仍来自 `AddQbuf` 返回值，语义不变。原 v1.3 B8 的"ABORT 反悔通道"需求在 inline 模式下自然满足——`AddQbuf` 失败时立即发 `READ_ABORT` |
| Q12 | `DoReadOffer` | 保留在 RX runner 线程 | READ_OFFER 通过 RX CQE 到达；`umq_post(READ)` 线程安全 |

---

## 3. 整体架构

### 3.1 改后线程模型

> **v2.0 架构变更**：分离模式 RX runner 使用 `RunUnifiedActiveLoop`（spin 路径），bigdata READ CQE 在 spin loop 中被内联捕获。`bigdata_inflight_count_` 门控 `NotifyPosted`，阻止 small-data 无谓唤醒 TX poller。pending list 已废弃，bigdata 数据通过 inline `AddQbuf + NotifyReadable` 直接交付。

```
┌──────────────────────────────────────────────────────────────────┐
│  SHARE_JFR_RX_RUNNER (RX poller 线程)                             │
│  epoll_wait:                                                      │
│  ├─ share_jfr_fd (RX 中断)                                        │
│  │   → RunUnifiedActiveLoop (v2.0: 分离模式也用 spin 路径)         │
│  │     ├─ RxPollQuantum → SiftSocketEvents → AddQbuf (small-data) │
│  │     ├─ TxSweepOnce → umq_poll(TX) → HandleTxCompletion         │
│  │     │   ├─ small-data SEND completion → ProcessTxCqe            │
│  │     │   └─ bigdata READ terminal CQE → FinalizeIo               │
│  │     │       → DeliverToRxQueue: inline AddQbuf + NotifyReadable  │
│  │     │       → SendSimpleCtrl(READ_DONE/ABORT) inline (v2.0)      │
│  │     └─ HandleRxControl → DoReadOffer → umq_post(READ)           │
│  │         → IncBigdataInflight (v2.0 门控)                        │
│  │                                                                │
│  └─ rx_safe_timer (100ms, 丢失 RX 中断兜底)                       │
│      → umq_poll(RX) 有界轮询 (防 ack→rearm 丢中断)                 │
└──────────────────────────────────────────────────────────────────┘

┌──────────────────────────────────────────────────────────────────┐
│  TxCqePoller (TX poller 独立线程)                                  │
│  own_epoll_fd_ epoll_wait:                                        │
│  ├─ tx_interrupt_fd[tp_idx] (per-jetty TX 中断)                   │
│  │   → umq_get_cq_event(tp_idx) → SweepAllSockets → umq_rearm     │
│  │   → HandleTxCompletion:                                        │
│  │     ├─ small-data SEND completion → ProcessTxCqe               │
│  │     └─ bigdata READ terminal CQE → FinalizeIo                  │
│  │         → DeliverToRxQueue: inline AddQbuf + NotifyReadable     │
│  │         → SendSimpleCtrl(READ_DONE/ABORT) inline (v2.0)         │
│  │                                                                │
│  ├─ timer_fd (自适应: active 非空 1ms / 空闲 100ms)                │
│  │   → TxSweepOnce(orphan=true) (READ 重试/过期 ctx/孤儿池, K5)     │
│  └─ stop_fd (eventfd, Stop() 唤醒退出)                             │
│                                                                        │
│  Reaper 线程 (保留):                                                  │
│  → RetireSweep 分批 paced teardown (kRetireBatch=64)               │
│  → 与 TX poller 通过 tx_pool_touch_mutex_ try-lock 串行化           │
└──────────────────────────────────────────────────────────────────┘

用户线程 (brpc worker):
  ├─ ubs_post → TrySenderPost → umq_post(SEND)
  │   → NotifyPosted (v2.0: bigdata_inflight_count_==0 时 skip)
  └─ ubs_poll → GetAndPopQbuf (从 rxQueue 取)

bigdata_inflight_count_ 门控 (v2.0):
  DoReadOffer:  IncBigdataInflight (fetch_add(1))
  FinalizeIo:   DecBigdataInflight (fetch_sub(1), RAII 保证所有退出路径)
  NotifyPosted: count==0 → skip eventfd_write (不唤醒 TX poller)
```

#### 3.1.1 线程模型 Mermaid 图

```mermaid
graph TB
    subgraph RX["SHARE_JFR_RX_RUNNER (RX poller 线程)"]
        RX_INT["share_jfr_fd<br/>(RX 中断)"]
        RX_NOTIFY["rx_notify_fd_<br/>(eventfd, TX poller 唤醒)"]
        RX_SAFE["rx_safe_timer<br/>(100ms, 丢失 RX 中断兜底)"]
        PSJFE["ProcessShareJfrEvent"]
        DPB["DrainPendingReadBufs"]
        POLL_RX["umq_poll RX"]
        SIFT["SiftSocketEvents<br/>-&gt; AddQbuf (small-data)"]
        HRC["HandleRxControl"]
        DRO["DoReadOffer<br/>-&gt; umq_post(READ)"]
        ADDQ_BIG["AddQbuf (bigdata READ)<br/>+ B8 按结果发 READ_DONE/ABORT<br/>+ NotifyReadable"]

        RX_INT --> PSJFE
        PSJFE --> DPB
        PSJFE --> POLL_RX
        POLL_RX --> SIFT
        POLL_RX --> HRC
        HRC --> DRO
        RX_NOTIFY --> DPB
        RX_SAFE --> POLL_RX
        DPB --> ADDQ_BIG
    end

    subgraph TX["TxCqePoller (TX poller 独立线程)"]
        TX_INT0["tx_interrupt_fd tp_idx=0"]
        TX_INT1["tx_interrupt_fd tp_idx=1"]
        TX_INTN["tx_interrupt_fd tp_idx=N-1"]
        TIMER["timer_fd<br/>(自适应 1ms/100ms)"]
        STOP_FD["stop_fd<br/>(退出唤醒)"]
        PTI["ProcessTxInterrupt<br/>(per-tp-idx)"]
        HTC["HandleTxCompletion"]
        STC["small-data: ProcessTxCqe"]
        BDC["bigdata: FinalizeIo"]
        DTRQ["DeliverToRxQueue<br/>-&gt; 构造 PendingReadEntry"]
        PPS["PushPendingSocket<br/>-&gt; pending_sockets_ (取 ref)"]
        NRR["NotifyRxRunner<br/>-&gt; eventfd_write"]
        SWEEP["TxSweepOnce(orphan=true)<br/>含 SweepOrphanPools (K5)"]

        TX_INT0 --> PTI
        TX_INT1 --> PTI
        TX_INTN --> PTI
        TIMER --> SWEEP
        STOP_FD --> STOP["退出循环"]
        PTI --> HTC
        SWEEP --> HTC
        HTC --> STC
        HTC --> BDC
        BDC --> DTRQ
        DTRQ --> PPS
        PPS --> NRR
    end

    subgraph REAPER["Reaper 线程 (保留)"]
        RS["RetireSweep<br/>kRetireBatch=64"]
    end

    subgraph USER["用户线程 (brpc worker)"]
        WV["ubs_post → TrySenderPost → umq_post"]
        RV["ubs_poll → GetAndPopQbuf"]
    end

    NRR -.->|"eventfd_write<br/>跨线程唤醒"| RX_NOTIFY
    DTRQ -.->|"pending buf chain<br/>SPSC LIFO 栈"| DPB
    ADDQ_BIG -.->|"READ_DONE/ABORT<br/>umq_post SEND_IMM 回发送方"| RX_INT

    style RX fill:#e8f5e9,stroke:#2e7d32
    style TX fill:#e3f2fd,stroke:#1565c0
    style REAPER fill:#fff3e0,stroke:#e65100
    style USER fill:#f3e5f5,stroke:#6a1b9a
```

#### 3.1.2 当前 vs 分离后对比 Mermaid 图

```mermaid
graph LR
    subgraph CURRENT["当前: Unified Poller (争抢)"]
        direction TB
        U_THREAD["SHARE_JFR_RX_RUNNER<br/>(单线程)"]
        U_RX["RX: umq_poll RX<br/>-&gt; SiftSocketEvents<br/>-&gt; AddQbuf (锁)"]
        U_TX["TX: TxSweepOnce<br/>-&gt; umq_poll TX<br/>-&gt; HandleTxCompletion"]
        U_BD["bigdata: FinalizeIo<br/>-&gt; DeliverToRxQueue<br/>-&gt; AddQbuf (锁, 与RX争抢)"]
        U_TIMER["timer 100us FAST<br/>10,000 次/s"]

        U_THREAD --> U_RX
        U_THREAD --> U_TX
        U_THREAD --> U_BD
        U_TIMER --> U_THREAD

        U_RX -.->|"互相阻塞"| U_TX
        U_TX -.->|"互相阻塞"| U_RX
    end

    subgraph SEPARATED["改后: RX/TX 分离 (无争抢)"]
        direction TB
        S_RX_THREAD["RX runner 线程"]
        S_TX_THREAD["TX poller 独立线程"]
        S_RX["RX: umq_poll RX<br/>-&gt; AddQbuf (无竞争, 单生产者)"]
        S_TX["TX: umq_poll TX<br/>-&gt; HandleTxCompletion"]
        S_BD["bigdata: FinalizeIo<br/>-&gt; pending + eventfd"]
        S_DRAIN["DrainPendingReadBufs<br/>-&gt; AddQbuf (无竞争, 单生产者)"]
        S_TIMER["timer 自适应<br/>active 非空 1ms / 空闲 100ms"]
        S_INTR["TX 中断<br/>(per-jetty-node)"]
        S_RX_SAFE["rx_safe_timer 100ms<br/>(丢失 RX 中断兜底)"]

        S_RX_THREAD --> S_RX
        S_RX_THREAD --> S_DRAIN
        S_RX_THREAD --> S_RX_SAFE
        S_TX_THREAD --> S_TX
        S_TX_THREAD --> S_BD
        S_TIMER --> S_TX_THREAD
        S_INTR --> S_TX_THREAD

        S_BD -.->|"eventfd 唤醒<br/>pending list 交付"| S_DRAIN
    end

    CURRENT -->|"改造"| SEPARATED

    style CURRENT fill:#ffebee,stroke:#c62828
    style SEPARATED fill:#e8f5e9,stroke:#2e7d32
```

### 3.2 数据流对比

```
当前 (unified poller, 争抢):
  SHARE_JFR_RX_RUNNER:
    RX: umq_poll(RX) → SiftSocketEvents → AddQbuf (锁)
    TX: TxSweepOnce → umq_poll(TX) → HandleTxCompletion
        → FinalizeIo → DeliverToRxQueue → AddQbuf (锁, 与 RX 争抢)
  ↑ RX/TX 在同一线程交替执行, 互相阻塞

改后 (分离, v2.0 inline delivery):
  RX runner (RunUnifiedActiveLoop, spin 路径):
    RxPollQuantum → SiftSocketEvents → AddQbuf (small-data, 锁)
    TxSweepOnce → umq_poll(TX) → HandleTxCompletion
      → FinalizeIo → DeliverToRxQueue: inline AddQbuf + NotifyReadable (v2.0)
      → SendSimpleCtrl(READ_DONE/ABORT) inline (v2.0)
    HandleRxControl → DoReadOffer → umq_post(READ) + IncBigdataInflight
    rx_safe_timer (100ms) → umq_poll(RX) 有界轮询 (丢失 RX 中断兜底)

  TX poller (独立线程):
    TX 中断 / timer → SweepAllSockets → HandleTxCompletion
      → small-data: ProcessTxCqe (回收 SQ slots)
      → bigdata: FinalizeIo → inline AddQbuf + NotifyReadable (v2.0)
    timer (自适应 1ms/100ms) → TxSweepOnce(orphan=true) (READ 重试/过期 ctx/孤儿池, K5)
  ↑ RX runner spin 捕获大部分 TX CQE; TX poller 作为独立兜底
  ↑ bigdata_inflight_count_==0 时 NotifyPosted skip, TX poller 不被 small-data 唤醒
```

---

## 4. 详细设计

### 4.1 新增配置开关

**文件**: `csrc/common/ubsocket_global_setting.h` / `.cpp`

```cpp
// .h
static bool UBS_TX_RX_SEPARATED;  // RX/TX poller 分离开关

// .cpp
bool GlobalSetting::UBS_TX_RX_SEPARATED = true;  // 默认启用

// env: "UBSOCKET_TX_RX_SEPARATED" → bool
```

**语义**:
- `true`（默认）: TX poller 独立线程 + TX 中断 + pending list 交付 bigdata READ 数据
- `false`: 回退当前 unified poller 行为（`RunUnifiedActiveLoop`）

与 `UBS_TX_UNIFIED_POLL_ENABLED` 的关系：
- `UBS_TX_RX_SEPARATED=true` 时 `UBS_TX_UNIFIED_POLL_ENABLED` 被忽略（分离优先）
- `UBS_TX_RX_SEPARATED=false` + `UBS_TX_UNIFIED_POLL_ENABLED=true` → 当前 unified 行为
- `UBS_TX_RX_SEPARATED=false` + `UBS_TX_UNIFIED_POLL_ENABLED=false` → 纯定时器驱动（1ms TP_TX_TIMER + 100ms TxCqePoller）

### 4.2 TxCqePoller 改造

**文件**: `csrc/core/ubsocket_tx_cqe_poller.h` / `.cpp`

#### 4.2.1 分离模式下不再使用 unified poller 相关成员（保留定义）

> **注意**: `UBS_TX_RX_SEPARATED` 是**运行时开关**，同一二进制需保留 unified 回退路径。以下成员/方法**不可删除**（`UBS_TX_RX_SEPARATED=false` 时仍被使用），仅分离模式不再调用。**不得从头文件中物理删除**，否则回退路径编译/运行失败。

```cpp
// 分离模式下不再使用 (保留定义, 回退路径仍用):
std::atomic<bool> sleeping_;       // DEEP_IDLE 状态机, 仅回退路径
std::atomic<bool> any_inflight_;   // inflight 标记, 仅回退路径
int wake_fd_{-1};                  // wake eventfd, 仅回退路径
std::atomic<bool> timer_fast_{true};  // FAST/SLOW 切换, 回退路径保留; 分离模式改用 active-set 自适应 (见 §4.2.4)
void NotifyPosted();               // 仅回退路径
void NotifyInflight();             // 仅回退路径
void SetSleeping(bool, std::memory_order);
bool IsSleeping() const;
bool AnyTxInflight() const;
void MaybeSwitchToFast();
void MaybeSwitchToSlow();
void RunUnifiedActiveLoop();       // 仅回退路径
```

**调用点守卫**（新增/修改，分离模式跳过）：
- `umq_data_tx_ops.cpp` L180-182 / L307-308: `NotifyInflight`/`NotifyPosted` → 条件改为 `UBS_TX_UNIFIED_POLL_ENABLED && !UBS_TX_RX_SEPARATED`
- `umq_share_jfr_epoll_runner_ops.cpp` L45 / L467 / L561: `SetSleeping` → 条件加 `&& !UBS_TX_RX_SEPARATED`
- `ubsocket_bigdata.cpp` `umq_post(READ)` 各调用点（L1809 / L1993 / L2051 / L2715）: `NotifyInflight` → 同上守卫

#### 4.2.2 新增成员

```cpp
// 新增:
// per-jetty-node TX 中断 fd 映射: tp_idx → {fd, main_umq, TxEpollEvent*}
struct TxInterruptEntry {
    int fd{-1};
    uint64_t main_umq{0};
    uint32_t tp_idx{0};
    UmqTpTxEpollRunnerOps::TxEpollEvent *ev{nullptr};  // 生命周期: Stop/Unregister 统一释放
};
std::vector<TxInterruptEntry> tx_interrupt_fds_;  // 每个 jetty node 一个

int rx_notify_fd_{-1};             // 通知 RX runner 的 eventfd
int rx_safe_timer_fd_{-1};         // RX 侧 100ms 兜底 timer (丢失 RX 中断安全链, B3), 注册到 SHARE_JFR_RX_RUNNER
int own_epoll_fd_{-1};             // TX poller 自己的 epoll (不再借用 SHARE_JFR_RX_RUNNER)
std::thread poll_thread_;          // 独立 poll 线程

// stop eventfd: 注册到 own_epoll_fd_, 用于 Stop() 唤醒 epoll_wait 退出 (否则 join 死锁)
// C3: 注意与现有 EpollRunner 的 exit_efd_ + RUNNER_EVENT_TYPE_STOP=10 重复
//     (ubsocket_event_epoll.cpp:287-305/348-373)。本设计自建 stop_fd_ 而非复用
//     EpollRunner, 原因: TxCqePoller 不继承 EpollRunner (它是独立 std::thread 模型,
//     且 EpollRunner::Start 一次性语义 once_done_ 不支持重启)。若后续 TxCqePoller
//     改为继承 EpollRunner, 应删除本 stop_fd_ 直接复用 exit_efd_。
int stop_fd_{-1};

// timer 事件对象 (生命周期由 TxCqePoller 持有, 与 tx_interrupt_fds_ 同理)
UmqTpTxEpollRunnerOps::TxEpollEvent *timer_ev_{nullptr};

// stop 事件对象 (生命周期由 TxCqePoller 持有, Stop() 统一释放)
UmqTpTxEpollRunnerOps::TxEpollEvent *stop_ev_{nullptr};

// 延迟释放队列: UnregisterTxInterruptFd 标记的事件, RunInThread 每轮末尾批量 delete (H3)
std::vector<UmqTpTxEpollRunnerOps::TxEpollEvent*> removed_tx_events_;

// v2.1 新增: TX poller spin 阶段参数 (见 §4.2.4 RunInThread spin 代码块)
// Env: UBSOCKET_TX_POLLER_SEP_SPIN_ROUNDS (default 32) / UBSOCKET_TX_POLLER_SEP_SPIN_IDLE (default 4)
// 在 GlobalSetting 中定义, RunInThread 中读取
```

**新增辅助方法**（分离模式）：
- `void SetTimerPeriod(int ms)` — 重设 `timer_fd_` 周期（active 非空 1ms / 空闲 100ms，§4.2.4）
- `bool ActiveSetEmpty() const` — 判断 active set 是否为空（定时器自适应依据）
- `Result RegisterTxInterruptFd(int fd, struct epoll_event &ev, TxEpollEvent *ev_obj, uint64_t main_umqh, uint32_t tp_idx)` — 登记到 `tx_interrupt_fds_` 并 `epoll_ctl(ADD)`
- `void UnregisterTxInterruptFd(int fd)` — `epoll_ctl(DEL)` + 标记 INVALID + 入 `removed_tx_events_`（可重入，H3）
- `void UnregisterTxInterrupts(uint64_t main_umqh)` — 按 UMQ handle 精确批量注销（`Clean` 调用，幂等；内部逐条复用 `UnregisterTxInterruptFd`，不影响其他 UMQ 设备的 TX 中断）
- `Result RegisterNewTxInterrupt(uint64_t main_umqh)` — 仅注册新建 tp_idx（`RebuildTp` 调用；通过检查 fd 是否已在 `tx_interrupt_fds_` 判断跳过已注册项，避免 `epoll_ctl(ADD)` 对已注册 fd 返回 `EEXIST` 及 `TxEpollEvent` 泄漏）
- `void UnregisterAllTxInterrupts()` — 全部注销（`Stop` 兜底路径调用，幂等）

#### 4.2.3 Start 改造

```cpp
int TxCqePoller::Start()
{
    // ... 前置检查不变 ...

    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        return StartSeparated();
    } else {
        return StartUnified();  // 原有逻辑, 保留
    }
}

int TxCqePoller::StartSeparated()
{
    // 0. 幂等: WarmUp 可能先调 Start() 以确保 own_epoll_fd_ 已存在
    //    (实际代码中 Start() 原本在首个 socket 创建时调用, 分离模式下
    //     RegisterAllTxInterrupts 需要 own_epoll_fd_ 先行就绪, 见 §5.3)
    if (own_epoll_fd_ >= 0) {
        return 0;
    }

    // 1. 创建自己的 epoll
    own_epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);

    // 2. 创建 timer_fd (初始 SLOW 100ms; RunInThread 按 active set 自适应 1ms/100ms)
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct itimerspec interval;
    interval.it_value.tv_nsec = 100'000'000;  // 100ms
    interval.it_interval.tv_nsec = 100'000'000;
    timerfd_settime(timer_fd_, 0, &interval, nullptr);
    // 注册到 own_epoll_fd_; 事件用 TxEpollEvent 编码 (与中断事件解码一致, 见 §4.2.4)
    timer_ev_ = new (std::nothrow) UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_TP_TX_TIMER, /*umq_handle=*/0, /*tp_idx=*/0, timer_fd_};
    struct epoll_event timer_ev = {.events = EPOLLIN, .data = {.u64 = reinterpret_cast<uintptr_t>(timer_ev_)}};
    epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &timer_ev);

    // 2.1 创建 stop_fd (eventfd, Stop() 写 1 唤醒 epoll_wait 退出)
    stop_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    // 注: TxEpollEvent 为 POD, 4 个字段按 type 分支解释; 此处复用 timer_fd 字段存放 stop_fd
    stop_ev_ = new (std::nothrow) UmqTpTxEpollRunnerOps::TxEpollEvent{
        RUNNER_EVENT_TYPE_STOP, /*umq_handle=*/0, /*tp_idx=*/0, stop_fd_};
    struct epoll_event stop_ev_reg = {.events = EPOLLIN, .data = {.u64 = reinterpret_cast<uintptr_t>(stop_ev_)}};
    epoll_ctl(own_epoll_fd_, EPOLL_CTL_ADD, stop_fd_, &stop_ev_reg);

    // 3. 创建 rx_notify_fd_ (eventfd, 通知 RX runner)
    rx_notify_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    // 注册到 SHARE_JFR_RX_RUNNER 的 epoll (不是 own_epoll_fd_)
    RunnerEventData notify_data{};
    notify_data.event_data.type = RUNNER_EVENT_TYPE_RX_NOTIFY;
    notify_data.event_data.data = static_cast<uint64_t>(rx_notify_fd_);
    struct epoll_event notify_ev = {.events = EPOLLIN, .data = {.u64 = notify_data.u64}};
    auto &rx_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);
    rx_runner.AddEpollEvent(rx_notify_fd_, &notify_ev, nullptr);

    // 3.1 创建 rx_safe_timer (100ms, 丢失 RX 中断兜底, B3) → 注册到 SHARE_JFR_RX_RUNNER
    //     (事件编码 RUNNER_EVENT_TYPE_RX_SAFE_TIMER, data 存 timerfd)
    rx_safe_timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct itimerspec rx_interval = { .it_value = {.tv_nsec = 100'000'000},
                                      .it_interval = {.tv_nsec = 100'000'000} };
    timerfd_settime(rx_safe_timer_fd_, 0, &rx_interval, nullptr);
    RunnerEventData rx_timer_data{};
    rx_timer_data.event_data.type = RUNNER_EVENT_TYPE_RX_SAFE_TIMER;
    rx_timer_data.event_data.data = static_cast<uint64_t>(rx_safe_timer_fd_);
    struct epoll_event rx_timer_ev = {.events = EPOLLIN, .data = {.u64 = rx_timer_data.u64}};
    rx_runner.AddEpollEvent(rx_safe_timer_fd_, &rx_timer_ev, nullptr);

    // 4. TX interrupt fd 由 UmqTransportPool::WarmUp 后续注册
    // (RegisterAllTxInterrupts 遍历 umq_tp_pool, 每个 tp_idx 注册到 own_epoll_fd_)

    // 5. 启动独立线程
    poll_thread_ = std::thread([this]() { RunInThread(); });

    // 6. 启动 Reaper (保留)
    StartReaper();

    return 0;
}
```

#### 4.2.4 RunInThread 改造

```cpp
void TxCqePoller::RunInThread() noexcept
{
    pthread_setname_np(pthread_self(), "ubs_tx_poller");
    SplitTrace::SuppressTrace() = true;

    while (!stopped_) {
        struct epoll_event events[32];
        int nfds = epoll_wait(own_epoll_fd_, events, 32, -1);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;  // EBADF 等: epoll 已被 Stop 关闭 (退出路径)
        }

        for (int i = 0; i < nfds; ++i) {
            // TX 中断事件用 TxEpollEvent* 编码 (与 UmqTpTxEpollRunnerOps 一致)
            auto *tx_evt = reinterpret_cast<TxEpollEvent*>(
                static_cast<uintptr_t>(events[i].data.u64));

            if (tx_evt->type == RUNNER_EVENT_TYPE_TP_TX) {
                // per-jetty TX 中断: 确认 → poll 该 node CQE → rearm
                ProcessTxInterrupt(tx_evt->umq_handle, tx_evt->tp_idx);
            } else if (tx_evt->type == RUNNER_EVENT_TYPE_TP_TX_TIMER) {
                // 定时器兜底: sweep active set + orphan pools + 按 active 是否非空自适应周期
                uint64_t expirations;
                read(tx_evt->timer_fd, &expirations, sizeof(expirations));
                // K5: 必须是 TxSweepOnce(sweep_orphan=true, quick_poll=false) 等价物 ——
                //     SweepActiveSet 骨架不含孤儿池收割 (ubsocket_tx_cqe_poller.cpp:716-797),
                //     孤儿 CQE (retire 时残留) 只能由 SweepOrphanPools 沿 orphan_main_umqs_
                //     收割, 缺失即 SQ-full(status:12)/jetty 泄漏 (故障模式见
                //     umq_share_jfr_epoll_runner_ops.cpp:488-496 注释)
                TxSweepOnce(/*sweep_orphan=*/true, /*quick_poll=*/false);
                if (TxCqePoller::Instance().ActiveSetEmpty()) {
                    SetTimerPeriod(100 /*ms*/);  // 空闲: 10 次/s
                } else {
                    SetTimerPeriod(1 /*ms*/);    // active: 1ms 快档, 保 READ 重试时延
                }
            } else if (tx_evt->type == RUNNER_EVENT_TYPE_STOP) {
                // Stop() 唤醒: 退出循环 (Stop 负责回收 fd/事件对象)
                uint64_t val = 0;
                read(tx_evt->timer_fd, &val, sizeof(val));
                break;
            }
        }

        // H3: 轮末批量释放本轮注销的 TxEpollEvent (UnregisterTxInterruptFd 标记
        //     INVALID 后放入 removed_tx_events_; v1.3 代码块遗漏此段, v1.4 补上)
        // v2.1: spin 阶段在释放前执行, spin 中可能标记新的 removed_tx_events_

        // v2.1 新增: Spin-poll TX CQEs while WRs are inflight
        // After processing epoll events, if TX WRs are still on the wire,
        // spin-poll per-jetty TX CQEs to catch bigdata READ completions
        // (~20-30us after post) without waiting for the next interrupt/timer.
        // No mutex: TX poller thread is sole owner. PollUmqTxByTpIdx is O(CQE).
        // Bounded: UBS_TX_POLLER_SEP_SPIN_ROUNDS (default 32) + idle exit
        // (UBS_TX_POLLER_SEP_SPIN_IDLE, default 4). Only spins when
        // AnyTxInflight() — zero CPU overhead when idle.
        if (GlobalSetting::UBS_TX_RX_SEPARATED && AnyTxInflight()) {
            const uint32_t spinMaxRounds = GlobalSetting::UBS_TX_POLLER_SEP_SPIN_ROUNDS;
            const uint32_t spinMaxIdle = GlobalSetting::UBS_TX_POLLER_SEP_SPIN_IDLE;
            uint32_t idleRounds = 0;
            for (uint32_t round = 0; round < spinMaxRounds; ++round) {
                bool spinProgress = false;
                for (const auto &entry : tx_interrupt_fds_) {
                    if (entry.fd < 0 || entry.main_umq == UMQ_INVALID_HANDLE) {
                        continue;
                    }
                    if (umq::UmqTxHelper::PollUmqTxByTpIdx(
                            entry.main_umq, entry.tp_idx) > 0) {
                        spinProgress = true;
                    }
                }
                if (spinProgress) {
                    idleRounds = 0;
                } else if (++idleRounds >= spinMaxIdle) {
                    break;
                }
            }
        }

        for (auto *ev : removed_tx_events_) {
            delete ev;
        }
        removed_tx_events_.clear();
    }
}
```

> **事件对象生命周期（H3 修复）**: `UnregisterTxInterruptFd` 可能被 `RebuildTp` 在 `ProcessTxInterrupt` 的错误回调路径上**同一线程**触发（v1.4 起为 step 4 延迟重建，仍同线程）。处理中（或 epoll 返回批次中）的 `TxEpollEvent*` **不可立即 delete**。采用与 `UmqTpTxEpollRunnerOps` 相同的"标记 + 延迟释放"模式：`UnregisterTxInterruptFd` 先 `epoll_ctl(DEL)` + 将事件 `type` 置为 `RUNNER_EVENT_TYPE_INVALID`，并放入 `removed_tx_events_`（`RunInThread` 每轮末尾批量 delete，见上方代码）；`Stop()` 统一释放剩余事件对象。

#### 4.2.5 ProcessTxInterrupt

```cpp
void TxCqePoller::ProcessTxInterrupt(uint64_t main_umq, uint32_t tp_idx)
{
    // K3: 失效句柄检查 —— UnregisterTxInterruptFd 走延迟释放 (H3), epoll 已返回
    //     的在途事件可能携带已置 INVALID 的 umq_handle; 直接 return, 不触碰已销毁资源
    if (main_umq == UMQ_INVALID_HANDLE) {
        return;
    }

    // 0. 与 Reaper 串行化: TX poll 某 jetty node CQE 与 reaper 的
    //    umq_destroy 共用池资源, 用 tx_pool_touch_mutex_ try-lock
    //    (与 TxSweepOnce/SweepActiveSet 一致)
    //    K1: 本函数不持 ops mutex_ —— 错误回调需 RebuildTp (v1.4 改延迟重建, K6),
    //        若持 ops 锁则同线程自死锁 (现 UmqTpTxEpollRunnerOps TP_TX 分支的坑)
    std::unique_lock<std::mutex> pool_lk(tx_pool_touch_mutex_, std::try_to_lock);
    if (!pool_lk.owns_lock()) {
        // K4: EPOLLET 下边沿已被本次 epoll_wait 消费, 直接 return = 该 node 中断
        //     永久丢失 (fd 保持 readable 但不再有新边沿), 静默退化为 1ms 定时器。
        //     必须 ack + rearm 后再跳过: 积压 CQE 由 1ms 定时器兜底收割,
        //     后续新 CQE 产生新边沿, 中断自动恢复。
        //     ack/rearm 只触碰 pool tp 的中断对象 (生命周期由 pool mutex_ 保护,
        //     RebuildTp 在本线程、Clean 在 Stop join 之后), 不触碰 socket umq,
        //     无需 touch 锁。
        umq_interrupt_option_t ack_option = {
            UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX, UMQ_FD_IO, tp_idx
        };
        UmqApi::umq_get_cq_event(main_umq, &ack_option);
        UmqApi::umq_rearm_interrupt(main_umq, false, &ack_option);
        UBS_VLOG_WARN("TX interrupt skipped (pool busy), tp_idx: %u, degrade to timer sweep\n", tp_idx);
        return;
    }

    // 1. 确认中断 (per-tp-idx)
    umq_interrupt_option_t tx_option = {
        UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
        UMQ_IO_TX, UMQ_FD_IO, tp_idx  // per-jetty-node
    };
    auto events_cnt = UmqApi::umq_get_cq_event(main_umq, &tx_option);
    if (events_cnt < 0) {
        // v1.4: 失败也不可不 rearm (否则同 K4, 该 node 中断永久丢失);
        //       best-effort rearm, 仍失败则由 1ms 定时器兜底 + 告警
        UBS_VLOG_ERR("umq_get_cq_event failed for TX interrupt, tp_idx: %u\n", tp_idx);
        UmqApi::umq_rearm_interrupt(main_umq, false, &tx_option);
        return;
    }

    // 2. poll 该 jetty node 的 TX CQE
    // (复用 UmqTpTxEpollRunnerOps::ProcessOneEvent 中 TP_TX 分支的逻辑)
    umq_io_option_t poll_option = {
        UMQ_IO_OPTION_FLAG_DIRECTION | UMQ_IO_OPTION_FLAG_TP_HANDLE_IDX,
        UMQ_IO_TX, tp_idx
    };
    ops_error_code err_code = ops_error_code::OK;
    int poll_cnt = 0;
    // K6: 错误回调不在持锁内 RebuildTp —— 只收集去重, 释放 touch 锁后统一重建 (step 4)
    std::vector<std::pair<uint64_t, uint32_t>> rebuild_list;
    do {
        UmqTxHelper::PollArgs poll_args(main_umq, poll_option, err_code, nullptr);
        poll_cnt = UmqTxHelper::PollUmqTx(poll_args, errorCallback);
        // HandleTxCompletion 在 PollUmqTxInternal 内部被调用:
        //   ├─ small-data SEND completion → ProcessTxCqe
        //   └─ bigdata READ terminal CQE → FinalizeIo → DeliverToRxQueue (暂存 pending)
        // errorCallback (K6): shutdown + State(CLOSE) + 光组网 port cooldown
        //   (与现状 SweepOrphanPools 错误回调一致, ubsocket_tx_cqe_poller.cpp:917-937),
        //   不再同步 RebuildTp, 仅把 (handle, tp_idx) 按 tp_idx 去重 push 进 rebuild_list
    } while (poll_cnt > 0 && err_code == ops_error_code::OK);

    // 3. 重新触发中断 (per-tp-idx)
    int ret = UmqApi::umq_rearm_interrupt(main_umq, false, &tx_option);
    if (ret < 0) {
        UBS_VLOG_ERR("umq_rearm_interrupt failed for TX, tp_idx: %u, ret: %d\n", tp_idx, ret);
    }

    // 4. K6: 释放 touch 锁后再 RebuildTp —— 消除 touch→pool 锁嵌套;
    //    去重保证每轮每 node 最多重建 1 次 (一批错误 CQE 不会触发重建风暴)
    pool_lk.unlock();
    for (auto &[umqh, idx] : rebuild_list) {
        UmqTransportPool::Instance().RebuildTp(umqh, idx);
    }
}
```

> **K6 锁序修正（v1.4）**: v1.3 原文案要求"先池锁后 touch 锁，禁止反向"，但本函数自身路径（持 touch 锁 → 错误回调同步 `RebuildTp` → 拿 `UmqTransportPool::mutex_`）恰好是反向（touch→pool），文案与实现自相矛盾。v1.4 改**延迟重建**：回调只收集去重 `(handle, tp_idx)`，`RebuildTp` 在 step 4 释放 touch 锁后执行——嵌套彻底消除，无锁序问题。注意延迟重建路径仍会调 `UnregisterTxInterruptFd`（§4.3.4），本函数处理中的 `TxEpollEvent*` 不得被立即释放（H3 延迟释放）。
>
> **RebuildTp 行为决策（K6，v1.4 显式化）**: fatal TX CQE 错误时重建 tp 是**仅死代码存在的行为**（全仓唯一调用点 `umq_tp_tx_epoll_runner_ops.cpp:159`；现有 live 路径——orphan sweep 错误回调 `ubsocket_tx_cqe_poller.cpp:917-937` 与 per-socket drain——只做 shutdown+State(CLOSE)+port cooldown，从不重建）。本设计保留重建（坏 node 不自愈则其上链路全死），但需认知这是行为变更：重建期间该 node 在途 WR 全部报错、受影响链路断开重连。验证见 §12 V16。

#### 4.2.6 Stop 改造

```cpp
void TxCqePoller::Stop()
{
    // ... 前置检查不变 ...
    stopped_ = true;

    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        // 1. 先写 stop_fd_ 唤醒 epoll_wait (否则 join 死锁, B1)
        if (stop_fd_ >= 0) {
            eventfd_write(stop_fd_, 1);
        }

        // 2. K7: 立即 join, 再做一切清理 —— 同一 epoll 批次中排在 STOP 事件之前的
        //    TX 事件仍会被处理, TX 线程在 join 返回前是活的。v1.3 顺序 (先清理后 join)
        //    的并发窗口: (a) close(rx_notify_fd_) vs TX 线程 eventfd_write(rx_notify_fd_)
        //    → 写已关闭 fd / fd 号被内核复用后误写他者; (b) 遍历 tx_interrupt_fds_ vs
        //    错误回调路径并发 Register/Unregister → vector 数据竞争;
        //    (c) close(own_epoll_fd_) 靠 EBADF break 并非必需 (stop_fd_ + stopped_ 已够)。
        if (poll_thread_.joinable()) {
            poll_thread_.join();
        }

        // 3. 注销 rx_notify_fd_ / rx_safe_timer_fd_ 从 SHARE_JFR_RX_RUNNER
        auto &rx_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::SHARE_JFR_RX_RUNNER);
        if (rx_notify_fd_ >= 0) {
            rx_runner.DelEpollEvent(rx_notify_fd_);
            LibcApi::close(rx_notify_fd_);
            rx_notify_fd_ = -1;
        }
        if (rx_safe_timer_fd_ >= 0) {
            rx_runner.DelEpollEvent(rx_safe_timer_fd_);
            LibcApi::close(rx_safe_timer_fd_);
            rx_safe_timer_fd_ = -1;
        }

        // 4. 注销 per-jetty tx_interrupt_fd 与 timer_fd/stop_fd 从 own_epoll_fd_ (best-effort)
        if (own_epoll_fd_ >= 0) {
            for (auto &entry : tx_interrupt_fds_) {
                if (entry.fd >= 0) {
                    epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, entry.fd, nullptr);
                    // fd 归 UmqTransportPool 所有, 由 Clean() 统一 close (fd_vec);
                    // K8: 所有权待 V15 验证, 若 destroy 内部已关则 Clean 的 close 需删除
                }
            }
            if (timer_fd_ >= 0) {
                epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, timer_fd_, nullptr);
                LibcApi::close(timer_fd_);
                timer_fd_ = -1;
            }
            if (stop_fd_ >= 0) {
                epoll_ctl(own_epoll_fd_, EPOLL_CTL_DEL, stop_fd_, nullptr);
                LibcApi::close(stop_fd_);
                stop_fd_ = -1;
            }
            LibcApi::close(own_epoll_fd_);
            own_epoll_fd_ = -1;
        }

        // 5. 释放事件对象 (timer_ev_ + stop_ev_ + 各 tx_interrupt ev + removed_tx_events_)
        delete timer_ev_;
        timer_ev_ = nullptr;
        delete stop_ev_;
        stop_ev_ = nullptr;
        for (auto &entry : tx_interrupt_fds_) {
            delete entry.ev;
            entry.ev = nullptr;
        }
        tx_interrupt_fds_.clear();
        for (auto *ev : removed_tx_events_) {
            delete ev;
        }
        removed_tx_events_.clear();

        // 6. B7: seize-and-drain 全局 pending 栈 (进程退出时 RX runner 已停, 栈内残留
        //    buf 链需在此清理, 否则泄漏)。逐一弹出 socket, 释放其 pending 链 + ref。
        //    仿 TxCqePoller::Stop 对 pending_head_ 的收缴模式 (ubsocket_tx_cqe_poller.cpp:245-268)。
        Socket *pending = pending_sockets_.exchange(nullptr, std::memory_order_acquire);
        while (pending != nullptr) {
            Socket *pnext = pending->pending_link_;
            auto *umq = static_cast<UmqSocket *>(pending);
            PendingReadEntry *e = umq->pending_read_head_.exchange(nullptr, std::memory_order_acquire);
            while (e != nullptr) {
                PendingReadEntry *enext = e->next;
                FreeQbufChain(e->chain);   // 进程退出, 不再发 ABORT (对端随进程 teardown)
                delete e;
                e = enext;
            }
            pending->DecreaseRef();        // 与 PushPendingSocket 的 IncreaseRef 配对
            pending = pnext;
        }
    } else {
        // 原有 unified 逻辑 (保留)
    }

    // ... Reaper stop, mutex destroy 等不变 ...
}
```

> **fd 所有权（M2 修复）**: per-jetty TX 中断 fd 由 `UmqTransportPool` 拥有（`fd_vec[0]`），`Stop()` 只做 `epoll_ctl(DEL)` 不 close；实际 close 由 `Clean()` 统一执行（§4.3.3）。这保证两条退出路径都无 fd 泄漏：正常退出（Clean 在 Stop 之后）与 WarmUp 失败路径（Clean 单独调用）。

### 4.3 TX Interrupt fd 注册

**文件**: `csrc/core/umq/umq_transport_pool.h` / `.cpp`

#### 4.3.1 WarmUp 中注册

```cpp
Result UmqTransportPool::WarmUp(uint64_t main_umqh)
{
    // ... 原有逻辑不变 ...
    // B4 修复: 分离模式下 TRANSPORT_POOL_TX_RUNNER 不得启动/注册 1ms TP_TX_TIMER
    // (否则与 TxCqePoller 的 per-tp 中断双重 poll 同一 TX CQ, 竞态 misdispatch)
    const bool unifiedEnabled = GlobalSetting::UBS_TX_UNIFIED_POLL_ENABLED;
    const bool separated = GlobalSetting::UBS_TX_RX_SEPARATED;
    const bool skipRunner = unifiedEnabled || separated;   // 分离模式强制 skip
    if (!skipRunner) {
        EpollRunnerBase &epoll_runner = EpollRunnerFactory::GetInstance(EpollRunnerType::TRANSPORT_POOL_TX_RUNNER);
        uint64_t result = epoll_runner.Start();
        if (result != UBS_OK) { return result; }
    }

    // ... CreatePool 等原有逻辑不变 ...

    if (unifiedEnabled || separated) {
        // K5 (v1.4 修正): 分离模式也必须注册 orphan sweep —— SweepOrphanPools 沿
        // orphan_main_umqs_ 收割 (ubsocket_tx_cqe_poller.cpp:881), 空注册表 = 孤儿
        // CQE (retire 时残留) 无人收割 → SQ-full(status:12)/jetty 泄漏; reaper 的
        // MarkOrphanPending 武装的门永远等不到 poll。该故障模式已有明文记录
        // (umq_share_jfr_epoll_runner_ops.cpp:488-496)。v1.3 "无需注册" 结论有误。
        TxCqePoller::Instance().RegisterOrphanSweep(main_umqh);
    } else {
        // flag=OFF 纯定时器路径: 保留 1ms TP_TX_TIMER
        if (AddTimerEvent(main_umqh) != UBS_OK) { Clean(); return UBS_ERROR; }
    }

    if (separated) {
        // H5 修复: 先确保 TxCqePoller 已启动 (own_epoll_fd_ 就绪), 再注册中断。
        // Start() 幂等; 实际代码中 Start() 原本在首个 socket 创建时调用,
        // 分离模式下 WarmUp 必须先显式调用 (见 §5.3)。
        TxCqePoller::Instance().Start();

        // 注册所有 per-jetty-node TX interrupt fd 到 TxCqePoller 的 epoll
        if (RegisterAllTxInterrupts(main_umqh) != UBS_OK) {
            // H4 修复: 中断注册失败不可回退纯 100ms 定时器 (bigdata READ E2E 会劣化到 ~100ms)。
            // 降级为 1ms 定时器驱动 (近似中断语义), 并告警。
            TxCqePoller::Instance().SetTimerPeriod(1 /*ms*/);
            UBS_VLOG_ERR("TX interrupt registration failed, degraded to 1ms timer-driven TX polling\n");
        }
    }
    // ... 后续不变 ...
}
```

> **FC_TX 归属（M7）**: `RegisterFcTxEvent`（`umq_socket.cpp` L1166）当前注册到 `TRANSPORT_POOL_TX_RUNNER`，分离模式下该 runner 不启动。若部署开启 flow-control（`UMQ_FLOW_CONTROL_ENABLE`），FC_TX 事件需改为注册到 `TxCqePoller.own_epoll_fd_` 并在 `RunInThread` 增加对应分支（`RUNNER_EVENT_TYPE_FC_TX`）。目标部署（RM+POOL bigdata，FC off）暂不受影响，但需在改造时显式确认。

#### 4.3.2 RegisterAllTxInterrupts

遍历 `CreatePool` 已创建的 `umq_tp_pool[main_umqh]`，对每个 tp_idx 的 `fd_vec[0]` 注册到 TxCqePoller 的 `own_epoll_fd_`：

```cpp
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

        // 构造 TxEpollEvent (per-tp-idx, 复用 UmqTpTxEpollRunnerOps::TxEpollEvent)
        auto *tx_epoll_event = new (std::nothrow)
            UmqTpTxEpollRunnerOps::TxEpollEvent{
                RUNNER_EVENT_TYPE_TP_TX, main_umqh, tp_idx, -1};
        if (tx_epoll_event == nullptr) return UBS_ERROR;

        struct epoll_event ev{};
        ev.events = EPOLLIN | EPOLLET;
        ev.data.u64 = reinterpret_cast<uintptr_t>(tx_epoll_event);

        // H3: 事件对象生命周期登记到 TxCqePoller.tx_interrupt_fds_ (Stop/Unregister 统一释放)
        if (TxCqePoller::Instance().RegisterTxInterruptFd(fd, ev, tx_epoll_event,
                                                          main_umqh, tp_idx) != UBS_OK) {
            delete tx_epoll_event;
            return UBS_ERROR;
        }

        // 开启 TX 中断 (per-tp-idx)
        umq_interrupt_option_t tx_option = {
            UMQ_INTERRUPT_FLAG_IO_DIRECTION | UMQ_INTERRUPT_FLAG_TP_HANDLE_IDX,
            UMQ_IO_TX, UMQ_FD_IO, tp_idx
        };
        UmqApi::umq_rearm_interrupt(main_umqh, false, &tx_option);
    }
    return UBS_OK;
}
```

> **失败语义（H4）**: 任一 tp_idx 注册失败即整体返回 `UBS_ERROR`，由 WarmUp 降级为 1ms 定时器驱动（§4.3.1），不再采用 100ms 兜底。

> `TxEpollEvent` 定义在 `umq_tp_tx_epoll_runner_ops.h` 中。`ProcessTxInterrupt` 直接从 `TxEpollEvent*` 读取 `umq_handle` 和 `tp_idx`，与 `UmqTpTxEpollRunnerOps::ProcessOneEvent` 的 `TP_TX` 分支编码一致。
>
> **EPOLLET 与跳过路径的交互（K4，v1.4）**: 边沿触发下 epoll_wait 交付即消费边沿；`ProcessTxInterrupt` 若在 try-lock 失败时直接 return（不 ack 不 rearm），该 node 中断**永久丢失**（fd 保持 readable 但无新边沿），静默退化为 1ms 定时器、无告警。§4.2.5 step 0 已改为 ack+rearm 后跳过。选 EPOLLET 而非水平触发的理由：水平触发在锁竞争窗口会立即重触发形成热 spin（reaper `RetireSweep` 每 entry 持 touch 锁执行 `~UmqSocket`→`umq_destroy`，ms 级，`ubsocket_tx_cqe_poller.cpp:532-563`，大规模 close 时窗口持续）；ET+ack+rearm 无 spin，退化有界（1ms 定时器兜底，新 CQE 新边沿自动恢复）。验证见 §12 V14。

#### 4.3.3 Clean 中注销 + 修复 fd 泄漏

当前 `Clean()` 不 close `fd_vec` 中的 fd——**疑似泄漏（K8：推断，未经证实，见本节末）**。分离方案按"fd 归调用方"假设修复：

```cpp
void UmqTransportPool::Clean()
{
    Locker lock(mutex_);
    for (const auto &umq_pair : umq_tp_pool) {
        uint64_t umq_handle = umq_pair.first;
        const auto &tp_map = umq_pair.second;

        if (GlobalSetting::UBS_TX_RX_SEPARATED) {
            // 按 UMQ handle 精确注销 (不影响其他 UMQ 设备的 TX 中断)
            TxCqePoller::Instance().UnregisterTxInterrupts(umq_handle);
        }

        for (const auto &tp_pair : tp_map) {
            uint32_t tp_idx = tp_pair.first;
            // M2 修复: 无论哪种模式都 close fd_vec 中的 fd (修复原代码泄漏)。
            // 分离模式下 Stop() 只做 epoll_ctl(DEL), fd 在此统一 close;
            // WarmUp 失败路径 (Clean 单独调用) 也能正确回收。
            // K8: 以下 close 以 V15 验证结论为前提 —— 若 resource_destroy 内部
            //     已关闭中断 fd, 此 close 为 double-close, 必须删除!
            for (int fd : tp_pair.second) {
                if (fd >= 0) LibcApi::close(fd);
            }
            UmqApi::umq_transport_pool_resource_modify(umq_handle, tp_idx);
            UmqApi::umq_transport_pool_resource_destroy(umq_handle, tp_idx);
        }
    }
    umq_tp_pool.clear();
}
```

> **fd 所有权待验证（K8，v1.4，编码前阻断项）**: "不 close = 泄漏" 是推断而非已证实事实。若 `umq_transport_pool_resource_destroy` 内部已关闭中断 fd，本节补的 close 即 **double-close**——fd 号被内核复用后可能误关他者 fd，破坏力大于泄漏。`dl_umq_api.h` 无法判定语义。编码前必须验证（§12 V15）：destroy 后 `fcntl(fd, F_GETFD)` 返回 EBADF → fd 归 umq（删除本节与 §4.3.4 的 close）；返回有效 → fd 归调用方（保留 close，确认修复泄漏）。`umq_interrupt_fd_get` 的语义（每调用 dup 新 fd 还是返回内部 fd）需一并确认。

#### 4.3.4 RebuildTp 适配

`RebuildTp` 原有 `DelEpollEvent(fd_vec[0])` 注销逻辑改为从 `TxCqePoller.own_epoll_fd_` 注销：

```cpp
Result UmqTransportPool::RebuildTp(uint64_t main_umqh, uint32_t old_tp_idx)
{
    // ... modify + destroy 不变 ...
    const auto &fd_vec = tp_pair->second;
    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        // H3: 延迟释放模式 (epoll_ctl DEL + 标记 INVALID + removed_tx_events_),
        // 可被 ProcessTxInterrupt 错误回调 (同一线程) 重入调用
        TxCqePoller::Instance().UnregisterTxInterruptFd(fd_vec[0]);
    } else {
        EpollRunnerFactory::GetInstance(
            EpollRunnerType::TRANSPORT_POOL_TX_RUNNER).DelEpollEvent(fd_vec[0]);
    }
    for (int fd : fd_vec) {
        if (fd >= 0) LibcApi::close(fd);
    }
    tp_map.erase(tp_pair);
    CreateOneTp(main_umqh);
    if (GlobalSetting::UBS_TX_RX_SEPARATED) {
        // 仅注册新创建的 tp_idx (不重复注册已有的)
        // RegisterAllTxInterrupts 会跳过 tx_interrupt_fds_ 中已存在的 fd
        RegisterNewTxInterrupt(main_umqh);
    }
    return UBS_OK;
}
```

> **防重复注册**: `RegisterNewTxInterrupt` 只注册 `umq_tp_pool` 中尚未在 `tx_interrupt_fds_` 中登记的 tp_idx（通过检查 fd 是否已存在判断），而非遍历全部 tp_idx 执行 `epoll_ctl(ADD)`（对已注册 fd 会返回 `EEXIST` 且 `new TxEpollEvent` 泄漏）。
>
> **调用上下文变更（K6，v1.4）**: `RebuildTp` 现在由 `ProcessTxInterrupt` step 4 在**释放 touch 锁后**调用（不再在错误回调内同步），且每轮按 tp_idx 去重——一批错误 CQE 不触发重建风暴（死代码原实现靠第二次调用 "tp_idx not exist" 早退兜底，`umq_transport_pool.cpp:267-271`）。
>
> **RegisterNewTxInterrupt 失败处理（v1.4）**: 重建后注册失败 = 该 node 无中断、静默退化。失败时必须 WARN 并确保定时器快档兜底（`SetTimerPeriod(1ms)`，对齐 H4 语义），**不可忽略返回值**。fd close 同样受 K8 所有权验证约束。

#### 4.3.5 TP_TX 中断复活的已验证坑（v1.3 第一轮 K1-K3；v1.4 第二轮 K4-K8）

定时器方案已实测不够（bigdata READ CQE 需 µs 级响应），TP_TX 中断为**必要路径**。但当前 TP_TX 中断注册链路是**死代码**（`CreateOneTp` 拿到 per-node fd 只存 `fd_vec`，从不 epoll 注册；`RUNNER_EVENT_TYPE_TP_TX` 仅枚举与分发分支，无创建点）。复活前必须解决以下已验证的坑，否则引入阻断级缺陷：

**第一轮（v1.3，死代码自身遗留坑）**：

| # | 坑 | 现状证据 | 本设计解法 |
|---|----|---------|-----------|
| K1 | **回调持锁自死锁** | `UmqTpTxEpollRunnerOps::ProcessOneEvent` 的 TP_TX 分支**持 ops `mutex_` 执行整个 poll+错误回调**（`umq_tp_tx_epoll_runner_ops.cpp:125` `Locker slock(mutex_)`）；错误回调 → `RebuildTp` → `DelEpollEvent` 又要拿同一把 `mutex_`（`:252`），非递归锁同线程重入即死锁 | 本设计 `ProcessTxInterrupt` **不持 ops mutex_**（错误回调路径只用 `tx_pool_touch_mutex_` try-lock，§4.2.5）；`RebuildTp` 的 `UnregisterTxInterruptFd` 走延迟释放（H3），不在回调内持池锁。~~锁序固定：先池锁后 touch 锁~~（v1.4 K6 修正：`RebuildTp` 延迟到释放 touch 锁后执行，嵌套消除，无锁序问题） |
| K2 | **CreateOneTp 不重注册** | `RebuildTp` 注销旧 fd 后 `CreateOneTp` 只取新 fd 存 `fd_vec`，**不重新 epoll 注册**（`umq_transport_pool.cpp:284`）——注销/重注册不对称，重建后该 node 无中断 | 本设计 `RebuildTp` 在 `CreateOneTp` 后显式调 `RegisterNewTxInterrupt`（§4.3.4），只注册新建 tp_idx，补全对称性 |
| K3 | **TP_TX 分支无失效句柄检查** | 现有失效检查只有 `FC_TX` 分支有（`umq_handle == UMQ_INVALID_HANDLE` 则跳过，`umq_tp_tx_epoll_runner_ops.cpp:175-179`）；**TP_TX / TP_TX_TIMER 分支不检查**——注销后 epoll 已返回的在途事件会用失效句柄继续 poll | 本设计 `ProcessTxInterrupt` 入口检查 `TxEpollEvent.umq_handle == UMQ_INVALID_HANDLE`（延迟释放标记，H3）则直接 return，不触碰已销毁资源 |

> **附加约束（fd_list）**: 现 `RebuildTp` 用 `fd_vec[0]` 硬编码，而 `CreateOneTp` 注释预留"待 urma 支持 fd_list"（一个 node 未来可能多 fd）。本设计注册/注销均遍历 `fd_vec` 全部 fd，不做单 fd 假设（§4.3.2/§4.3.3 已按 `fd_vec` 遍历）。

**第二轮（v1.4，严苛复审交叉核对 TxCqePoller/transport pool 真实代码新增）**：

| # | 坑 | 证据 | 本设计解法 |
|---|----|------|-----------|
| K4 | **EPOLLET + try-lock 跳过 = 该 node 中断永久丢失** | §4.3.2 注册 `EPOLLIN \| EPOLLET`；v1.3 §4.2.5 step 0 try-lock 失败直接 return——ET 下边沿已被 epoll_wait 消费，不 ack 不 rearm 则 fd 保持 readable 但无新边沿，中断**永久丢失**，静默退化为 1ms 定时器（无告警）。竞争窗口真实存在：reaper `RetireSweep` 每 entry 持 touch 锁执行 `~UmqSocket`→`umq_destroy`（ms 级，`ubsocket_tx_cqe_poller.cpp:532-563`），大规模 close 时窗口持续——而此时正是 orphan CQE 最多、最需要中断的时刻 | §4.2.5 step 0 改：try-lock 失败仍 `umq_get_cq_event`(ack) + `umq_rearm_interrupt`(rearm) 后跳过——中断对象属 pool tp（生命周期 pool mutex_ 保护，重建在本线程、Clean 在 Stop join 后），不触碰 socket umq，无需 touch 锁；积压由 1ms 定时器兜底，新 CQE 新边沿自动恢复；WARN 可观测。验证 §12 V14 |
| K5 | **分离模式漏注册 orphan sweep = SQ-full** | v1.3 §4.3.1 分离分支注释"无需 RegisterOrphanSweep"，但 `SweepOrphanPools` 沿 `orphan_main_umqs_` 收割（`ubsocket_tx_cqe_poller.cpp:881`），空注册表 = 永不收割；且 v1.3 §4.2.4 timer 分支只调 `SweepActiveSet`（骨架不含孤儿池，`:716-797`）。reaper `MarkOrphanPending`（`:561`）武装的门永远等不到 poll。该故障模式已有明文记录："during warmup RebuildTp, CQEs on stale jetty nodes are never reclaimed... causing SQ-full (status:12)"（`umq_share_jfr_epoll_runner_ops.cpp:488-496`） | §4.3.1 改回：分离模式照常 `RegisterOrphanSweep`（条件 `unifiedEnabled \|\| separated`）；§4.2.4 timer 分支改 `TxSweepOnce(sweep_orphan=true, quick_poll=false)` 等价物（含 `SweepOrphanPools`，门控空闲零开销）；`Stop` 公共尾部保留 `orphan_main_umqs_.clear()`（`:243`）。验证 §12 V17 |
| K6 | **RebuildTp 是死代码独有行为 + v1.3 锁序文案自相矛盾** | 全仓唯一调用点是死 TP_TX 分支（`umq_tp_tx_epoll_runner_ops.cpp:159`）；live 路径（orphan sweep 错误回调 `ubsocket_tx_cqe_poller.cpp:917-937`、per-socket drain）只 shutdown+close，从不重建。v1.3 §4.2.5 注释与 K1 行自述"先池锁后 touch 锁，禁止反向"，但其自身路径（持 touch → 回调同步 RebuildTp → 拿 pool mutex_）正是反向 | 显式决策保留重建（坏 node 需自愈），改**延迟重建**：回调只收集去重 `(handle,tp_idx)`，释放 touch 锁后统一 `RebuildTp`（§4.2.5 step 4）——嵌套消除；每轮每 node 最多 1 次（防一批错误 CQE 重建风暴，死代码靠 "tp_idx not exist" 早退兜底，`umq_transport_pool.cpp:267-271`）。验证 §12 V16 |
| K7 | **Stop 清理先于 join 的并发窗口** | v1.3 §4.2.8：写 stop_fd 后先做 fd/epoll 清理才 join——同一 epoll 批次排在 STOP 事件前的 TX 事件仍会被处理，TX 线程在清理期间是活的：(a) `close(rx_notify_fd_)` vs TX 线程 `eventfd_write(rx_notify_fd_)`（写已关闭 fd / fd 号复用误写）；(b) 遍历 `tx_interrupt_fds_` vs 错误回调路径并发 Register/Unregister（vector 数据竞争）；(c) `close(own_epoll_fd_)` 依赖 EBADF break 非必需 | §4.2.8 调整：stopped_=true → 写 stop_fd_ → **join** → 再执行全部 fd/epoll 清理与对象释放（事件对象删除本就在 join 后，不变） |
| K8 | **中断 fd 所有权未证实：补 close 可能是 double-close** | §4.3.3"Clean 不 close fd_vec = 泄漏"是推断。若 `umq_transport_pool_resource_destroy` 内部已关闭中断 fd，补 close 即 double-close——fd 号被内核复用后误关他者 fd，破坏力大于泄漏。`dl_umq_api.h` 无法判定语义 | 编码前强制验证（§12 V15）：destroy 后 `fcntl(fd, F_GETFD)` → EBADF 则 fd 归 umq（删除 §4.3.3/§4.3.4 的 close），有效则归调用方（保留 close 修泄漏）。同步确认 `umq_interrupt_fd_get` 每调用 dup 新 fd 还是返回内部 fd |

### 4.4 ShareJFR EpollRunner 改造

**文件**: `csrc/core/umq/umq_share_jfr_epoll_runner_ops.h` / `.cpp`

#### 4.4.1 新增事件类型

```cpp
// ubsocket_event_epoll.h
enum RunnerEventType {
    // ... 现有类型不变 (SHARE_JFR=0 ... STOP=10) ...
    RUNNER_EVENT_TYPE_RX_SAFE_TIMER, // = 11: RX 100ms 兜底 timer (丢失 RX 中断安全链, B3)
    RUNNER_EVENT_TYPE_BUTT,          // = 12 (原 11, 移后)
};
```

> **v2.0 注**: `RUNNER_EVENT_TYPE_RX_NOTIFY` 已删除 (pending list 废弃)。

#### 4.4.2 ProcessOneEvent 新增 RX_SAFE_TIMER 分支

```cpp
ALWAYS_INLINE int UmqShareJfrEpollRunnerOps::ProcessOneEvent(
    const struct epoll_event &event)
{
    RunnerEventData event_data{};
    event_data.u64 = event.data.u64;

    if (event_data.event_data.type == RUNNER_EVENT_TYPE_SHARE_JFR ||
        event_data.event_data.type == RUNNER_EVENT_TYPE_SHARE_JFR_RETRY) {
        if (GlobalSetting::UBS_TX_RX_SEPARATED) {
            // B5 修复: 分离模式回到纯 RX 路径, 不进入 RunUnifiedActiveLoop
            // (原代码 flag=ON 时直接 RunUnifiedActiveLoop, "不变"表述错误)
            return ProcessShareJfrEvent(event, /*main_umq=*/…, /*should_rearm_interrupt=*/…);
        }
        // 回退路径 (unified 或纯定时器): 原有逻辑不变
        //   flag=ON → RunUnifiedActiveLoop + 后置 rearm
        //   flag=OFF → ProcessShareJfrEvent
        // ...
    } else if (event_data.event_data.type == RUNNER_EVENT_TYPE_SUB_UMQ_RX) {
        if (GlobalSetting::UBS_TX_RX_SEPARATED) {
            // B5 修复: 分离模式移除 TxSweepOnce(true, true) —— TX 收割归 TX poller 线程
            // (保留原有 RX 处理: umq_poll(RX) + SiftSocketEvents + AddQbuf)
        } else {
            // 原有逻辑: RX 处理 + (flag=ON 时) TxSweepOnce
        }
    } else if (event_data.event_data.type == RUNNER_EVENT_TYPE_RX_SAFE_TIMER) {
        // B3 修复: 100ms 兜底 timer, 防 POOL 模式 ack→rearm 丢失 RX 中断
        // (替代原 unified 方案 TX-only 循环里的 PollMainUmqRxAll 安全链)
        uint64_t expirations;
        read(static_cast<int>(event_data.event_data.data), &expirations, sizeof(expirations));
        PollMainUmqRxAll();  // 有界 RX 轮询 (us 级预算)
        return 0;
    } else if (event_data.event_data.type == RUNNER_EVENT_TYPE_TX_CQE_TIMER) {
        // UBS_TX_RX_SEPARATED=true 时不应到达此分支
        // (timer_fd 已注册到 TxCqePoller 自己的 epoll)
        // 保留用于 UBS_TX_RX_SEPARATED=false 的回退
        // ... 原有逻辑不变 ...
    } else if (event_data.event_data.type == RUNNER_EVENT_TYPE_TX_WAKE) {
        // 同上, 仅回退路径使用
        // ... 原有逻辑不变 ...
    }
    // ...
}
```

#### 4.4.3 DrainPendingReadBufs

```cpp
void UmqShareJfrEpollRunnerOps::DrainPendingReadBufs()
{
    // 0. 先 load 检查: 避免 RX 热路径恒定 atomic write 开销
    // (bigdata 流量占比低时, 大部分 RX 中断时 pending_sockets_ 为 null)
    // 注意: 快速路径仅当"全局栈为空"时成立; B6 修复后, 任何滞留数据都会
    // 被重新入栈或由 TX 自行入栈, 故 pending_sockets_ 为空 ⇔ 无待消费数据。
    if (TxCqePoller::Instance().pending_sockets_.load(std::memory_order_relaxed) == nullptr) {
        return;
    }

    // 1. 取 pending socket 栈 (一次 exchange 摘走全部)
    Socket *head = TxCqePoller::Instance().pending_sockets_.exchange(nullptr,
                                                                      std::memory_order_acquire);

    while (head != nullptr) {
        Socket *next = head->pending_link_;

        // 2. B7: socket 退出/关闭检查 —— 若 socket 正在 retiring/已 close, 丢弃 pending 链
        //    (发 READ_ABORT 而非入队), 防止 AddQbuf 到已 reset 的 rxQueue (UAF)。
        //    pending 条目持 ref (B2) 保证 head 对象存活 (必为 UmqSocket, static_cast 恒非空),
        //    但 rxQueue 可能已被 UnInitialize reset。
        auto *umq = static_cast<UmqSocket *>(head);
        auto *sockBase = static_cast<SocketBase *>(head);
        const bool closing = umq->IsRetiring() || sockBase->State() == SOCK_STAT_CLOSE;

        // 3. 取该 socket 的 pending entry 栈, reverse LIFO→FIFO (避免 OOO 堆抖动)
        PendingReadEntry *entry = umq->pending_read_head_.exchange(nullptr,
                                                                    std::memory_order_acquire);
        entry = ReversePendingEntries(entry);  // LIFO→FIFO: SN 升序 drain
        while (entry != nullptr) {
            PendingReadEntry *enext = entry->next;
            if (closing) {
                // B7: 丢弃 buf 链 + 发 READ_ABORT (对端 unpin), 不入队
                FreeQbufChain(entry->chain);
                SendSimpleCtrl(head, entry->peer_eid, UBS_READ_ABORT, entry->offer_seq, entry->offer_id);
            } else {
                // 4. drain 单条 entry: AddQbuf + 按结果发 DONE/ABORT (B8) + NotifyReadable
                DeliverPendingChain(head, entry);
            }
            delete entry;  // entry 由 TX 分配, RX drain 后释放 (§4.6)
            entry = enext;
        }

        // 5. 清除 pending_in_stack_ 标志 (允许后续 push)
        head->pending_in_stack_.store(false, std::memory_order_release);

        // 5.1 B6 修复: 清标志后必须复查一次 —— TX poller 可能在"本线程最后一次
        //     exchange (step 3) 之后、store(false) 之前" push 新数据到该 socket;
        //     此时 TX 的 exchange(true) 仍返回 true → 不会自行入栈, 若在此不
        //     消费则数据滞留 (ubs_poll 永久阻塞)。store(false) 之后的新 push 因
        //     exchange 返回 false 会自行入栈 + 通知, 由下一轮 drain 处理。
        entry = umq->pending_read_head_.exchange(nullptr, std::memory_order_acquire);
        entry = ReversePendingEntries(entry);  // LIFO→FIFO
        while (entry != nullptr) {
            PendingReadEntry *enext = entry->next;
            if (closing) {
                FreeQbufChain(entry->chain);
                SendSimpleCtrl(head, entry->peer_eid, UBS_READ_ABORT, entry->offer_seq, entry->offer_id);
            } else {
                DeliverPendingChain(head, entry);
            }
            delete entry;
            entry = enext;
        }

        // 6. 释放 pending 条目持有的 ref (B2, 与 PushPendingSocket 的 IncreaseRef 配对)
        head->DecreaseRef();
        head = next;
    }
}

// LIFO→FIFO 反转: TX push 顺序为 SN 升序 (PollUmqTx do-while 按 CQE 顺序),
// LIFO 栈顶为最大 SN; reverse 后按 SN 升序 AddQbuf, 避免 EnqueueInOrder OOO 堆抖动。
// O(n) 指针交换, n 通常 1-3 (同 socket 同时 pending 的 READ completion 数)。
PendingReadEntry *UmqShareJfrEpollRunnerOps::ReversePendingEntries(PendingReadEntry *head) noexcept
{
    PendingReadEntry *rev = nullptr;
    while (head != nullptr) {
        PendingReadEntry *next = head->next;
        head->next = rev;
        rev = head;
        head = next;
    }
    return rev;
}

// B8: 处理单条 pending entry —— AddQbuf, 按结果发 READ_DONE (成功) 或 READ_ABORT (失败)
void UmqShareJfrEpollRunnerOps::DeliverPendingChain(Socket *sock, PendingReadEntry *entry)
{
    auto *umq = static_cast<UmqSocket *>(sock);
    auto *sockBase = static_cast<SocketBase *>(sock);
    if (umq == nullptr || sockBase == nullptr) {
        FreeQbufChain(entry->chain);
        SendSimpleCtrl(sock, entry->peer_eid, UBS_READ_ABORT, entry->offer_seq, entry->offer_id);
        return;
    }

    // AddQbuf (单生产者, 无竞争; 分离模式下可跳过 RxEnqueueLockFor, 见 §8.3)
    if (umq->AddQbuf(entry->chain) == UBS_OK) {
        // B8: drain 成功才发 READ_DONE (对端 unpin 源 Block)
        SendSimpleCtrl(sock, entry->peer_eid, UBS_READ_DONE, entry->offer_seq, entry->offer_id);
        sockBase->NotifyReadable();
    } else {
        // B8: 入队失败发 READ_ABORT (对端保持 pinned), 释放本端 buf, 按现状置关闭
        UBS_VLOG_ERR("DeliverPendingChain AddQbuf failed, fd: %d\n", sock->raw_socket_);
        FreeQbufChain(entry->chain);
        SendSimpleCtrl(sock, entry->peer_eid, UBS_READ_ABORT, entry->offer_seq, entry->offer_id);
        sockBase->State(SOCK_STAT_CLOSE);
    }
}
```

> **step 5.1 正确性论证**: 幂等保护下, TX 对某 socket 的每次 push 要么 (a) 成功入栈 (`exchange(true)` 返回 `false`), 要么 (b) 跳过入栈 (`exchange(true)` 返回 `true`)。(b) 发生时数据必然已写入 `pending_read_head_`, 且此时 RX 要么还在 drain 该 socket (step 3 的 exchange 已消费) 要么即将进入 step 5.1——两种情况下数据都会在本轮被消费; (a) 发生后 socket 在栈中, 下一轮 drain 消费。因此不存在"数据滞留且无唤醒"的路径。
>
> **B7 closing 检查语义**: `closing` 判定（`IsRetiring()`/`SOCK_STAT_CLOSE`/`umq==nullptr`）保证 socket 退出时 pending 链被**丢弃并发 READ_ABORT**（而非入队到已销毁的 rxQueue）。pending 条目持 ref（B2）仅保证 `head` 对象本身存活可读标志位，**不保证 `rxQueue` 存活**（`UnInitialize` 会 `rxQueue.reset()`）——故必须显式判 closing。这与 `CleanupSocketState` 对 `active_io` 的"置 failed 等错误 CQE"互补：pending 链的 buf 已脱离 ctx（`wr_slots[i].pending=nullptr`），只能靠 drain 侧清理。

#### 4.4.3 删除 RunUnifiedActiveLoop

`RunUnifiedActiveLoop` 及其三状态机（ACTIVE/BACKOFF/DEEP_IDLE）在 `UBS_TX_RX_SEPARATED=true` 时不再调用。代码保留用于 `false` 回退路径。

> **v2.0 注**: 分离模式已恢复使用 `RunUnifiedActiveLoop`（spin 路径内联捕获 bigdata READ CQE），见 §3.1。

### 4.5 DeliverToRxQueue 改造

**文件**: `csrc/core/ubsocket_bigdata.cpp`

> **v2.0**: 分离模式下 `DeliverToRxQueue` 直接调用 `AddQbuf + NotifyReadable`（inline delivery），不再构造 `PendingReadEntry` 或走 pending list 中转。`FinalizeIo` 中 `READ_DONE/ABORT` 也改为 inline 发送。原 v1.3 的 pending list 分叉代码已删除。

---

## 5. 并发与生命周期

### 5.1 线程模型

| 线程 | 职责 | 改动 |
|------|------|------|
| `ubs_sh_jfr_rx` | RX + inline TX sweep (RunUnifiedActiveLoop spin) | 分离模式使用 spin 路径内联捕获 TX CQE |
| `ubs_tx_poller` | 独立 TX CQE 收割 (兜底) + bigdata READ finalize | 独立 epoll; `ProcessTxInterrupt` + `SweepAllSockets`; `bigdata_inflight_count_` 门控 |
| `ubs_reaper` | Socket 退出 | 不变 |
| 用户线程 | ubs_post/ubs_poll | 不变 |

### 5.2 锁与原子操作

| 操作 | 同步机制 | 说明 |
|------|----------|------|
| `AddQbuf` (RX runner + TX poller) | `RxEnqueueLockFor` 分条锁 | v2.0 inline delivery 后两个线程可能并发调用, 锁序列化 |
| `TxSweepOnce` / `SweepAllSockets` | `tx_pool_touch_mutex_` try-lock | RX runner spin 和 TX poller 互斥, 不会同时 sweep |
| `bigdata_inflight_count_` | atomic fetch_add/fetch_sub | DoReadOffer Inc / FinalizeIo Dec (RAII), NotifyPosted count==0 时 skip |
| `AddQbuf` (RX runner) | 无竞争 (单生产者) | 分离模式下 `AddQbuf` 仍取 `RxEnqueueLockFor` 分条锁, 但无竞争者; 可选改造跳过该锁 (见 §8.3) |
| `umq_get_cq_event` / `umq_rearm_interrupt` | `tx_pool_touch_mutex_` try-lock | 与 reaper `umq_destroy`/`RebuildTp` 串行化 (H2)。**例外 (K4)**: try-lock 失败的跳过路径无锁执行 ack+rearm —— 只触碰 pool tp 中断对象 (生命周期 pool mutex_ 保护, 重建在本线程、Clean 在 Stop join 后), 不触碰 socket umq |
| `umq_post` (RX runner + 用户线程) | UMQ 内部锁 | 线程安全 |
| `TxSweepOnce` / `ProcessTxInterrupt` vs Reaper | `tx_pool_touch_mutex_` try-lock | 已有机制 + 中断路径同样纳入 (H2) |
| `timer_fd` 周期自适应 | `SetTimerPeriod` (TX poller 线程内) | active 非空 1ms / 空闲 100ms (M1) |

### 5.3 生命周期

```
UmqBackend::UmqInit (分离模式下)
  └─→ UmqTransportPool::WarmUp(main_umqh)
        ├─→ TxCqePoller::Start() (显式调用, 幂等)   ← 确保 own_epoll_fd_ 就绪
        │     ├─→ timer_fd (初始 100ms, 自适应 1ms/100ms) → own_epoll_fd_
        │     ├─→ stop_fd_ (eventfd) → own_epoll_fd_
        │     ├─→ rx_notify_fd_ (eventfd) → SHARE_JFR_RX_RUNNER epoll
        │     └─→ poll_thread_ 启动
        ├─→ CreatePool(main_umqh)                    ← 创建 N 个 jetty node
        │     └─→ CreateOneTp × N
        │          └─→ umq_interrupt_fd_get(TX, tp_idx) → fd_vec[0]
        ├─→ RegisterAllTxInterrupts(main_umqh)       ← 遍历 umq_tp_pool
        │     └─→ 对每个 tp_idx:
        │          ├─→ 构造 TxEpollEvent{TP_TX, main_umqh, tp_idx}
        │          ├─→ epoll_ctl(ADD, fd, own_epoll_fd_)
        │          └─→ umq_rearm_interrupt(TX, tp_idx)
        └─→ AddTransportEpollEvent(main_umqh)

首 socket 创建: SocketBase::Create → TxCqePoller::Start() (已幂等, no-op)

进程退出 (实际顺序, 与 ubsocket.cpp:274 一致):
  ├─→ TxCqePoller::Stop()               ← 最先执行
  │     ├─→ eventfd_write(stop_fd_) → join poll_thread_  (B1)
  │     ├─→ DelEpollEvent(rx_safe_timer_fd_, SHARE_JFR_RX_RUNNER) + close
  │     ├─→ for each tx_interrupt_fd: epoll_ctl(DEL)  (不 close, fd 归池所有)
  │     ├─→ close(timer_fd_) / close(stop_fd_) / close(own_epoll_fd_)
  │     ├─→ delete 各 TxEpollEvent / removed_tx_events_  (H3)
  │     └─→ StopReaper()
  ├─→ ArraySet ReleaseAll (socket 退出)
  ├─→ 各 EpollRunner Stop
  └─→ UmqBackend::UnInit
        └─→ UmqTransportPool::Clean      ← 最后执行
              ├─→ UnregisterTxInterrupts(main_umqh) (按 handle, best-effort, 幂等)
              └─→ 每个 tp_idx: close(fd_vec 各 fd) + resource_destroy
```

#### 5.3.1 生命周期 Mermaid 图

```mermaid
graph TB
    subgraph INIT["UmqInit 启动流程"]
        U1["UmqBackend::UmqInit"]
        U2["UmqTransportPool::WarmUp"]
        U3["TxCqePoller::Start"]
        U4["CreatePool N 个 jetty node"]
        U5["CreateOneTp x N<br/>umq_interrupt_fd_get per tp_idx"]
        U6["RegisterAllTxInterrupts<br/>遍历 umq_tp_pool"]
        U7["对每个 tp_idx:<br/>epoll_ctl ADD + umq_rearm"]
        U8["AddTransportEpollEvent"]

        U1 --> U2
        U2 --> U3
        U3 --> U4
        U4 --> U5
        U5 --> U6
        U6 --> U7
        U7 --> U8
    end

    subgraph STOP["UnInit 停止流程 (实际顺序)"]
        D1["进程退出<br/>(ubsocket.cpp:274)"]
        D2["TxCqePoller::Stop<br/>(最先)"]
        D3["eventfd_write(stop_fd_)<br/>+ join poll_thread"]
        D4["DelEpollEvent rx_notify_fd_"]
        D5["for each tx_interrupt_fd:<br/>epoll_ctl DEL (不 close)"]
        D6["close timer_fd_ + stop_fd_<br/>+ own_epoll_fd_"]
        D7["delete 各 TxEpollEvent"]
        D8["StopReaper"]
        D9["ArraySet ReleaseAll<br/>+ EpollRunner Stop"]
        D10["UmqTransportPool::Clean<br/>(最后)"]
        D11["close(fd_vec 各 fd)<br/>+ resource_destroy x N"]

        D1 --> D2
        D2 --> D3
        D3 --> D4
        D4 --> D5
        D5 --> D6
        D6 --> D7
        D7 --> D8
        D8 --> D9
        D9 --> D10
        D10 --> D11
    end

    INIT -.->|"进程退出"| STOP

    style INIT fill:#e8f5e9,stroke:#2e7d32
    style STOP fill:#ffebee,stroke:#c62828
```

### 5.4 rxQueue 临界区与单生产者不变量

> 本节恢复旧版 v1.1（UBSOCKET-TX-RX-SEPARATE-POLLER-DESIGN）§3.3/§3.5/§3.6/§7 的并发安全分析，是分离方案可证明安全的核心依据。

#### 5.4.1 临界区边界与单生产者不变量

`AddQbuf` 是 rxQueue 的**唯一生产者入口**。分离模式下它的两个来源都运行在 RX runner 线程：

| 来源 | 调用方 | 线程 |
|------|--------|------|
| small-data | `SiftSocketEventsWithUmqBuffers` → `AddQbuf` | RX runner |
| bigdata READ | `DrainPendingReadBufs` → `AddQbuf` | RX runner |

因此 **单生产者不变量成立**：`EnqueueInOrder` / `EnsureOooQueue` / `m_expect_sn` 只被 RX runner 一个线程进入，无并发入队。当前 unified 模式中 bigdata READ 的 `FinalizeIo → AddQbuf` 在 TX 侧（TxCqePoller 线程）执行、与 RX 入队争抢锁——正是本方案消除的对象。

消费者（用户线程 `ubs_poll → GetAndPopQbuf`）与生产者在 rxQueue 锁内互斥读写，与现状一致，无新增风险。

#### 5.4.2 非原子字段与内存序

`m_expect_sn`、`pending_error_`、`is_shutdown_` 均为**非原子**字段：

- **写方**：仅 RX runner（生产者，`EnqueueInOrder` 内）。单生产者不变量保证无并发写。
- **读方**：用户线程（消费者）在 rxQueue 锁内读取；`is_shutdown_` 的写（close 路径）与读（`EnqueueInOrder`/消费者）在锁内，与现状一致。

pending 交付链的内存序（跨 TX/RX 两线程）：

```
TX 线程:  push buf chain → pending_read_head_ (release CAS)
          push socket   → pending_sockets_  (release CAS)   [程序序在后]
RX 线程:  exchange pending_sockets_ (acquire)  → 同步于 release CAS
          → 该 release 之前的所有写可见 (含 pending_read_head_ 链)
          exchange pending_read_head_ (acquire) → 读回链指针
```

链指针先入 per-socket 栈、socket 再入全局栈，release/acquire 配对保证 RX runner 读到 socket 时其 pending 链必然可见。

#### 5.4.3 OOO 堆积深度与线程模型的关系

> **v2.0 注**: inline delivery 消除跨线程交付延迟 (T_handoff=0)，OOO 仅来自协议固有的 T_read 间隙。LIFO 逆序问题已不存在 (无 pending list)。

#### 5.4.4 竞态风险清单

| # | 竞态 | 状态 | 机制 |
|---|------|------|------|
| R2 | `is_shutdown_`/`pending_error_`/`m_expect_sn` 并发读写 | 关闭 | 单生产者不变量 + 锁内读写 |
| R4 | `ProcessTxInterrupt` 与 reaper `umq_destroy`/`RebuildTp` | **关闭（H2）** | `tx_pool_touch_mutex_` try-lock 串行化 |
| R8 | `ProcessTxInterrupt` try-lock 跳过丢中断（EPOLLET 边沿已消费） | **关闭（K4）** | 跳过前 ack+rearm；积压由 1ms 定时器兜底 |
| R9 | `Stop` fd/事件清理 vs TX 线程在飞事件 | **关闭（K7）** | join-first 顺序 |
| R10 | AddQbuf 锁竞争 (v2.0 inline delivery) | 关闭 | `RxEnqueueLockFor` 分条锁序列化; E2E 实测开销可忽略 |

---

## 6. small-data 完整数据流（分离后）

> 本文档仅考虑 `ub_native=true` 场景。数据面入口为 `ubs_post`/`ubs_poll` segment API（非 `writev`/`readv`）。

small-data（≤ `UBS_SMALL_DATA_MAX` 4064B）走 UMQ `SEND_IMM` 路径，**不经过 pending list**，全部在 RX runner 线程内完成。TX poller 线程仅负责 small-data SEND 的 TX CQE 回收（释放 `tx_queue_avail_num_` 槽位 + `Block::DecRef`）。

### 6.1 Mermaid 流程图

```mermaid
sequenceDiagram
    participant U as 用户线程 brpc
    participant TX as TX poller 线程
    participant HW as UMQ 硬件
    participant RX as RX runner 线程
    participant APP as 应用 ubs_poll

    U->>U: ubs_post(fd, data_list)
    Note over U: TrySenderPost<br/>HandleSmallSegment<br/>BuildSmallData (umq_buf_alloc)
    U->>HW: umq_post SEND_IMM
    Note over U: imm_data bit20=0 (SMALL_DATA)<br/>solicited_enable=1 (batch 末尾)

    HW-->>TX: SEND completion CQE 到达 TX CQ
    TX->>TX: TP_TX 中断 → ProcessTxInterrupt
    Note over TX: umq_get_cq_event (ack)<br/>PollUmqTx → HandleTxCompletion
    TX->>TX: ProcessTxCqe (small-data)
    Note over TX: Block::DecRef (释放源 Block)<br/>tx_queue_avail_num_ fetch_add<br/>umq_rearm_interrupt

    HW-->>RX: RX CQE 到达 (SEND_IMM 数据)
    RX->>RX: share_jfr_fd 中断 → ProcessShareJfrEvent
    Note over RX: DrainPendingReadBufs (顺便 drain, 通常无 pending)<br/>umq_poll(RX) → buf[i]
    RX->>RX: SiftSocketEventsWithUmqBuffers
    Note over RX: 按 fd(ctx) 分发 buf 到各 socket<br/>umq_buf_alloc + umq_post (补充 RX buf)
    RX->>RX: AddQbuf (small-data, 无锁)
    Note over RX: EnqueueInOrder → SN 保序入 rxQueue<br/>RxEnqueueLockFor 跳过 (M4, 单生产者)
    RX->>APP: NotifyReadable → eventfd_write 唤醒 brpc
    APP->>APP: ubs_poll(fd, out)
    Note over APP: GetAndPopQbuf (从 rxQueue 取)<br/>AdoptQbufAsPollBlock (零拷贝)<br/>is_big_ctrl? → 否 → 交付 segment
```

### 6.2 文字流程

```
发送方 (用户线程)                  接收方
  │                                  │
  │  ubs_post(fd, data_list)         │
  │  └─ TrySenderPost                │
  │     ├─ HandleSmallSegment        │
  │     │  └─ BuildSmallData         │
  │     │     ├─ umq_buf_alloc       │
  │     │     ├─ memcpy (segment→buf)│
  │     │     └─ Block::IncRef       │
  │     ├─ umq_post(SEND_IMM)        │
  │     │   imm_data bit20=0         │
  │     │   (SMALL_DATA)             │
  │     ├─ tx_queue_avail_num_       │
  │     │   fetch_sub (扣减槽位)      │
  │     └─ MarkActive(umq_sock)      │
  │                                  │
  │                    TX poller     │
  │                    TP_TX 中断     │
  │                    ├─ umq_get_cq_event (ack)
  │                    ├─ PollUmqTx loop:        │
  │                    │  HandleTxCompletion     │
  │                    │  └─ ProcessTxCqe        │
  │                    │     (small-data path)   │
  │                    │     ├─ Block::DecRef    │
  │                    │     │  (释放源 Block)    │
  │                    │     └─ tx_queue_avail_  │
  │                    │        fetch_add (回收)  │
  │                    └─ umq_rearm_interrupt    │
  │                       (solicited mode)       │
  │                                  │
  │                    RX runner     │
  │                    share_jfr_fd 中断           │
  │                    ├─ ProcessShareJfrEvent    │
  │                    │  ├─ DrainPendingReadBufs │
  │                    │  │  (顺便 drain, 通常无)  │
  │                    │  ├─ umq_poll(RX)         │
  │                    │  │  → buf[i]             │
  │                    │  ├─ umq_buf_alloc        │
  │                    │  │  + umq_post (补充 buf) │
  │                    │  └─ SiftSocketEvents     │
  │                    │     WithUmqBuffers       │
  │                    │     ├─ 按 fd(ctx) 分发    │
  │                    │     └─ AddQbuf           │
  │                    │        (无锁, 单生产者)   │
  │                    │        ├─ EnqueueInOrder │
  │                    │        │  SN 保序入 rxQueue
  │                    │        └─ (RxEnqueueLockFor
  │                    │           跳过, M4)      │
  │                    └─ SetReadableEventFd      │
  │                       eventfd_write           │
  │                       唤醒 brpc worker         │
  │                                  │
  │                    用户线程      │
  │                    ubs_poll(fd, out)          │
  │                    ├─ GetAndPopQbuf           │
  │                    │  (从 rxQueue 取)          │
  │                    ├─ AdoptQbufAsPollBlock    │
  │                    │  (零拷贝: qbuf headroom   │
  │                    │   构造 IOBuf::Block)      │
  │                    ├─ is_big_ctrl? → 否        │
  │                    └─ 交付 ubs_segment_t      │
  │                       (block/offset/len)      │
  └──────────────────────────────────┘
```

### 6.3 small-data vs bigdata READ 路径对比

> **v2.0 变更**：bigdata READ 不再经过 pending list，改为 inline `AddQbuf + NotifyReadable`，与 small-data 路径一致。`READ_DONE/ABORT` 也改为 inline 发送。

| 维度 | small-data (SEND_IMM) | bigdata READ |
|------|----------------------|--------------|
| 发送入口 | `ubs_post` → `TrySenderPost` → `HandleSmallSegment` → `BuildSmallData` | `ubs_post` → `TrySenderPost` → `HandleLargeSegment` → READ_OFFER |
| 发送方式 | `umq_post(SEND_IMM)` | `umq_post(SEND_IMM)` 携带 READ_OFFER 控制消息 |
| imm_data | bit20=0 (SMALL_DATA) | bit20=1 (BIG_CTRL) |
| 数据到达 | RX CQE (SEND_IMM 数据) | TX CQE (READ terminal CQE) |
| 收割线程 | RX runner (share_jfr_fd 中断) | RX runner spin (主) + TX poller (兜底) |
| 数据交付 | **直接** `AddQbuf` (RX runner 线程内) | **直接** `AddQbuf` (v2.0 inline, TX poller 或 RX runner spin) |
| pending list | 不经过 | **不经过** (v2.0 已废弃) |
| READ_DONE/ABORT | 无 (SEND_IMM 无需对端 unpin) | **inline 发送** (v2.0, FinalizeIo 内直接 SendSimpleCtrl) |
| TX CQE 处理 | `ProcessTxCqe`: `Block::DecRef` + `tx_queue_avail_num_` 回收 | `FinalizeIo`: inline `AddQbuf` + `NotifyReadable` + `SendSimpleCtrl` |
| 接收入口 | `ubs_poll` → `GetAndPopQbuf` → `AdoptQbufAsPollBlock` → `is_big_ctrl?=否` → 交付 segment | `ubs_poll` → `GetAndPopQbuf` → `is_big_ctrl?=是` → `HandleRxControl` (READ_OFFER/DONE/ABORT) |
| AddQbuf 锁 | `RxEnqueueLockFor` 分条锁 (可能有竞争, v2.0) | `RxEnqueueLockFor` 分条锁 (可能有竞争, v2.0) |
| SN 保序 | `EnqueueInOrder` (RX runner 内) | `EnqueueInOrder` (TX poller 或 RX runner spin 内) |
| 跨线程交付 | 无 (全在 RX runner) | 无 (v2.0 inline delivery) |

> **关键区别（v2.0）**: small-data 和 bigdata READ 均通过 inline `AddQbuf` 交付，无跨线程交付延迟。RX runner 的 `RunUnifiedActiveLoop` spin 路径在分离模式下也运行，使 bigdata READ CQE 被内联捕获。TX poller 作为独立兜底线程，在 `bigdata_inflight_count_ > 0` 时正常工作，count==0 时不被 small-data 唤醒。
>
> **并发安全**: RX runner spin 和 TX poller 可能同时调用同一 socket 的 `AddQbuf`，但 `RxEnqueueLockFor` 分条锁序列化生产者侧，`EnqueueInOrder` 的 OOO 队列处理乱序 SN。`tx_pool_touch_mutex_` try_to_lock 确保 `TxSweepOnce`（RX runner）和 `SweepAllSockets`（TX poller）不会同时执行 TX sweep。`umq_poll` 消费式轮询确保同一 CQE 不会被两个线程同时获取。

---

## 7. bigdata READ 完整数据流（分离后）

### 7.1 Mermaid 流程图

> **v2.0 变更**：bigdata READ 数据通过 inline `AddQbuf + NotifyReadable` 直接交付，不再经过 pending list + eventfd 中转。`READ_DONE/ABORT` 也 inline 发送。

```mermaid
sequenceDiagram
    participant S as 发送方 ubs_post
    participant RX as RX runner 线程
    participant HW as UMQ 硬件
    participant TX as TX poller 线程
    participant U as 用户线程 ubs_poll

    S->>S: ubs_post → TrySenderPost large > 4064B
    Note over S: HandleLargeSegment<br/>IncRef Block pin 源 Block<br/>READ_OFFER SEND_IMM<br/>imm bit20=1 BIG_CTRL

    S->>RX: READ_OFFER 控制消息到达 RX CQ
    RX->>RX: RunUnifiedActiveLoop → RxPollQuantum
    RX->>RX: ubs_poll? → is_big_ctrl → HandleRxControl
    RX->>RX: DoReadOffer
    Note over RX: IncBigdataInflight (v2.0 门控)<br/>umq_buf_alloc 本地 dest buf<br/>umq_post READ

    RX->>HW: RDMA READ 从发送方源 Block 拷贝

    HW-->>TX: READ terminal CQE 到达 TX CQ
    Note over TX: bigdata_inflight_count_ > 0<br/>TX poller 正常工作

    TX->>TX: HandleTxCompletion bigdata
    TX->>TX: FinalizeIo
    Note over TX: LinkReadQbufsInOrder<br/>gen validation<br/>SN stamping

    TX->>TX: DeliverToRxQueue inline (v2.0)
    Note over TX: AddQbuf (RxEnqueueLockFor 序列化)<br/>NotifyReadable (唤醒 brpc)<br/>SendSimpleCtrl(READ_DONE/ABORT) inline<br/>DecBigdataInflight (RAII)

    RX->>U: NotifyReadable 唤醒 brpc worker
    U->>U: ubs_poll → GetAndPopQbuf
    Note over U: AdoptQbufAsPollBlock 零拷贝<br/>is_big_ctrl? → 否 (READ 数据非控制消息)<br/>交付 segment

    S->>RX: READ_DONE 到达 RX CQ
    RX->>RX: ubs_poll → is_big_ctrl → HandleRxControl READ_DONE
    RX->>S: ReleasePinned Block DecRef unpin 源 Block
```

### 7.2 文字流程

```
发送方 (用户线程)               接收方
  │  ubs_post(fd, data_list)       │
  │  └─ TrySenderPost              │
  │     ├─ small ≤4064B → SEND_IMM │
  │     └─ large >4064B            │
  │        ├─ HandleLargeSegment   │
  │        ├─ IncRef Block (pin)   │
  │        ├─ READ_OFFER → SEND_IMM│
  │        │   imm bit20=1         │
  │        │   (BIG_CTRL)          │
  │        │                       │
  │                     RX runner  │
  │                     RunUnifiedActiveLoop (v2.0 spin)
  │                     RxPollQuantum → buf[i] (BIG_CTRL)
  │                     SiftSocketEvents → AddQbuf
  │                     ubs_poll → is_big_ctrl?=是
  │                     → HandleRxControl
  │                     ├─ READ_OFFER type
  │                     └─ DoReadOffer
  │                        ├─ IncBigdataInflight (v2.0 门控)
  │                        ├─ umq_buf_alloc (本地 dest buf)
  │                        ├─ umq_post(READ) → 硬件发起 RDMA READ
  │                        └─ FinishPosting
  │                               │
  │     ←── RDMA READ ────────────│ (硬件拷贝: 源 Block → dest buf)
  │                               │
  │                     TX poller (或 RX runner spin 捕获)
  │                     TX CQ: READ terminal CQE
  │                     HandleTxCompletion
  │                     ├─ MarkDataWrComplete
  │                     └─ FinalizeIo
  │                        ├─ LinkReadQbufsInOrder → read_head chain
  │                        ├─ gen validation
  │                        ├─ SN stamping (first_sn)
  │                        ├─ DeliverToRxQueue (v2.0 inline)
  │                        │   ├─ AddQbuf(head) (RxEnqueueLockFor 序列化)
  │                        │   ├─ NotifyReadable → 唤醒 brpc
  │                        │   └─ SendSimpleCtrl(READ_DONE/ABORT) inline
  │                        ├─ DecBigdataInflight (RAII, v2.0 门控)
  │                        └─ DeleteIoUctx
  │                               │
  │                     用户线程   │
  │                     ubs_poll(fd, out)
  │                     ├─ GetAndPopQbuf (从 rxQueue 取)
  │                     ├─ AdoptQbufAsPollBlock (零拷贝)
  │                     ├─ is_big_ctrl? → 否 (READ 数据非控制消息)
  │                     └─ 交付 ubs_segment_t (block/offset/len)
  │                               │
  │  READ_DONE 到达     RX runner │
  │  ubs_poll → is_big_ctrl?=是   │
  │  → HandleRxControl             │
  │  ├─ READ_DONE type             │
  │  └─ ReleasePinned(seq)         │
  │     └─ Block::DecRef (unpin 源 Block)
  └───────────────────────────────┘
```

---

## 8. 向后兼容与回退

### 8.1 配置矩阵

| `UBS_TX_RX_SEPARATED` | `UBS_TX_UNIFIED_POLL_ENABLED` | 行为 |
|-----------------------|------------------------------|------|
| `true` (默认) | 忽略 | 分离模式: TX poller 独立线程 + TX 中断 + inline delivery (v2.0) + RunUnifiedActiveLoop spin + bigdata_inflight_count_ 门控 |
| `false` | `true` | 当前 unified poller 行为 (保留) |
| `false` | `false` | 纯定时器驱动 (保留) |

### 8.2 代码保留

以下代码在 `UBS_TX_RX_SEPARATED=false` 时仍被使用，不删除（与 §4.2.1 一致）：
- `RunUnifiedActiveLoop` 及三状态机
- `wake_fd_` / `sleeping_` / `NotifyPosted` / `NotifyInflight`
- `MaybeSwitchToFast` / `MaybeSwitchToSlow` / `timer_fast_`
- `RUNNER_EVENT_TYPE_TX_CQE_TIMER` / `RUNNER_EVENT_TYPE_TX_WAKE` 分支
- `DeliverToRxQueue` 原有 `AddQbuf` + `NotifyReadable` 路径
- `umq_data_tx_ops` / `ubsocket_bigdata` / `umq_share_jfr_epoll_runner_ops` 中 `NotifyInflight`/`NotifyPosted`/`SetSleeping` 调用点（按 §4.2.1 守卫）

---

## 9. 预期收益

### 9.1 E2E 延迟

> **v2.1 更新**: TX poller spin 阶段补齐 bigdata READ completion 收割延迟后，SEP 全场景不差于 UNIF。

| 场景 | 当前 (unified) | 改后 (分离, v2.1) |
|------|---------------|-------------|
| pure small-data | TX sweep 阻塞 RX | TX/RX 无争抢, RX 即时处理; bigdata_inflight_count_==0 时 TX poller 不被唤醒 |
| bigdata READ | FinalizeIo 在 RX 线程, 阻塞后续 RX | TX poller spin 阶段 ~1-5us 收割 READ completion (vs v2.0 的 ~5-20us 中断唤醒); RX runner spin 内联捕获 READ CQE |
| 混合 small+large | 互相阻塞 | 各走各的线程, inline delivery 无跨线程开销; TX poller spin 覆盖 fabric 延迟 |

### 9.2 CPU

> **v2.1 更新**: TX poller spin 阶段仅在 `AnyTxInflight()` 时执行，idle 零开销。实测 CPU 与 unified 持平。

| 场景 | 当前 | 改后 (v2.1) |
|------|------|------|
| 空闲 | 100µs FAST 定时器 10,000/s | TX: 100ms SLOW 定时器 10/s + TX 中断 (零开销); RX: 100ms 兜底 timer |
| 低 QPS (pure small-data) | 同上 | bigdata_inflight_count_==0 → NotifyPosted skip, TX poller 不被唤醒 (v2.0 门控) |
| 高 QPS (bigdata active) | 100µs FAST 持续空转 | 中断驱动 + spin 阶段; tri-state FAST(100us) 仅兜底; spin 有界 32 轮 (~32us), CPU 实测与 unified 持平 |
| 实测 (100KB, 1打48, 1000 QPS) | UNIF 3.2% | SEP 3.3% (差 0.1%, 可忽略) |
| 实测 (15KB, 1打48, 1000 QPS) | UNIF 3.0% | SEP 2.8% (SEP 略优) |

### 9.3 锁竞争

| 路径 | 当前 | 改后 |
|------|------|------|
| `AddQbuf` (small-data) | `RxEnqueueLockFor` 分条锁 (与 bigdata 争抢) | `RxEnqueueLockFor` 分条锁 (可能有竞争, v2.0 inline delivery) |
| `AddQbuf` (bigdata READ) | `RxEnqueueLockFor` 分条锁 (与 small-data 争抢) | `RxEnqueueLockFor` 分条锁 (可能有竞争, v2.0 inline delivery) |

> **v2.0 锁竞争分析**: inline delivery 后 RX runner spin 和 TX poller 可能同时调用同一 socket 的 `AddQbuf`，锁竞争从"无竞争（单生产者）"变为"有竞争（多生产者）"。但 E2E 实测表明，锁竞争开销远小于 pending list + eventfd 跨线程交付开销（~9us）。大包场景（1MB）RDMA READ 传输时间（~500us）远大于锁等待，小包场景（15KB）bigdata_inflight_count_ 门控阻止 TX poller 被唤醒，锁竞争不发生。

### 9.4 E2E 实测数据

#### v2.0 实测（30s 单连接, brpc+UB）

| 场景 | Separated (Avg) | Unified (Avg) | 差异 | Separated p99 | Unified p99 | Separated QPS | Unified QPS | Server CPU (Sep/Uni) |
|------|-----------------|---------------|------|---------------|-------------|---------------|-------------|---------------------|
| 15KB single | 75us | 74us | +1% | 102us | 100us | 3785 | 3782 | 23% / 19% |
| 100KB single | 110us | 105us | +5% | 161us | 158us | 3732 | 3734 | 34% / 31% |
| 1MB single | **513us** | 521us | **-2%** | **614us** | 648us | **3197** | 3190 | 98% / 92% |
| 1MB 16conn QD20 | **525us** | 542us | **-3%** | **635us** | 721us | **5919** | 5903 | 190% / 170% |

> **v2.0 关键结论**:
> - 15KB 场景持平 Unified (+1%)，bigdata_inflight_count_ 门控成功消除 small-data TX poller 唤醒开销
> - 1MB 场景反超 Unified (-2%~-3%)，p99 改善 5-12%，Max 改善 7-23%
> - 1MB 16conn p99 635us vs Unified 721us（-12%），尾延迟优势显著
> - 全场景零错误，QPS 持平
> - 包越大分离优势越大：15KB +1% → 100KB +5% → 1MB -2%，交叉点约 500KB

#### v2.1 实测（TX poller spin 阶段, 1打48, QD=10, 1000 QPS, 60s, brpc+UB）

| 消息大小 | 模式 | Avg | P50 | P90 | P99 | P99.9 | Max | QPS | Server CPU | Client CPU |
|---------|------|-----|-----|-----|-----|-------|-----|-----|-----------|-----------|
| **15KB** | **SEP** | **104** | 103 | 140 | 166 | 185 | 207 | 999.3 | **2.8%** | 7% |
| **15KB** | UNIF | 112 | 110 | 151 | 183 | 197 | 208 | 999.3 | 3.0% | 7% |
| **100KB** | **SEP** | **244** | 237 | 290 | 363 | 387 | 436 | 998.6 | **3.3%** | 9% |
| **100KB** | UNIF | **240** | 242 | 285 | 354 | 473 | 522 | 998.5 | 3.2% | 8% |

> 100KB 3 轮重复验证 (102400 bytes, 30s × 3):
>
> | 轮次 | SEP Avg | SEP P99 | SEP P99.9 | UNIF Avg | UNIF P99 | UNIF P99.9 |
> |------|---------|---------|-----------|---------|---------|-----------|
> | 1 | 241 | 361 | 393 | 233 | 348 | 634 |
> | 2 | 254 | 371 | 385 | 242 | 354 | 387 |
> | 3 | 238 | 358 | 384 | 244 | 359 | 397 |
> | **均值** | **244** | **363** | **387** | **240** | **354** | **473** |

> **v2.1 关键结论**:
> - **15KB**: SEP 全分位优于 UNIF（avg 104 vs 112, **SEP 优 7%**; p99 166 vs 183, **SEP 优 9%**）
> - **100KB**: SEP avg 244 vs UNIF 240（**差 1.7%, 持平**）; SEP p99 363 vs UNIF 354（**差 2.5%, 持平**）; SEP P99.9 387 vs UNIF 473（**SEP 优 18%, 尾部更稳定**）
> - **CPU**: SEP 3.3% = UNIF 3.2%（100KB），SEP 2.8% < UNIF 3.0%（15KB），**spin 阶段不增加可测 CPU 开销**
> - **v2.0 → v2.1 改善**: 100KB 从 +5%（v2.0）降到持平（v2.1），spin 阶段补齐了 bigdata READ completion 收割延迟
> - 全场景零错误，QPS 持平

### 9.5 bigdata_inflight_count_ 门控效果

| 指标 | 无门控 (H2 only) | 有门控 (H2 + gate) | 改善 |
|------|-----------------|-------------------|------|
| 15KB single Avg | 82us (+15%) | 75us (+1%) | **-7us** |
| 15KB single Server CPU | 26% | 23% | -3% |
| 1MB single Avg | 511us (-4%) | 513us (-2%) | +2us (略损, 可接受) |

---

## 10. 改动文件清单

| 文件 | 改动类型 | 改动内容 |
|------|----------|----------|
| `csrc/common/ubsocket_global_setting.h` | 新增 | `UBS_TX_RX_SEPARATED`; v2.1: `UBS_TX_POLLER_SEP_SPIN_ROUNDS`/`UBS_TX_POLLER_SEP_SPIN_IDLE` |
| `csrc/common/ubsocket_global_setting.cpp` | 新增 | 默认 true + env 解析; v2.1: spin 参数默认值(32/4) + env 解析; `UBS_TX_TIMER_INTERVAL_US` 默认值 20→100 |
| `csrc/core/ubsocket_event_epoll.h` | 新增枚举 | `RUNNER_EVENT_TYPE_RX_SAFE_TIMER`; `BUTT` 后移 |
| `csrc/core/ubsocket_tx_cqe_poller.h` | 改造 | 新增 `own_epoll_fd_`, `stop_fd_`, `timer_ev_`, `tx_interrupt_fds_`, `rx_safe_timer_fd_`, `removed_tx_events_`, `poll_thread_`, `bigdata_inflight_count_`; 方法 `IncBigdataInflight`/`DecBigdataInflight`/`HasBigdataInflight` |
| `csrc/core/ubsocket_tx_cqe_poller.cpp` | 改造 | `StartSeparated` / `RunInThread` (v2.1: +spin 阶段) / `ProcessTxInterrupt` / `Stop` (join-first K7); `NotifyPosted` 门控 (`bigdata_inflight_count_`==0 skip) |
| `csrc/core/umq/umq_transport_pool.h` | 新增 | `RegisterAllTxInterrupts`/`RegisterNewTxInterrupt` 方法声明 |
| `csrc/core/umq/umq_transport_pool.cpp` | 改造 | `WarmUp` + `RegisterOrphanSweep` (K5) + `RegisterAllTxInterrupts`; `Clean`/`RebuildTp` 适配 |
| `csrc/core/umq/umq_share_jfr_epoll_runner_ops.h` | 改造 | 删除 `DrainPendingReadBufs`/`DeliverPendingChain`/`ReversePendingEntries` 声明 (v2.0) |
| `csrc/core/umq/umq_share_jfr_epoll_runner_ops.cpp` | 改造 | `ProcessOneEvent`: 分离模式使用 `RunUnifiedActiveLoop` (spin); `ProcessShareJfrEvent` spin 循环增加 `TxSweepOnce`; 注册 `RX_SAFE_TIMER`; 删除 pending list 代码 (v2.0) |
| `csrc/core/ubsocket_bigdata.cpp` | 改造 | `FinalizeIo` inline delivery + `READ_DONE/ABORT` inline; `DoReadOffer` `IncBigdataInflight`; `FinalizeIo` RAII `DecBigdataInflight`; `NotifyInflight` 调用点守卫 |
| `csrc/core/umq/umq_data_tx_ops.cpp` | 改造 | `NotifyInflight`/`NotifyPosted` 调用点守卫; `NotifyPosted` 受 `bigdata_inflight_count_` 门控 |
| `csrc/core/umq/umq_socket.h` | 改造 | 删除 `PendingReadEntry` 结构 + `pending_read_head_`/`pending_link_`/`pending_in_stack_` 成员 (v2.0) |

---

## 11. 风险与缓解

| 风险 | 概率 | 缓解 |
|------|------|------|
| TX 中断风暴 (高 QPS) | 中 | Active Set 限制遍历范围; `umq_rearm` 在排空后执行 |
| TX 中断丢失 | 低 | 定时器兜底 (active 非空 1ms / 空闲 100ms); 用户线程 `PollTx` 同步回收 |
| RX 中断丢失 (POOL 模式 ack→rearm) | 低 | RX 侧 100ms `RX_SAFE_TIMER` 有界轮询 (B3, 替代原 TX-only 循环 `PollMainUmqRxAll` 安全链) |
| **RX 丢中断恢复时延退化 (C2)** | 低 | 现状有 rearm 后补 poll + TX 定时器 100µs 顺带 `PollMainUmqRxAll` 两道更快防线; 分离后仅剩 100ms `RX_SAFE_TIMER`, TX active 场景恢复时延 100µs→100ms。缓解: RX active 期间提供快档, 或 drain 路径顺带 `PollMainUmqRxAll`; 实测确认可接受 (§12 V11) |
| ~~pending list 延迟 (eventfd 唤醒 ~5µs)~~ | ~~低~~ | **v2.0 已废弃**: inline delivery 后不再经过 pending list + eventfd 中转 |
| `RegisterTxInterrupt` 失败 | 低 | 降级 1ms 定时器驱动 + ERROR 告警 (H4); 不再回退 100ms 纯定时器 (E2E 目标保证) |
| ~~Socket 退出时 pending 条目悬垂/UAF~~ | ~~低~~ | **v2.0 已废弃**: pending list 不再有数据流动 |
| ~~close 时 pending 链泄漏~~ | ~~低~~ | **v2.0 已废弃**: pending list 不再有数据流动 |
| ~~drain 时 READ_DONE 失败信号丢失~~ | ~~低~~ | **v2.0 已废弃**: READ_DONE/ABORT inline 发送, `AddQbuf` 结果立即可得 |
| ~~drain 期间再次 push 数据滞留 (幂等跳过)~~ | ~~低~~ | **v2.0 已废弃**: pending list 不再有数据流动 |
| **AddQbuf 锁竞争 (v2.0 新增)** | 低 | inline delivery 后 RX runner spin 和 TX poller 可能同时调用同一 socket 的 `AddQbuf`。`RxEnqueueLockFor` 分条锁序列化，`tx_pool_touch_mutex_` try_to_lock 互斥 TX sweep。E2E 实测锁竞争开销 < pending list 跨线程开销 |
| READ 重试时延 (EAGAIN 暂存) | 低 | 定时器 active 非空时 1ms 快档, `RetryPendingReadsForSocket` 周期收敛 (M1) |
| 双线程 poll 同一 TX CQ (unified=false + separated=true) | 低 | WarmUp `skipRunner = unifiedEnabled \|\| separated` 强制关闭 TRANSPORT_POOL_TX_RUNNER (B4) |
| TP_TX 中断复活踩死代码坑 | 中 | **已关闭 (K1-K3)**: ProcessTxInterrupt 不持 ops 锁 + 失效句柄检查; RebuildTp 补 RegisterNewTxInterrupt; §4.3.5 |
| **EPOLLET 跳过路径丢中断 (K4)** | 中 | **已关闭**: try-lock 失败仍 ack+rearm, 1ms 定时器兜底 + WARN 可观测; §12 V14 注入验证 |
| **分离模式孤儿 CQE 断收 → SQ-full (K5)** | 高 | **已关闭**: `RegisterOrphanSweep` 保留 (unified \|\| separated) + timer 分支 `TxSweepOnce(orphan)` 等价物; §12 V17 大规模 close soak |
| RebuildTp 行为变更 (死代码独有) + 重建风暴 | 中 | **已关闭 (K6)**: 延迟重建消除锁嵌套 + 按 node 去重每轮最多 1 次; §12 V16 错误注入 |
| Stop 清理与 TX 线程并发窗口 (K7) | 低 | **已关闭**: join-first 顺序 (§4.2.8) |
| 中断 fd double-close (K8) | 低 | 编码前 §12 V15 验证所有权后决定 §4.3.3/§4.3.4 close 去留 (阻断编码的前置项) |
| FC_TX 事件归属 (FC 部署) | 低 | FC_TX 注册到 `TxCqePoller.own_epoll_fd_` 并加 `RunInThread` 分支 (M7); 目标部署 FC off 不受影响 |
| **OOO 熔断触达率上升 (C1)** | 低 | **v2.0 缓解**: inline delivery 消除 T_handoff 跨线程交付延迟，OOO 堆积仅来自协议固有的 T_read 间隙。原 LIFO 逆序问题已不存在（无 pending list）|
| OOO 队列堆积主导项 (协议固有 T_read) | 中 | **不在本方案范围** (见 §5.4.3); 需协议层优化 (READ_OFFER SN 分配策略, §11) |

---

## 12. 后续演进

| 方向 | 说明 |
|------|------|
| OOO 优化 | READ_OFFER 不消耗 SN, 或 READ 数据用独立 SN 子空间 |
| 中断 coalescing | UMQ 硬件层配置中断 coalescing, 多个 CQE 合并为一次中断 |
| Solicited mode | `umq_rearm_interrupt(true)` 仅 solicited WR 产生中断, 减少中断频率 |
| fd_list_get 优化 | 当前 `CreateOneTp` 每个 tp_idx 只取 1 个 fd; 后续可用 `umq_interrupt_fd_list_get` 获取多 fd (代码注释已预留) |

---

## 13. 并发安全验证计划

| # | 验证项 | 方法 | 通过标准 |
|---|--------|------|----------|
| V1 | 无数据竞争 | TSAN 编译，跑混合负载（small + bigdata READ 并发，多连接） | 4h 无 race 报告（重点覆盖 §5.4.5 R1–R5） |
| V2 | pending 交付无泄漏/无 UAF | 长时间运行后检查 `pending_sockets_`/`pending_read_head_` 为空；socket 退出风暴（反复 connect/close + bigdata READ） | 无 pending 残留；ASAN 无 use-after-free |
| V3 | E2E 时延 | bigdata READ E2E p99/p99.9，对照 TCP 与 unified 基线 | p99 >= TCP，不劣于 unified |
| V4 | RX/TX 线程隔离 | 大 TX 突发期间测量 RX 入队延迟抖动 | RX 入队延迟不随 TX 突发恶化（对比 unified） |
| V5 | 中断丢失兜底 | 人为跳过 `RX_NOTIFY` 唤醒，观察 `RX_SAFE_TIMER` 恢复路径 | 数据 100ms 内有界恢复，无永久停滞 |
| V6 | 注册失败降级 | 构造 `RegisterAllTxInterrupts` 失败，观察降级行为 | 降级 1ms 定时器模式，E2E 不劣化到 100ms |
| V7 | fd 泄漏 | 反复 WarmUp/UnInit + RebuildTp 触发 | `/proc/self/fd` 计数稳定，无增长 |
| V8 | 回退回归 | `UBS_TX_RX_SEPARATED=false` 全量压测 | 行为/性能与当前基线一致 |
| V9 | drain 期间再次 push（B6 竞态） | 单连接快速连续下发 ≥2 个大 READ（同 socket 重叠 completion），TX 满负荷拉大 drain 窗口；观察 `ubs_poll` 是否全部返回 | 全部数据交付，无 `ubs_poll` 永久阻塞；`pending_read_head_` 无残留（配合 §4.4.3 step 5.1 复查） |
| V10 | OOO 熔断触达率（C1） | 混合负载（小包 + 多并发大 READ）压测，统计 `MELTDOWN_TRIGGERED` 触发次数与 OOO 深度分布，对照 unified 基线 | 熔断触达率不显著高于 unified；若上升则按 §5.4.3 评估 FIFO/阈值调整 |
| V11 | RX 丢中断恢复时延（C2） | 人为注入 ack→rearm 丢中断（跳过 rearm），测量恢复时延分布，TX active 与空闲两种场景 | 空闲场景 ≤100ms；TX active 场景记录退化幅度（100µs→100ms），确认业务可接受或启用 RX 快档 |
| V12 | close/error pending 清理（B7） | bigdata READ 进行中主动 close/shutdown/RebuildTp，检查 pending 链被丢弃发 ABORT、无泄漏无 UAF | ASAN 无 UAF/泄漏；对端收到 ABORT 不挂死 |
| V13 | READ_DONE 时机（B8） | 构造 drain 时 AddQbuf 失败（QUEUE_FULL），验证对端收到 READ_ABORT 而非 DONE；成功路径 DONE 在入队后到达 | 失败路径对端保持 pinned 并收 ABORT；成功路径 DONE 在数据可读后到达 |
| V14 | EPOLLET 跳过路径恢复（K4） | 人工持住 `tx_pool_touch_mutex_`（模拟 reaper 长占用）期间触发 TX CQE 中断，强制走 try-lock 失败路径；随后释放并持续打流 | 无中断永久丢失：跳过期间 1ms 定时器收割，释放后中断恢复 µs 级响应；WARN 日志可观测 |
| V15 | 中断 fd 所有权（K8，编码前阻断项） | 编码前实测：`umq_transport_pool_resource_destroy` 后 `fcntl(fd, F_GETFD)`；确认 `umq_interrupt_fd_get` 每调用 dup 新 fd 还是返回内部 fd | 明确所有权后决定 §4.3.3/§4.3.4 close 去留；反复 WarmUp/Clean + RebuildTp 无 double-close（fd 计数稳定、无误关） |
| V16 | RebuildTp 错误注入（K6） | 注入 fatal TX CQE（如 LOC_LEN_ERR），验证 shutdown+close 生效、每 node 每轮最多 1 次重建、重建后新 fd 重注册且中断恢复、锁嵌套消除 | 无重建风暴；TSAN 无锁序/数据竞争报告；重建期间 E2E 错误可观测不挂死 |
| V17 | 分离模式 orphan 收割连续性（K5） | 大规模 connect/close 交替 soak（带在途 WR 强制 close），POOL 模式 | 无 SQ-full(status:12)/jetty 泄漏；`orphan_main_umqs_` 非空；`SweepOrphanPools` 按门控正常收割 |

# UBSocket Stage Profiling 设计文档

## 一、需求背景

### 1.1 面临的问题

热点路径调试曾长期依赖**临时 Path A/B 日志**（`UBS_VLOG_INFO` 直接打印）：Path A（`umq_share_jfr_epoll_runner_ops.cpp`）在事件入口打印起点信息，依赖一组 `umq` namespace 全局变量累计轮次；Path B（`umq_tx_helper.cpp`）在 TX CQE 收割完成处打印 poll 信息。该模式有三个结构性缺陷：

1. **同一事件两条日志**：TX 类事件先走 Path A 再走 Path B，重复输出，离线对账困难
2. **分层坏味道**：通用层反向 `extern` 写 `umq` namespace 的全局变量，破坏依赖方向规则
3. **跨线程污染**：进程生命周期全局计数器在多 runner 线程下语义模糊，无法区分单事件粒度

### 1.2 设计目标

- **单事件单条记录**：一次事件循环的起点、轮次计数、poll 数量、耗时区间合并为一个结构体、一条日志
- **工程约束**：关闭态零开销（一次分支判断）；热路径无锁无打印（只写 thread_local POD + ring slot，打印移到后台 drain 线程）；分层合规（通用层只调 `profiling/stage/` 宏，不再反向写 umq 全局变量）；线程安全（thread_local 天然隔离）

### 1.3 与其他打点工具的定位差异

| 工具 | 粒度 | 采集方式 | 回答的问题 |
|------|------|----------|-----------|
| PROF tracepoint（`ubsocket_prof.h`） | 聚合 histogram | 计数器+桶 | 哪个阶段整体慢（p99 分布） |
| SplitTrace | 逐报文（采样） | trace_id % N 采样 | 某个报文丢在哪、慢在哪 |
| RPC Latency Trace | 逐 RPC | 四点差值+离线 join | 单个 RPC 的链路耗时分解 |
| **Stage Profiling** | **逐事件明细** | **全量入 ring，批量落盘** | **一次 post / 一轮事件循环内部，时间花在哪个阶段** |

Stage Profiling 是唯一输出**逐条明细记录**（带 `start time` 与 `interval time`，可离线算分位数）的轻量工具，与聚合类 PROF 互补。

---

## 二、架构

```
+---------------------------+      +---------------------+      +------------------+
| runner thread (poller)    |      | app thread (ubs_post)|     | dump thread      |
| PROC_EVENT_EPOLL_WAIT_    |      | PKG_POST_START()     |     | ubs_stage_dump   |
|   START()  [event_epoll]  |      | PKG_POST_SET_*       |     | (resident,200ms) |
| PROC_EVENT_START()        |      | PKG_POST_INC_*       |     | drain ring:      |
| PROC_EVENT_INC_*_ROUND()  |      | PKG_POST_RECORD(pt)  |     |  snprintf line   |
| PROC_EVENT_INC_POST_READ_ |      |      |               |     |  batch ~1KB      |
|   LOOP()    [bigdata]     |      |      v               |     |  UBS_VLOG_INFO   |
| PROC_EVENT_RECORD(pt)     |      |                      |     |  UBS_VLOG_WARN   |
|            |              |      |                      |     |  (drop stats)    |
+------------|--------------+      +----------|-----------+     +--------^---------+
             |  StageRecord()                 |  StageRecord()            |
             +---------------+----------------+                          |
                              v                                         |
                    +-------------------------------+                    |
                    | g_StagePointData[10000] ring  +--------------------+
                    | (union slot, BSS ~560KB)      |
                    +-------------------------------+
```

三个角色：

1. **采集宏层**（热路径，任意线程）：`PROC_EVENT_*` / `PKG_POST_*` 宏，先判 `GlobalSetting::UBS_TMP_LOG_ENABLED`，开启时写 thread_local 结构体，`*_RECORD` 宏将快照压入 ring
2. **ring buffer**（`ubsocket_stage.cpp`）：10000 slot 固定数组，多写者单读者，满环丢弃
3. **dump 线程**：常驻 detached 线程 `ubs_stage_dump`，200ms 周期排空 ring，格式化后按 ~1KB 分批聚合输出

### 2.1 关键设计决策

| 决策 | 理由 |
|------|------|
| thread_local 承载中间状态 | 消除跨线程污染；采集链条（START→INC→RECORD）在同一线程内天然传递，无需加锁 |
| `epoll_wait_start` 用独立 thread_local（`tl_epollWaitStartNs`）暂存 | 每批 epoll_wait 只打一次时间戳，`PROC_EVENT_START` 继承之，同批多个事件共享同一唤醒时刻 |
| union 承载两类 record | slot 定长 POD，ring 尺寸可静态分配（BSS），无堆管理 |
| dump 线程常驻不退出 | 支持 CLI 运行期反复 enable/disable；disable 后空转（ring 为空即 sleep），开销可忽略 |

---

## 三、数据结构

### 3.1 ProcessEventData（事件处理侧）

`ubsocket_process_event.h`：

```cpp
struct ProcessEventData {
    uint64_t event_start_time = 0;       /* PROC_EVENT_START 时刻，ns，Format 输出时转 us */
    uint64_t epoll_wait_start_time = 0;  /* 本批 epoll_wait 唤醒时刻，ns，同批事件共享 */
    uint64_t epoll_event_type = 0;       /* RUNNER_EVENT_TYPE_* */
    uint64_t share_jfr_loop_round = 0;   /* 本事件内 SHARE_JFR 分发轮次 */
    uint64_t tx_and_timer_loop_round = 0;/* 本事件内 TX/timer 轮次 */
    uint64_t post_read_loop = 0;         /* 本事件内 native READ 提交次数（逐事件粒度） */
    uint32_t poll_num = 0;               /* 本轮 poll 收割 buf 数 */
    uint64_t time_interval = 0;          /* RECORD 时刻 - event_start_time，ns */
};
```

各计数器为**单事件粒度**：`PROC_EVENT_START` 整体重置 thread_local 结构体，`PROC_EVENT_RECORD` 输出快照。

### 3.2 PKGPostData（发送侧）

`ubsocket_pkg_post.h`：

```cpp
struct PKGPostData {
    uint64_t start_time = 0;      /* ubs_post 入口，ns */
    uint32_t seg_num = 0;         /* data_list 总段数 */
    uint32_t small_max = 0;       /* 小段判定阈值 */
    uint32_t large_loop = 0;      /* 大段处理循环次数 */
    uint32_t small_loop = 0;      /* 小段聚合轮数 */
    uint32_t small_coalesce = 0;  /* 最后一轮小段聚合数 */
    uint32_t post_count = 0;      /* umq_post 提交 buf 数 */
    uint32_t accepted_count = 0;  /* umq_post 实际接受 buf 数 */
    uint64_t time_interval = 0;
};
```

### 3.3 StagePointSlot（ring slot）

```cpp
struct StagePointSlot {
    StagePoint point;               /* 枚举 tag，drain 侧据此判别 union */
    union {
        ProcessEventData PEData;
        PKGPostData      PostData;
    } point_data;
};
```

`IsPostPoint()` 按枚举值区间区分两类 Format 路径；`point >= STAGE_POINT_COUNT` 的 slot 直接跳过（写者竞争错配的防御）。

---

## 四、采集点与宏链

### 4.1 事件处理侧（poller/runner 线程）

| 宏 | 位置 | 作用 |
|----|------|------|
| `PROC_EVENT_EPOLL_WAIT_START()` | `ubsocket_event_epoll.cpp` `DrainReadyEvents`，epoll_wait 返回后 | 打本批唤醒时间戳到 `tl_epollWaitStartNs`（每批一次） |
| `PROC_EVENT_START(eventType)` | `umq_share_jfr_epoll_runner_ops.cpp` `ProcessOneEvent` 入口 | 重置 thread_local 结构体，记事件起点并继承唤醒时间戳 |
| `PROC_EVENT_INC_SHARE_JFR_ROUND()` / `PROC_EVENT_INC_TX_AND_TIMER_ROUND()` | 同上（两类分发循环） | 累计轮次 |
| `PROC_EVENT_INC_POST_READ_LOOP()` | `ubsocket_bigdata.cpp` `DoReadOffer`（处理对端 READ_OFFER 提交 native READ 处） | 逐事件累计 native READ 提交次数 |
| `PROC_EVENT_RECORD(point, pollNum)` | 两个记录点（见下） | 计算间隔，快照压入 ring |

两个记录点**互斥**（一个事件恰好走其一），保证每事件一条记录：

| 记录点 | 位置 | 触发时机 |
|--------|------|----------|
| `STAGE_POINT_PROC_EVENT_SHARE_JFR` | `umq_share_jfr_epoll_runner_ops.cpp:352` | 一次 SHARE_JFR RX poll 完成、可读事件分发后 |
| `STAGE_POINT_PROC_EVENT_TX_AND_TIMER` | `umq_tx_helper.cpp:192`（`PollUmqTxInternal`，统一循环与独立 TX poller 共用） | 一次 TX CQE 收割、RNR 解除与可写唤醒后 |

`PROC_EVENT_RECORD` 带 `event_start_time != 0` 守卫：应用线程直接调 `writev` → `PollUmqTx`、或非 runner 线程进入采集路径时，没有配对的 `PROC_EVENT_START`，interval 无意义，直接跳过，避免脏数据。

### 4.2 发送侧（应用线程 ubs_post）

| 宏 | 位置 | 作用 |
|----|------|------|
| `PKG_POST_START()` | `ubsocket_data.cpp` `ubs_post` 入口 | 重置 thread_local，记起始时间 |
| `PKG_POST_SET_*` / `PKG_POST_INC_*` | `ubsocket_bigdata.cpp` `TrySenderPost` | 沿途填充段信息、循环计数与 umq_post 前后的提交/接受计数 |
| `PKG_POST_RECORD(point)` | 同上，4 个记录点 | 计算间隔，快照压入 ring |

4 个记录点：`PostHandleLargeLoop`（每处理完一个大段）、`PostHandleSmallLoop`（每聚合一轮小段）、`PostPreUmqPost`（每次 umq_post 前）、`PostAfterUmqPost`（每次 umq_post 返回后）。一次 `ubs_post` 可能产生多条 Post 记录（按阶段切分），与事件侧"每事件一条"语义不同——Post 侧一条记录代表一个阶段完成点。

---

## 五、并发模型与丢弃语义

### 5.1 多写者单读者 ring

- **写者**：任意业务/poller 线程调 `StageRecord`，load-check-store 模式（读 `write_idx` → 满环检查 → 写 slot → store 递增 `write_idx`）
- **读者**：仅 dump 线程 drain，`drain_idx` 单向推进
- 极端竞争下两个写者可能先后写同一 slot，导致该条记录字段错配或被覆盖丢失（**不计入 drop**）。数据为 POD 定长，仅影响单条诊断日志正确性，无内存安全问题，属既定取舍（stage 记录每事件/每阶段一次而非每报文一次，竞争窗口极小）

### 5.2 满环丢弃

`write_idx - drain_idx >= STAGE_POINT_SLOT_COUNT` 时新记录直接丢弃，`g_drop_count` 原子递增。dump 线程发现计数变化时输出 WARN（含增量与累计值）。丢弃只影响该条记录，不影响 ring 一致性。

### 5.3 参数

| 参数 | 值 | 说明 |
|------|-----|------|
| `STAGE_POINT_SLOT_COUNT` | 10000 | ring 容量，约 560KB 静态内存（BSS 常驻） |
| `DRAIN_INTERVAL` | 200ms | dump 线程唤醒周期 |
| `BATCH_BUF_SIZE` | 1024 | 日志聚合缓冲，对齐 Logger 单条 1023 字符上限 |

drain 单周期**一次排空全部积压**（无单次条数上限）：最多 SLOT_COUNT 条，按 BATCH_BUF_SIZE 分批聚合输出。满环后一个周期即可排空；持续过载则表现为丢弃。容量规划：200ms 内产生的事件/阶段记录数 < 10000 即不丢（对应约 5 万事件/秒，正常业务量级下余量充足）。

### 5.4 线程生命周期

- dump 线程命名 `ubs_stage_dump`，detached 常驻，`StageStart()`（`ubsocket_init` 时或 CLI 首次 enable 时）以 CAS 保证只创建一次
- `ubsocket_uninit()` 不停止该线程：disable 后记录源已静默（宏第一层分支即拦住），线程空转无副作用

---

## 六、输出格式

drain 线程输出（[ubsocket_stage.cpp](../../src/ubsocket/csrc/profiling/stage/ubsocket_stage.cpp)）：

```text
\n=====point=<PointName>, <Format() 字段串>
```

两类示例（字段顺序与各自 `Format` 一致）：

```text
=====point=ProcEventTxAndTimer, start time=1695494818123456, epoll_wait_start=1695494818123400,
share_jfr_loop_round=0, tx_and_timer_loop_round=5, post_read_loop=2, poll_num=8,
interval time=210, event=3

=====point=PostPreUmqPost, start time=1695494818123456, seg_num=8, small_max=4064, large_loop=1,
small_loop=2, small_coalesce=3, post_count=5, accepted_count=5, interval time=210
```

`=====point=` 前缀供 grep 与工具提取；时间字段输出单位为 **us**（内部 ns，Format 时 `/1000`）。`epoll_wait_start` 可能等于 0 或为陈旧值（该线程未经 `DrainReadyEvents` 打点时），属数据语义特性。
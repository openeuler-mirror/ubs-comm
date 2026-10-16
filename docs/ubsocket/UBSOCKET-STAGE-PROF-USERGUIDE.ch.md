# UBSocket Stage Profiling 用户指南

> 设计文档：`UBSOCKET-STAGE-PROF-DESIGN.ch.md`

## 1. 概述

Stage Profiling 是轻量级热点路径阶段打点子系统，用于回答"一次 post / 一轮事件循环内部，时间花在了哪个阶段"。典型使用场景：

- bigdata 发送路径（`ubs_post → TrySenderPost`）中大/小段处理、`umq_post` 前后的耗时分布
- poller 线程事件处理（SHARE_JFR RX 分发 / TX CQE 收割）单轮耗时与 poll 数量；采集的明细记录每条自带 `start time` 与 `interval time`，可离线统计分位数与耗时分布

## 2. 开启与关闭

总开关为 `GlobalSetting::UBS_TMP_LOG_ENABLED`，默认关闭。支持两种方式：

### 2.1 环境变量（进程启动时）

```bash
UBSOCKET_TMP_LOG_ENABLED=true
```

### 2.2 CLI 热开关（推荐，无需重启进程）

CLI 工具为 `ubstat`，通过 unix socket 与目标进程通信：

```bash
ubstat stage -p 1234 -t enable     # 开启
ubstat stage -p 1234 -t disable    # 关闭
```

### 2.3 关闭态开销

所有采集宏（`PKG_POST_*` / `PROC_EVENT_*`）第一步即检查 `UBS_TMP_LOG_ENABLED`，关闭态单次开销为一次分支判断，对热路径无影响。

## 3. 采集点

当前共 6 个 `StagePoint`（`ubsocket_stage.h`），分两类：

### 3.1 事件处理侧（poller 线程）

时间基准由 `PROC_EVENT_START(eventType)` 建立——位于 runner 线程处理单个事件入口（`umq_share_jfr_epoll_runner_ops.cpp` 的 `ProcessOneEvent`）；`PROC_EVENT_EPOLL_WAIT_START()` 在 `ubsocket_event_epoll.cpp` 的 `DrainReadyEvents` 中、`epoll_wait` 返回后打点本批次唤醒时刻（每批一次，`PROC_EVENT_START` 继承，同批事件共享）；循环体内 `PROC_EVENT_INC_SHARE_JFR_ROUND()` / `PROC_EVENT_INC_TX_AND_TIMER_ROUND()` 累计轮次；`PROC_EVENT_INC_POST_READ_LOOP()`（`ubsocket_bigdata.cpp` `DoReadOffer`，处理对端 READ_OFFER 提交 native READ 处）以 thread_local 逐事件累计 native READ 提交次数；`PROC_EVENT_RECORD(point, pollNum)` 计算间隔并快照写入 ring buffer。

| 记录点 | 产生位置 | 触发时机 |
|--------|----------|----------|
| `ProcEventShareJfr` | `umq_share_jfr_epoll_runner_ops.cpp` | 一次 SHARE_JFR RX poll 完成、可读事件分发到各 epoll fd 之后 |
| `ProcEventTxAndTimer` | `umq_tx_helper.cpp`（`PollUmqTxInternal`） | 一次 TX CQE 收割完成、RNR 解除与可写唤醒之后 |

两个记录点互斥（一个事件恰好走其一），每事件恰好一条记录；所有计数器为**单事件粒度**（`PROC_EVENT_START` 整体重置 thread_local 结构体）。

### 3.2 发送侧（应用线程 `ubs_post`）

| 记录点 | 产生位置 | 触发时机 |
|--------|----------|----------|
| `PostHandleLargeLoop` | `ubsocket_bigdata.cpp`（`TrySenderPost`） | 每处理完一个大段 |
| `PostHandleSmallLoop` | 同上 | 每聚合一轮连续小段 |
| `PostPreUmqPost` | 同上 | 每次 `umq_post` 调用前（此时 `post_count` 已就绪） |
| `PostAfterUmqPost` | 同上 | 每次 `umq_post` 返回并统计 accepted 后 |

记录流程：`PKG_POST_START()` 在 `ubs_post()` 入口（`ubsocket_data.cpp`）重置 thread_local 数据并记起始时间；`PKG_POST_SET_*` / `PKG_POST_INC_*` 在 `TrySenderPost` 内沿途填充段信息；`PKG_POST_RECORD(point)` 计算距 start 的间隔并写入 ring buffer。整个链条在同一线程内，thread_local 数据天然传递。

### 3.3 记录数据字段

**ProcessEvent 类**（`ProcessEventData`，输出顺序与日志一致）：

| 字段 | 含义 |
|------|------|
| `start time` | runner 事件入口时间戳，**单位 us** |
| `epoll_wait_start` | 本批 `epoll_wait` 唤醒时刻，**单位 us**，同批事件共享；`start time - epoll_wait_start` 即事件分发排队延迟。该线程未经 `DrainReadyEvents` 打点时可能为 0 或陈旧值 |
| `share_jfr_loop_round` | 本事件内 SHARE_JFR 分发轮次 |
| `tx_and_timer_loop_round` | 本事件内 TX/timer 轮次 |
| `post_read_loop` | 本事件内 native READ 提交次数（逐事件粒度） |
| `poll_num` | 本轮 poll 收割的 buf 数 |
| `interval time` | 距 `PROC_EVENT_START` 的间隔，**单位 us** |
| `event` | epoll 事件类型（`RUNNER_EVENT_TYPE_*`） |

**Post 类**（`PKGPostData`，输出顺序与日志一致）：

| 字段 | 含义 |
|------|------|
| `start time` | `ubs_post` 入口时间戳，**单位 us** |
| `seg_num` | 本次 data_list 总段数 |
| `small_max` | 小段判定阈值 |
| `large_loop` | 大段处理循环次数 |
| `small_loop` | 小段聚合轮数 |
| `small_coalesce` | 最后一轮小段聚合数 |
| `post_count` | 本次提交 `umq_post` 的 buf 数 |
| `accepted_count` | `umq_post` 实际接受的 buf 数 |
| `interval time` | 距 `PKG_POST_START` 的间隔，**单位 us** |

## 4. 输出

### 4.1 输出位置与级别

记录经 dump 线程以 `UBS_VLOG_INFO` 输出；丢弃统计以 `UBS_VLOG_WARN` 输出。去向取决于 Logger 配置：

- 默认：进程 stdout
- 若宿主通过 `Logger::SetExternalLogFunction` 注册了外部日志函数（如 brpc 日志），则写入宿主日志

日志级别需允许对应级别（`UBSOCKET_LOG_LEVEL` 控制，默认 INFO/WARN 可见）。注意 Logger 单条消息上限 1023 字符，因此 dump 线程将多条记录按约 1KB 分批聚合、每批一次日志调用。

### 4.2 记录格式

每条记录一行，以 `=====point=` 前缀标识（便于 grep / 工具提取）：

```text
=====point=PostPreUmqPost, start time=1695494818123456, seg_num=8, small_max=4064, large_loop=1,
small_loop=2, small_coalesce=3, post_count=5, accepted_count=5, interval time=210

=====point=ProcEventShareJfr, start time=1695494818123490, epoll_wait_start=1695494818123401,
share_jfr_loop_round=12, tx_and_timer_loop_round=0, post_read_loop=0, poll_num=7,
interval time=95, event=1
```

丢弃统计行（WARN 级，每个 drain 周期有新丢弃时输出一次）：

```text
stage_drop=37 since last report, total_drop=1024
```

同一次日志调用内多条记录以换行分隔（每行以 `\n` 开头拼接）。

## 5. 实现机制与资源占用

热路径写入固定大小 ring buffer（`ubsocket_stage.cpp`），后台 detached 线程 `ubs_stage_dump` 每 200ms drain 一次并分批输出：

- ring 容量 `STAGE_POINT_SLOT_COUNT` = 10000（约 560KB 静态内存，BSS 常驻）；容量规划：200ms 内产生的记录数 < 10000 即不丢（约 5 万事件/秒，正常业务量级余量充足）
- drain 单周期一次排空全部积压，按 `BATCH_BUF_SIZE`=1024 聚合输出；ring 满时新记录直接丢弃并累计 `g_drop_count`，dump 线程输出 WARN（见 §4.2）
- dump 线程进程生命周期内常驻（`StageStart()` CAS 保证只创建一次），disable 后每 200ms 空醒一次（开销可忽略）；`ubsocket_uninit()` 不停止该线程
- 并发模型（多写者单读者、极端竞争下单条记录错配的取舍）见设计文档 §5.1
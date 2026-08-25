# UBSocket 统计值体系设计分析 — 跨节点问题定位视角

## 1. 整体架构

```
Node A (进程)                              Node B (进程)
+------------------------------------+     +------------------------------------+
| CLI 诊断工具 (外部进程)              |     | CLI 诊断工具 (外部进程)              |
| ubstat <pid> stat|txstat|rxstat    |     | ubstat <pid> stat|txstat|rxstat    |
+--+---------------------------------+     +--+---------------------------------+
   | UDS (ubstat-<pid>)                      | UDS (ubstat-<pid>)
   v                                         v
+------------------------------------+     +------------------------------------+
| GlobalStatsMgr (进程内 Listener)    |     | GlobalStatsMgr (进程内 Listener)    |
| epoll 事件循环线程, CLI 命令响应    |     | epoll 事件循环线程, CLI 命令响应    |
+------------------------------------+     +------------------------------------+
| Layer 1: StatsMgr       — 流量计数 |     | Layer 1: StatsMgr       — 流量计数 |
| Layer 2: TxStatReporter — TX 定界  |     | Layer 2: TxStatReporter — TX 定界  |
| Layer 3: RxStatReporter — RX 定界  |     | Layer 3: RxStatReporter — RX 定界  |
+------------------------------------+     +------------------------------------+
        ^                                         ^
        | 跨节点 UB / RDMA 链路                    |
        +-----------------------------------------+
```

跨节点问题定位的核心思路: 两端各看 `send` vs `recv`、对比 Probe RTT 分解、检查 TX/RX 错误桶在每条链路上的分布，定位问题在哪一端、哪条链路。

### 统计开关

三种统计功能默认**开启**, 在 socket 创建时分配 per-socket 计数器。通过环境变量 `UBS_STAT_ENABLE=off` 可关闭, 关闭后 per-socket 计数器为 `nullptr`, 热路径宏通过 `nullptr` 判断短路返回 (no-op)。CLI 命令在关闭时返回空结果。

| 配置项 | 说明 | 默认值 |
|--------|------|--------|
| `UBS_STAT_ENABLE` | 统计总开关, `on` 开启, `off` 关闭 | 开启 |

> 关闭后, 已分配的计数器不释放 (避免热路径加锁), 仅停止计数。再次开启后, 既有 socket 的计数器在下次 CLI 查询时按需补分配; 新建 socket 在构造时分配。

### 1.1 StatsMgr — 基础流量计数

StatsMgr 提供进程级和链路级两个层面的流量计数。全局指标反映进程整体连接与收发概况, per-socket 指标反映每条链路的收发明细, 两端对比可定位丢包方向和链路质量问题。

#### 1.1.1 全局指标

| 指标 | 说明 |
|------|------|
| Total Sockets | UMQ socket 数量 (排除纯 TCP / listen fd) |
| Connect Calls | 进程生命周期内累计连接数 (含 accept + connect) |
| Active Conns | 其中 client 主动发起的连接数 |
| ReTx Count | UMQ 底层重传计数, 反映跨节点链路质量 |
| Pool Total Capacity | UMQ transport qbuf 池总容量 |
| Pool Available Count | qbuf 池可用数 |
| Pool In Use Count | qbuf 池在用数 |

#### 1.1.2 per-socket 指标

| 指标 | 说明 |
|------|------|
| Recv Packets | 该 socket 累计收包数 |
| Send Packets | 该 socket 累计发包数 |
| Recv Bytes | 该 socket 累计收字节数 (人类可读: B/K/M/G/T) |
| Send Bytes | 该 socket 累计发字节数 (人类可读) |

> 此外, per-socket 输出中还附带 socket 标识信息 (fd、建链时间、对端 IP、本端/对端 EID), 这些不是统计指标, 仅用于标识和区分链路。

#### 1.1.3 命令行展示

```bash
ubstat stat -p <pid>        # 单次查询
ubstat stat -p <pid> -w     # 持续刷新 (每秒)
```

全局指标输出:

```
CLI STATISTICS MONITOR

Total Sockets       : 3
Connect Calls       : 100
Active Conns        : 50
ReTx Count          : 3
Pool Total Capacity : 1024
Pool Available Count: 800
Pool In Use Count   : 224
```

per-socket 指标输出 (每行一条链路, 前几列为标识信息, 后面为统计指标):

```
SocketFd | Creation Time        | Remote Ip          | Local Eid                          | Remote Eid                         | Recv Packets | Send Packets | Recv Bytes | Send Bytes
5        | 2026-08-19 10:00:00  | fe80::1234:5678    | 0000:0000:0000:0000:0000:0000:0001 | 0000:0000:0000:0000:0000:0000:0002 | 500000       | 500002       | 52.42M     | 52.42M
8        | 2026-08-19 10:01:30  | fe80::abcd:ef01    | 0000:0000:0000:0000:0000:0000:0003 | 0000:0000:0000:0000:0000:0000:0004 | 0            | 0            | 0.00B      | 0.00B
12       | 2026-08-19 10:02:00  | fe80::5678:9abc    | 0000:0000:0000:0000:0000:0000:0005 | 0000:0000:0000:0000:0000:0000:0006 | 1            | 1            | 1.02K      | 1.02K
```

> 值为 0 的列显示为灰色; 收发包绿色, 字节数黄色。

### 1.2 TxStatReporter — TX 方向流控定界统计

TxStatReporter 专门定位发送方向的失败原因, 将失败分为**提交侧** (umq_post 失败) 和**完成侧** (TX CQE 异常) 两类, 共 15 个错误桶。所有指标均为 per-socket, 可通过 CLI 按链路查询。

#### 1.2.1 提交侧指标 (umq_post 失败, 9 桶)

| 指标 | 说明 |
|------|------|
| post.eagain_all | 流控 credit 不足, 全部失败 — 对端未及时回复 credit |
| post.eagain_part | 流控 credit 不足, 部分失败 — 对端 credit 跟不上 |
| post.enobufs_all | qbuf 池耗尽, 全部失败 — 本端问题 |
| post.enobufs_part | qbuf 池耗尽, 部分失败 — 本端问题 |
| post.emlink | 无可用 jetty, 已入等待队列 — 本端连接问题 |
| post.timeout | 等对端授信回复超时 (默认 1s) — 对端无响应 |
| post.eflowctl | 流控失败 (FATAL/EAGAIN) — 跨节点流控 |
| post.no_badqbuf | umq_post 返回错误但无 bad_qbuf — 本端异常分支 |
| post.other | 其他错误 |

#### 1.2.2 完成侧指标 (TX CQE 异常, 6 桶)

| 指标 | 说明 |
|------|------|
| cqe.rnr | 对端 RQ 不足, 接收能力不够 |
| cqe.ack_timeout | 对端未回 ACK — 跨节点网络丢包或对端宕机 |
| cqe.fc | 流控失败 |
| cqe.remote | 对端协议错误 (resp_len / unsupported / operation / access_abort) |
| cqe.local | 本端错误 (len / operation / access) |
| cqe.other | 其他完成异常 (unsupported opcode / flush / suspend / poison) |

#### 1.2.3 命令行展示

```bash
ubstat txstat -p <pid>        # 单次查询
ubstat txstat -p <pid> -w     # 持续刷新 (每秒)
```

per-socket 指标输出 (每行一条链路, 前几列为标识信息, 后面为统计指标):

```
CLI TX STATISTICS MONITOR

SocketFd | eagain_all | eagain_part | enobufs_all | enobufs_part | emlink | timeout | eflowctl | no_badqbuf | other | cqe_rnr | cqe_ack_timeout | cqe_fc | cqe_remote | cqe_local | cqe_other
5        | 0          | 0           | 0           | 0            | 0      | 0       | 0        | 0          | 0     | 0       | 1               | 0      | 0          | 0         | 0
8        | 0          | 0           | 0           | 0            | 0      | 0       | 0        | 0          | 0     | 0       | 0               | 0      | 0          | 0         | 0
12       | 3          | 1           | 0           | 0            | 0      | 1       | 0        | 0          | 0     | 0       | 0               | 0      | 0          | 0         | 0
```

> 值为 0 的列显示为灰色; 错误桶非 0 时显示红色。

### 1.3 RxStatReporter — RX 方向流控定界统计

RxStatReporter 定位接收方向的失败原因。接收流程分为 Poll (从 UMQ 拉取数据)、CQE 处理 (处理 buf 异常状态)、数据提取 (从 block cache 取数据) 三个阶段, 各阶段均可产生失败。所有指标均为 per-socket, 可通过 CLI 按链路查询。

#### 1.3.1 接收流程与失败点

```
应用层 readv()
  |
  |-- Poll 阶段 -- PollRx()
  |     |-- GetAndAckEvent() -- 获取并确认 CQ 事件           [可失败: get_event_fail]
  |     |-- GetQbuf() -> umq_poll() -- 从 UMQ 拉取 buf        [可失败: poll_fail]
  |     |     +-- UmqPollAndRefillRx()
  |     |           |-- umq_buf_alloc() -- 分配 refill buf    [可失败: refill_alloc_fail]
  |     |           +-- umq_post() -- 回填 RX 缓冲            [可失败: refill_post_fail]
  |     +-- 遍历 buf[], 按 status 分发:
  |           |-- status == 0 -> 正常数据
  |           |-- status >= UMQ_FAKE_BUF_FC_UPDATE -> 流控消息 [见 CQE 指标]
  |           +-- status != 0 (其他错误)                      [见 CQE 指标]
  |
  |-- 数据提取阶段 -- RxDataSet()
  |     |-- DataToBlock() -> nullptr -- 定位 block 失败        [可失败: dataset_no_block]
  |     |-- CutAndInsertAfter() == 0 -- 无数据可取
  |     |     |-- flow_control_failed_ 置位 -> EIO            [可失败: flow_ctrl_failed]
  |     |     |-- RearmRxInterrupt() 失败 -> EIO              [可失败: rearm_fail]
  |     |     +-- recv(MSG_PEEK) == 0 -> 对端 TCP 关闭        [可失败: peer_closed]
  |     +-- 正常返回
  |
  +-- 重武装阶段 -- RearmRxInterrupt() (非 POOL 模式)
        +-- umq_rearm_interrupt() -- 重新注册 RX 中断          [可失败: rearm_fail]
```

#### 1.3.2 Poll 阶段指标 (umq_poll / refill 失败, 5 桶)

| 指标 | 说明 |
|------|------|
| rx.get_event_fail | `umq_get_cq_event` 失败 — 本端 CQ 事件获取异常 |
| rx.poll_fail | `umq_poll` 返回负值 — 本端从 UMQ 拉取数据失败 |
| rx.refill_alloc_fail | `umq_buf_alloc` 返回 nullptr — refill 缓冲分配失败, 本端内存不足 |
| rx.refill_post_fail | `umq_post` (refill) 失败 — 回填 RX 缓冲到 UMQ 失败, 本端或对端问题 |
| rx.qbuf_pop_fail | 共享 JFR 模式下 `GetAndPopQbuf` 失败 — 本端 RX 队列异常 |

#### 1.3.3 CQE 处理阶段指标 (RX buf status 异常, 6 桶)

| 指标 | 说明 |
|------|------|
| rxe.fc | 流控错误 (`UMQ_FAKE_BUF_FC_ERR` / `FC_ERR_FATAL` / `FC_UPDATE`) — 跨节点流控失败或对端流控回复, 触发异步关闭 |
| rxe.remote | 对端错误 (`REM_RESP_LEN` / `UNSUPPORTED_REQ` / `OPERATION` / `ACCESS_ABORT`) — 对端协议错误 |
| rxe.local | 本端错误 (`LOC_LEN` / `OPERATION` / `ACCESS`) — 本端接收异常 |
| rxe.ack_timeout | 对端未回 ACK (`UMQ_BUF_ACK_TIMEOUT_ERR`) — 跨节点网络丢包或对端宕机 |
| rxe.rnr | 对端 RQ 不足 (`UMQ_BUF_RNR_RETRY_CNT_EXC_ERR`) — 对端接收能力不够 |
| rxe.other | 其他 (`UNSUPPORTED_OPCODE` / `FLUSH` / `SUSPEND` / `POISON` / 未知 status) |

#### 1.3.4 数据提取阶段指标 (RxDataSet 失败, 4 桶)

| 指标 | 说明 |
|------|------|
| rx.dataset_no_block | `DataToBlock` 返回 nullptr — buf_data 定位 block 失败, 本端异常 |
| rx.flow_ctrl_failed | `flow_control_failed_` 标记置位 — 前序 CQE 流控错误导致的 EIO |
| rx.rearm_fail | `RearmRxInterrupt` 失败 — `umq_rearm_interrupt` 返回负值, 本端中断注册异常 |
| rx.peer_closed | `recv(MSG_PEEK)` 返回 0 — 对端 TCP 连接已关闭, UB 链路无数据 |

#### 1.3.5 命令行展示

```bash
ubstat rxstat -p <pid>        # 单次查询
ubstat rxstat -p <pid> -w     # 持续刷新 (每秒)
```

per-socket 指标输出 (每行一条链路, 前几列为标识信息, 后面为统计指标):

```
CLI RX STATISTICS MONITOR

SocketFd | get_event_fail | poll_fail | refill_alloc_fail | refill_post_fail | qbuf_pop_fail | rxe_fc | rxe_remote | rxe_local | rxe_ack_timeout | rxe_rnr | rxe_other | dataset_no_block | flow_ctrl_failed | rearm_fail | peer_closed
5        | 0              | 0         | 0                 | 0                | 0             | 1      | 0          | 0         | 0               | 0       | 0         | 0                | 0                | 0          | 1
8        | 0              | 0         | 0                 | 0                | 0             | 0      | 0          | 0         | 0               | 0       | 0         | 0                | 0                | 0          | 0
12       | 0              | 0         | 0                 | 0                | 0             | 0      | 2          | 0         | 1               | 0       | 0         | 0                | 0                | 0          | 0
```

> 值为 0 的列显示为灰色; 错误桶非 0 时显示红色。

### 1.4 后台自动导出

三种统计 (StatsMgr / TxStatReporter / RxStatReporter) 均支持后台自动导出, 导出内容与 CLI 显示相同。默认启用导出, 导出到 `UBS_STAT_EXPORT_PATH` 指定目录; 将路径设为空可关闭导出。

#### 配置项

| 配置项 | 说明 | 默认值 | 范围 |
|--------|------|--------|------|
| `UBS_STAT_EXPORT_PATH` | 导出目录路径, 留空则不导出 | `/tmp/ubsocket/statistics` | 合法目录路径 |
| `UBS_STAT_EXPORT_INTERVAL` | 导出周期 (秒) | 10 | 1 ~ 3600 |
| `UBS_STAT_EXPORT_COPIES` | 保留副本数, 超过后轮转删除最旧文件 | 3 | 1 ~ 10 |

#### 导出行为

- **触发**: 后台线程按 `UBS_STAT_EXPORT_INTERVAL` 周期触发, 每次导出三类统计的完整快照
- **文件**: 每次导出在 `UBS_STAT_EXPORT_PATH` 下生成 3 个文件:
  - `<pid>_stat_<timestamp>.txt` — StatsMgr (全局指标 + per-socket 指标)
  - `<pid>_txstat_<timestamp>.txt` — TxStatReporter (per-socket TX 错误桶)
  - `<pid>_rxstat_<timestamp>.txt` — RxStatReporter (per-socket RX 错误桶)
- **内容**: 与 CLI 输出格式一致 (文本表格, 含全局汇总行 + per-socket 行)
- **轮转**: 目录内保留最近 `UBS_STAT_EXPORT_COPIES` 轮文件, 超出时删除最旧的一轮 (3 个文件为 1 轮)
- **退出**: 进程退出时执行最后一次导出

#### 示例

```bash
# 启用导出, 周期 30 秒, 保留 5 副本
export UBS_STAT_EXPORT_PATH=/var/log/ubsocket_stats
export UBS_STAT_EXPORT_INTERVAL=30
export UBS_STAT_EXPORT_COPIES=5
```

导出目录内容:

```
/var/log/ubsocket_stats/
  12345_stat_1724040000.txt       # StatsMgr 快照
  12345_txstat_1724040000.txt     # TxStatReporter 快照
  12345_rxstat_1724040000.txt     # RxStatReporter 快照
  12345_stat_1724040030.txt       # 下一轮
  12345_txstat_1724040030.txt
  12345_rxstat_1724040030.txt
  ...                              # 保留最近 5 轮 (15 个文件)
```

---

## 2. 详细分析

### 2.1 StatsMgr — 基础流量计数

**核心文件**: `profiling/statistics/statistics_statsmgr.h:108-323`

#### 2.1.1 统计项定义

StatsMgr 维护两类计数: **全局静态计数** (进程级) 和 **per-socket Recorder 数组** (链路级)。

**全局静态计数** (`statistics_statsmgr.h:142-150`):

```cpp
inline static std::atomic<uint32_t> mConnCount{0};           // 总连接数
inline static std::atomic<uint32_t> mActiveConnCount{0};     // 主动连接数 (client)
inline static std::atomic<uint32_t> mReTxCount{0};           // 重传计数 (来自 UMQ tp perf)
```

> 连接数上限为 `RPC_ADPT_FD_MAX=8192`, 重传计数同理, uint32 (上限 42 亿) 足够。与 `CLIDataHeader` 中 `connNum` / `activeConn` / `reTxCount` 的 `uint32_t` 类型匹配, 消除隐式截断。

> 原有 `mRxPacketCount` / `mTxPacketCount` / `mRxByteCount` / `mTxByteCount` / `mTxErrorPacketCount` / `mTxLostPacketCount` 6 个全局 atomic 已删除 — 它们仅在 JSON 落盘 (`OutputAllStats`) 中使用, 不在 CLI 输出中。per-socket 的收发数据由 Recorder 提供, 不依赖这些全局变量。

**Per-socket Recorder** (`statistics_statsmgr.h`):

```cpp
// 指针惰性分配: UBS_STAT_ENABLE=on (默认) 时在 socket 构造时 new, 否则 nullptr
std::unique_ptr<std::array<Recorder, TRACE_STATE_TYPE_MAX>> m_recorder_vec;
```

每个 `SocketBase` 对象内嵌一个 `StatsMgr stats_mgr_` (`ubsocket_socket.h`)。统计未开启时 `m_recorder_vec` 为 `nullptr`, **不占用 per-socket 内存**; 开启时分配 6 槽 `Recorder` 数组 (堆分配, 每槽 1 个 `uint64_t m_cnt`)。

`UpdateTraceStats` 更新 per-socket Recorder:

```cpp
ALWAYS_INLINE void UpdateTraceStats(enum trace_stats_type type, uint32_t value)
{
    if (m_recorder_vec == nullptr) return;   // 统计未开启, no-op
    switch (type) {
        case RX_PACKET_COUNT:
            (*m_recorder_vec)[type].Update(value);   // per-socket
            break;
        case CONN_COUNT:
            mConnCount.fetch_add(value, std::memory_order_relaxed);  // 全局 (仅连接计数)
            break;
        // ... 其他 case 同理
    }
}
```

> 连接计数 (`CONN_COUNT` / `ACTIVE_OPEN_COUNT`) 同时更新全局 atomic 和 per-socket Recorder; 收发计数 (`RX_PACKET_COUNT` / `TX_PACKET_COUNT` / `RX_BYTE_COUNT` / `TX_BYTE_COUNT`) 仅更新 per-socket Recorder, 不再更新全局 atomic。

#### 2.1.2 统计采集位置 (全量调用点)

以下按数据流方向列出所有采集位置:

##### 连接生命周期

| 采集位置 | 文件:行 | 统计项 | 触发时机 |
|---------|---------|--------|---------|
| `Connector::Connect` 成功后 | `ubsocket_socket_connector.cpp:75-76` | `CONN_COUNT +1`, `ACTIVE_OPEN_COUNT +1` | client 建链成功 |
| `Acceptor::Accept` 成功后 | `ubsocket_socket_acceptor.cpp:328` | `CONN_COUNT +1` | server 接受连接 |
| `SocketBase::~SocketBase` | `ubsocket_socket.h:47-49` | `SubMConnCount`, `SubMActiveConnCount` | socket 析构 |
| `Connector::~Connector` | `ubsocket_socket_connector.cpp:89-90` | `SubMConnCount`, `SubMActiveConnCount` | connector 析构 |
| `Acceptor` 释放 socket | `ubsocket_socket_acceptor.cpp:388` | `SubMConnCount` | acceptor 回收 |

##### TX 发送方向

| 采集位置 | 文件:行 | 统计项 | 触发时机 |
|---------|---------|--------|---------|
| `DataTx::WriteV` 返回后 | `ubsocket_data_tx.cpp:137` | `TX_BYTE_COUNT += tx_total_len` | writev 成功后 |
| `UmqTxOps::PostSend` 全部成功 | `umq_data_tx_ops.cpp:160` | `TX_PACKET_COUNT += batch` | umq_post 返回 0 |
| `UmqTxOps::PostSend` 部分成功 | `umq_data_tx_ops.cpp:282` | `TX_PACKET_COUNT += buf_num` | umq_post 部分成功, 按 bad_qbuf 之后的成功数量 |

> **注意**: `TX_BYTE_COUNT` 在 `DataTx::WriteV` (核心层) 采集; `TX_PACKET_COUNT` 在 `UmqTxOps::PostSend` (UMQ 实现层) 采集，两者可能不在同一次调用中累加 (如 PostSend 内 batch > 1 时 packet count 按 batch 累加, byte count 在外层按返回值累加)。

##### RX 接收方向

| 采集位置 | 文件:行 | 统计项 | 触发时机 |
|---------|---------|--------|---------|
| `DataRx::ReadV` 返回后 | `ubsocket_data_rx.cpp:132` | `RX_BYTE_COUNT += rx_total_len` | readv 成功后 |
| `UmqRxOps` 处理每个 buf | `umq_data_rx_ops.cpp:97` | `RX_PACKET_COUNT +1` | poll_rx 返回 buf, status == UMQ_BUF_SUCCESS |

> **RX_PACKET_COUNT 逐包计数**: 在 `umq_data_rx_ops.cpp:97`，遍历 poll_rx 返回的 buf 数组, 每个成功 buf `+1`。流控消息 (status >= UMQ_FAKE_BUF_FC_UPDATE) 和错误 buf 不计数。

##### 重传计数 (UMQ tp perf 查询)

| 采集位置 | 文件:行 | 统计项 | 触发时机 |
|---------|---------|--------|---------|
| `GlobalStatsMgr::ProcessEpollEvents` | `statistics.h:970` | `UpdateReTxCount` | 每个 epoll 周期 |
| `PrintStatsMgr::ProcessStats` | `ubsocket_print_stats_mgr.h:54` | `UpdateReTxCount` | 每个统计周期 (默认 UBS_TRACE_TIME) |

`UpdateReTxCount` (`statistics.cpp:56-91`) 通过 `umq_stats_tp_perf_info_get` 从 UMQ 传输层查询 `retry_count` 字符串并解析为数值, 写入 `mReTxCount`。这是**唯一从 UMQ 底层反向获取的统计**，反映跨节点链路质量。

#### 2.1.3 统计输出

**CLI 查询** (`statistics.h:458-494` `ProcessStatRequest`): 遍历 `ArraySet<Socket>`，对每个 UmqSocket 调用 `GetSocketCLIData` (`statistics_statsmgr.h:306-317`)，读取 per-socket Recorder 的 `GetCnt()`，填充 `CLISocketData` 结构。全局计数 (`mConnCount` / `mActiveConnCount` / `mReTxCount`) 填入 `CLIDataHeader`。

**JSON 落盘** (`statistics_statsmgr.h:168-216` `OutputAllStats`): 由 `PrintStatsMgr` 后台线程周期调用，仅输出全局连接计数:

```json
{"timeStamp":"2026-08-19 10:30:00","pid":"12345","trafficRecords":{
  "totalConnections":100,"activeConnections":50,"reTxCount":3}}
```

> 原 JSON 中的 `sendPackets` / `receivePackets` / `sendBytes` / `receiveBytes` / `errorPackets` / `lostPackets` 字段已删除 — 对应的全局 atomic 已移除, 收发数据仅通过 CLI per-socket 查询获取。

#### 2.1.4 跨节点诊断场景

```
Node A Send Packets(fd=5) = 1000000    Node B Recv Packets(fd=5) = 999998
                        ↕ 差值 = 2, 跨节点丢失
Node A reTxCount = 3                    Node B reTxCount = 0
                        ↕ A 端重传, 链路质量问题在 A→B 方向
```

---

### 2.2 TxStatReporter — TX 方向流控定界统计 (per-socket)

**核心文件**:
- `profiling/statistics/tx_stat_defs.h` — 枚举与桶名
- `profiling/statistics/tx_stat_block.h` — per-socket 计数 + 热路径宏
- `profiling/statistics/tx_stat_block.cpp` — per-socket 变量定义 + 聚合
- `profiling/statistics/tx_stat_reporter.h` / `.cpp` — CLI 查询响应
- `cli/cli_message.h` — `CLITxStatData` 结构体
- `cli/cli_terminal_display.cpp` — `DisplayTxStatInfo()` 输出

#### 2.2.1 设计目标

专门定位**发送方向的失败原因**，回答两个问题:
- **A) 提交侧**: `umq_post` 为什么失败？(信用不足 / 缓冲耗尽 / 超时 / 流控)
- **B) 完成侧**: 发送完成事件 (TX CQE) 为什么异常？(对端 RNR / ACK 超时 / 远端错误)

与原全局统计不同, 改为 **per-socket** 统计 — 每条链路独立维护 15 个错误桶, 通过 CLI `ubstat txstat` 按链路查询。

#### 2.2.2 错误桶定义

**埋点 A — umq_post 失败** (`tx_stat_defs.h:34-49`, 9 桶):

| 枚举值 | 桶名 | 诊断意义 | 跨节点相关 |
|--------|------|---------|-----------|
| `POST_ERR_EAGAIN_ALL` | `eagain_all` | 流控 credit 不足, 全部失败 | 对端未及时回复 credit |
| `POST_ERR_EAGAIN_PART` | `eagain_part` | 流控 credit 不足, 部分失败 | 对端 credit 跟不上 |
| `POST_ERR_ENOBUFS_ALL` | `enobufs_all` | qbuf 池耗尽, 全失败 | 本端问题 |
| `POST_ERR_ENOBUFS_PART` | `enobufs_part` | qbuf 池耗尽, 部分失败 | 本端问题 |
| `POST_ERR_EMLINK` | `emlink` | 无可用 jetty, 已入 TpWaitQueue | 本端连接问题 |
| `POST_ERR_ETIMEDOUT` | `timeout` | **等对端授信回复超时 (默认 1s)** | **跨节点: 对端无响应** |
| `POST_ERR_EFLOWCTL` | `eflowctl` | 流控失败 (FATAL/EAGAIN) | 跨节点流控 |
| `POST_ERR_NO_BADQBUF` | `no_badqbuf` | umq_post 返回错误但无 bad_qbuf | 本端异常分支 |
| `POST_ERR_OTHER` | `other` | 其他 (flagEIO 分支) | — |

**埋点 B — TX CQE 完成异常** (`tx_stat_defs.h:52-63`, 6 桶):

| 枚举值 | 桶名 | 对应 buf->status | 跨节点相关 |
|--------|------|-----------------|-----------|
| `CQE_ERR_RNR` | `rnr` | `UMQ_BUF_RNR_RETRY_CNT_EXC_ERR` | **对端 RQ 不足** |
| `CQE_ERR_ACK_TIMEOUT` | `ack_timeout` | `UMQ_BUF_ACK_TIMEOUT_ERR` | **对端未回 ACK** |
| `CQE_ERR_FC` | `fc` | `UMQ_FAKE_BUF_FC_ERR` | 流控失败 |
| `CQE_ERR_REMOTE` | `remote` | `REM_RESP_LEN / UNSUPPORTED_REQ / OPERATION / ACCESS_ABORT` | **对端协议错误** |
| `CQE_ERR_LOCAL` | `local` | `LOC_LEN / OPERATION / ACCESS` | 本端错误 |
| `CQE_ERR_OTHER` | `other` | unsupported opcode / flush / suspend / poison / 未知 | — |

#### 2.2.3 per-socket 计数与热路径宏

**per-socket 计数器** — 挂在 `UmqTxOps` 上, 指针惰性分配:

```cpp
struct TxStatCounters {
    volatile uint32_t post_err[POST_ERR_MAX];   // 9 个 post 失败桶
    volatile uint32_t cqe_err[CQE_ERR_MAX];     // 6 个 CQE 异常桶
};

// UmqTxOps 成员: 统计未开启时为 nullptr, 不占用 per-socket 内存
std::unique_ptr<TxStatCounters> tx_stat_counters_;
```

> 统计未开启时 `tx_stat_counters_` 为 `nullptr`, **不占用 per-socket 内存**; 开启时在 `UmqTxOps` 构造时 `new` 分配。`volatile` 而非 `std::atomic` — 并发 `++` 在多核下可能丢更新, 但本统计只看**错误趋势**, 不需要精确计数。

**热路径宏** — per-socket, 含 nullptr 守卫:

```cpp
// post 失败: 若 tx_stat_counters_ 非空则 post_err[k]++
#define UMQ_POST_ERR_ADD(sock, k)    // 1 次 nullptr 判断 + 1 次 volatile ++
// CQE 异常: 若 tx_stat_counters_ 非空则 cqe_err[k]++
#define UMQ_CQE_ERR_ADD(sock, k)     // 1 次 nullptr 判断 + 1 次 volatile ++
```

> 统计未开启时, 宏内部 `tx_stat_counters_ == nullptr` 短路返回, **零开销**。原 `UMQ_POST_OK_ADD()` 宏取消 — 不再统计 post 成功数, 只关注错误桶。

#### 2.2.4 统计采集位置 (全量调用点)

##### 埋点 A — umq_post 提交侧

全部位于 `UmqTxOps::PostSend` 函数中 (`umq_data_tx_ops.cpp:148-306`), 在调用 `UmqApi::umq_post()` 之后按返回值分支。`PostSend` 函数签名带 `SocketPtr sock`, 直接可用:

```
umq_data_tx_ops.cpp : PostSend(sock)
    |
    +-- line 151: int ret = UmqApi::umq_post(...)
    |
    +-- ret == UMQ_SUCCESS (line 152-168)
    |   (无计数 — 不统计 post 成功)
    |
    +-- bad_qbuf != nullptr (line 169-306)
    |   |
    |   +-- errno == EAGAIN (line 174-206)
    |   |   +-- all_failed == true
    |   |   |   +-- line 191: UMQ_POST_ERR_ADD(sock, POST_ERR_EAGAIN_ALL)
    |   |   +-- all_failed == false
    |   |       +-- line 194: UMQ_POST_ERR_ADD(sock, POST_ERR_EAGAIN_PART)
    |   |
    |   +-- errno == ETIMEDOUT (line 207-211)
    |   |   +-- line 208: UMQ_POST_ERR_ADD(sock, POST_ERR_ETIMEDOUT)
    |   |
    |   +-- ret == -UMQ_ERR_EFLOWCTL* (line 212-215)
    |   |   +-- line 213: UMQ_POST_ERR_ADD(sock, POST_ERR_EFLOWCTL)
    |   |
    |   +-- errno == EMLINK (line 216-227)
    |   |   +-- line 217: UMQ_POST_ERR_ADD(sock, POST_ERR_EMLINK)
    |   |
    |   +-- errno == ENOBUFS (line 228-244)
    |   |   +-- all_failed == true
    |   |   |   +-- line 234: UMQ_POST_ERR_ADD(sock, POST_ERR_ENOBUFS_ALL)
    |   |   +-- all_failed == false
    |   |       +-- line 243: UMQ_POST_ERR_ADD(sock, POST_ERR_ENOBUFS_PART)
    |   |
    |   +-- else (line 245-252)
    |       +-- line 250: UMQ_POST_ERR_ADD(sock, POST_ERR_OTHER)
    |
    +-- bad_qbuf == nullptr (line 297-306)
        +-- line 300: UMQ_POST_ERR_ADD(sock, POST_ERR_NO_BADQBUF)
```

> **改动**: 原宏无参 `UMQ_POST_ERR_ADD(k)` 改为 `UMQ_POST_ERR_ADD(sock, k)`, 在宏内部通过 `sock` 获取 `TxStatCounters`。原 `UMQ_POST_OK_ADD()` 取消。所有调用点已天然持有 `sock` 参数, 无需额外传参。

##### 埋点 B — TX CQE 完成异常

采集点位于 `UmqTxHelper::LogTxCqeErrorMsg` (`umq_tx_helper.cpp:252-279`)。原函数只收 `umq_buf_t *buf`, 需增加 socket 上下文:

```
umq_tx_helper.cpp : LogTxCqeErrorMsg(buf, sock)   <- 新增 sock 参数
    |
    +-- line 254: bufStatus = buf->status
    |
    +-- line 262: if (bufStatus == UMQ_BUF_SUCCESS) return
    |
    +-- line 266-278: switch (bufStatus) -> 映射到 CqeErr 桶 (不变)
    |   +-- UMQ_BUF_RNR_RETRY_CNT_EXC_ERR  -> CQE_ERR_RNR
    |   +-- UMQ_BUF_ACK_TIMEOUT_ERR        -> CQE_ERR_ACK_TIMEOUT
    |   +-- UMQ_FAKE_BUF_FC_ERR            -> CQE_ERR_FC
    |   +-- UMQ_BUF_REM_*_ERR              -> CQE_ERR_REMOTE
    |   +-- UMQ_BUF_LOC_*_ERR              -> CQE_ERR_LOCAL
    |   +-- default                        -> CQE_ERR_OTHER
    |
    +-- line 279: UMQ_CQE_ERR_ADD(sock, cqe_bucket)   <- 改为 per-socket
```

**调用链与 socket 上下文传递**:

```
TxCqePoller::Run()
  -> PollUmqTxInternal(poll_args)
       |-- poll_args.sock 非空时: 直接传入
       |-- poll_args.sock 为空时: 从 buf_pro->umq_ctx 提取 fd
       |    -> ArraySet<Socket>::GetInstance().GetItem(fd) 反查 sock
       |    (已有代码在 umq_tx_helper.cpp:118 做了同样的 fd 提取)
       |
       +-- buf[i]->status != 0 时:
            -> HandleTxCqeError(buf, sock)   <- 新增 sock 参数
                 -> LogTxCqeErrorMsg(buf, sock)
                      -> UMQ_CQE_ERR_ADD(sock, cqe_bucket)
```

> **边界处理**: 若 `qbuf_ext == nullptr` 无法提取 fd, 或 `ArraySet::GetItem(fd)` 返回空 (socket 已释放), 则跳过 per-socket 计数, 不影响其他逻辑。

#### 2.2.5 CLI 查询响应

**CLI 命令**: `ubstat txstat -p <pid>`

**响应流程**: `GlobalStatsMgr::ProcessTxStatRequest()` 遍历 `ArraySet<Socket>`, 对每个 UmqSocket 读取其 `UmqTxOps::tx_stat_counters_`, 填充 `CLITxStatData` 结构:

```cpp
struct CLITxStatData {
    uint64_t socketId;
    uint32_t post_err[POST_ERR_MAX];         // 9 个 post 失败桶
    uint32_t cqe_err[CQE_ERR_MAX];           // 6 个 CQE 异常桶
};
```

**终端输出**: `TerminalDisplay::DisplayTxStatInfo()` 按 per-socket 行输出, 字段对齐 + 着色规则同 stat 命令。

#### 2.2.6 跨节点诊断场景

| 症状 | 检查 | 结论 |
|------|------|------|
| A→B 延迟高 | A 端 fd=5 的 `cqe_ack_timeout > 0` | 跨节点网络丢包或 B 端宕机, 问题在 fd=5 这条链路 |
| A→B 吞吐低 | A 端 fd=5 的 `eagain_all` 持续增长 | B 端 credit 回复跟不上, 仅影响 fd=5 |
| A→B 偶发失败 | A 端 fd=5 的 `timeout > 0` | B 端 credit 回复超时 (1s), B 端负载高 |
| A→B 连接异常 | A 端 fd=5 的 `cqe_rnr` 持续增长 | B 端 RQ 不足, 接收能力不够 |
| A→B 协议错误 | A 端 fd=5 的 `cqe_remote > 0` | B 端协议错误 (resp_len / unsupported / access_abort) |
| 本端问题 | A 端 fd=5 的 `cqe_local > 0` 或 `enobufs_all > 0` | 本端 buffer / 长度 / 权限问题 |

**两端对比**: A 端 TX-STAT 看每条链路发送方向失败, B 端 TX-STAT 看其向 A 发送的失败, 按 fd 对比可定位是哪条链路、哪个方向的问题。

---

### 2.3 RxStatReporter — RX 方向流控定界统计 (per-socket)

**核心文件**:
- `profiling/statistics/rx_stat_defs.h` — 枚举与桶名
- `profiling/statistics/rx_stat_block.h` — per-socket 计数 + 热路径宏
- `profiling/statistics/rx_stat_block.cpp` — per-socket 变量定义 + 聚合
- `profiling/statistics/rx_stat_reporter.h` / `.cpp` — CLI 查询响应
- `cli/cli_message.h` — `CLIRxStatData` 结构体
- `cli/cli_terminal_display.cpp` — `DisplayRxStatInfo()` 输出

#### 2.3.1 设计目标

定位**接收方向的失败原因**, 覆盖 Poll / CQE 处理 / 数据提取三个阶段, 共 15 个错误桶。与 TxStatReporter 对称, 同为 **per-socket** 统计, 通过 CLI `ubstat rxstat` 按链路查询。

#### 2.3.2 错误桶定义

**Poll 阶段** (`rx_stat_defs.h`, 5 桶):

| 枚举值 | 桶名 | 诊断意义 | 跨节点相关 |
|--------|------|---------|-----------|
| `RX_POLL_GET_EVENT_FAIL` | `get_event_fail` | `umq_get_cq_event` 失败 | 本端 CQ 异常 |
| `RX_POLL_FAIL` | `poll_fail` | `umq_poll` 返回负值 | 本端拉取失败 |
| `RX_REFILL_ALLOC_FAIL` | `refill_alloc_fail` | `umq_buf_alloc` 返回 nullptr | 本端内存不足 |
| `RX_REFILL_POST_FAIL` | `refill_post_fail` | `umq_post` (refill) 失败 | 本端或对端 |
| `RX_QBUF_POP_FAIL` | `qbuf_pop_fail` | `GetAndPopQbuf` 失败 (共享 JFR) | 本端 RX 队列异常 |

**CQE 处理阶段** (`rx_stat_defs.h`, 6 桶):

| 枚举值 | 桶名 | 对应 buf->status | 跨节点相关 |
|--------|------|-----------------|-----------|
| `RXCQE_FC` | `fc` | `UMQ_FAKE_BUF_FC_ERR` / `FC_ERR_FATAL` / `FC_UPDATE` | **跨节点流控失败** |
| `RXCQE_REMOTE` | `remote` | `REM_RESP_LEN / UNSUPPORTED_REQ / OPERATION / ACCESS_ABORT` | **对端协议错误** |
| `RXCQE_LOCAL` | `local` | `LOC_LEN / OPERATION / ACCESS` | 本端错误 |
| `RXCQE_ACK_TIMEOUT` | `ack_timeout` | `UMQ_BUF_ACK_TIMEOUT_ERR` | **对端未回 ACK** |
| `RXCQE_RNR` | `rnr` | `UMQ_BUF_RNR_RETRY_CNT_EXC_ERR` | **对端 RQ 不足** |
| `RXCQE_OTHER` | `other` | unsupported opcode / flush / suspend / poison / 未知 | — |

**数据提取阶段** (`rx_stat_defs.h`, 4 桶):

| 枚举值 | 桶名 | 诊断意义 | 跨节点相关 |
|--------|------|---------|-----------|
| `RX_DATASET_NO_BLOCK` | `dataset_no_block` | `DataToBlock` 返回 nullptr | 本端异常 |
| `RX_FLOW_CTRL_FAILED` | `flow_ctrl_failed` | `flow_control_failed_` 置位 | 跨节点流控 |
| `RX_REARM_FAIL` | `rearm_fail` | `RearmRxInterrupt` 失败 | 本端中断异常 |
| `RX_PEER_CLOSED` | `peer_closed` | `recv(MSG_PEEK)` 返回 0 | **对端 TCP 关闭** |

#### 2.3.3 per-socket 计数与热路径宏

**per-socket 计数器** — 挂在 `UmqRxOps` 上, 指针惰性分配:

```cpp
struct RxStatCounters {
    volatile uint32_t poll_err[RX_POLL_ERR_MAX];            // 5 个 poll 失败桶
    volatile uint32_t cqe_err[RXCQE_ERR_MAX];               // 6 个 CQE 异常桶
    volatile uint32_t dataset_err[RX_DATASET_ERR_MAX];      // 4 个数据提取失败桶
};

// UmqRxOps 成员: 统计未开启时为 nullptr, 不占用 per-socket 内存
std::unique_ptr<RxStatCounters> rx_stat_counters_;
```

> 统计未开启时 `rx_stat_counters_` 为 `nullptr`, **不占用 per-socket 内存**; 开启时在 `UmqRxOps` 构造时 `new` 分配。

**热路径宏** — 含 nullptr 守卫:

```cpp
#define RX_POLL_ERR_ADD(sock, k)      // 1 次 nullptr 判断 + 1 次 volatile ++
#define RX_CQE_ERR_ADD(sock, k)       // 1 次 nullptr 判断 + 1 次 volatile ++
#define RX_DATASET_ERR_ADD(sock, k)   // 1 次 nullptr 判断 + 1 次 volatile ++
```

> 统计未开启时, 宏内部 `rx_stat_counters_ == nullptr` 短路返回, **零开销**。不统计 poll_total/poll_ok/recv_total/recv_ok — 只关注错误桶, 与 TxStatReporter 对称。

#### 2.3.4 统计采集位置 (全量调用点)

##### 埋点 A — Poll 阶段

全部位于 `UmqRxOps::PollRx` (`umq_data_rx_ops.cpp:22-107`) 及其内部函数。`PollRx` 函数签名带 `SocketPtr sock`, `UmqRxOps` 的 `fd_` / `local_umqh_` 成员也可用:

```
umq_data_rx_ops.cpp : PollRx(sock)
    |
    +-- GetAndAckEvent() 失败 (line 26-31)
    |   +-- RX_POLL_ERR_ADD(sock, RX_POLL_GET_EVENT_FAIL)
    |
    +-- GetQbuf(sock, buf, max) 失败 (line 39-49)
    |   +-- 共享 JFR: GetAndPopQbuf < 0
    |   |   +-- RX_POLL_ERR_ADD(sock, RX_QBUF_POP_FAIL)     [umq_data_rx_ops.cpp:125-126]
    |   +-- 非共享 JFR: UmqPollAndRefillRx < 0
    |       +-- umq_poll < 0
    |       |   +-- RX_POLL_ERR_ADD(sock, RX_POLL_FAIL)      [umq_data_rx_ops.cpp:140-147]
    |       +-- umq_buf_alloc == nullptr (refill)
    |       |   +-- RX_POLL_ERR_ADD(sock, RX_REFILL_ALLOC_FAIL) [umq_data_rx_ops.cpp:183-184]
    |       +-- umq_post (refill) 失败
    |           +-- RX_POLL_ERR_ADD(sock, RX_REFILL_POST_FAIL)  [umq_data_rx_ops.cpp:175-182]
    |
    +-- 遍历 buf[], 按 status 分发 (line 55-104)
        +-- status == 0: (无计数 — 不统计正常接收)
        +-- status >= UMQ_FAKE_BUF_FC_UPDATE:
        |   +-- FC_UPDATE: RX_CQE_ERR_ADD(sock, RXCQE_FC)
        |   +-- FC_ERR / FC_ERR_FATAL: HandleErrorRxCqe(buf) 内部按 status 映射 RXCQE_FC
        |   +-- 其他: RX_CQE_ERR_ADD(sock, RXCQE_OTHER)
        +-- status != 0 (其他错误):
            +-- HandleErrorRxCqe(buf) 内部按 status 映射:
                +-- REM_*  -> RXCQE_REMOTE
                +-- LOC_*  -> RXCQE_LOCAL
                +-- ACK_TIMEOUT -> RXCQE_ACK_TIMEOUT
                +-- RNR    -> RXCQE_RNR
                +-- 其他   -> RXCQE_OTHER
```

> **HandleErrorRxCqe 改动**: 原 `HandleErrorRxCqe(umq_buf_t *buf)` 无 sock 参数, 需改为 `HandleErrorRxCqe(umq_buf_t *buf, SocketPtr sock)` (或通过 `UmqRxOps::fd_` + `ArraySet::GetItem` 反查)。`PollRx` 已持有 `sock`, 直接传入。

##### 埋点 B — 数据提取阶段

位于 `DataRxOps::RxDataSet` (`ubsocket_data_rx.cpp:130-192`)。`RxDataSet` 通过 `fd_` 成员可关联回 socket:

```
ubsocket_data_rx.cpp : RxDataSet(buf, size)
    |
    +-- DataToBlock() == nullptr (line 132-137)
    |   +-- RX_DATASET_ERR_ADD(sock, RX_DATASET_NO_BLOCK)
    |
    +-- CutAndInsertAfter() == 0 (line 138-186)
    |   +-- flow_control_failed_ 置位 (line 156-161)
    |   |   +-- RX_DATASET_ERR_ADD(sock, RX_FLOW_CTRL_FAILED)
    |   +-- RearmRxInterrupt() < 0 (line 163-168)
    |   |   +-- RX_DATASET_ERR_ADD(sock, RX_REARM_FAIL)
    |   +-- recv(MSG_PEEK) == 0 (line 173-181)
    |   |   +-- RX_DATASET_ERR_ADD(sock, RX_PEER_CLOSED)
    |
    +-- 正常返回: 无计数
```

> **sock 获取方式**: `RxDataSet` 是 `DataRxOps` 的方法, `DataRxOps::fd_` 成员标识 socket。可通过 `ArraySet<Socket>::GetInstance().GetItem(fd_)` 反查 `SocketPtr`, 或在 `DataRx::ReadV` 调用 `RxDataSet` 时将 `sock` 透传 (推荐, 避免额外 ArraySet 查找)。

#### 2.3.5 CLI 查询响应

**CLI 命令**: `ubstat rxstat -p <pid>`

**响应流程**: `GlobalStatsMgr::ProcessRxStatRequest()` 遍历 `ArraySet<Socket>`, 对每个 UmqSocket 读取其 `UmqRxOps::rx_stat_counters_`, 填充 `CLIRxStatData` 结构:

```cpp
struct CLIRxStatData {
    uint64_t socketId;
    uint32_t poll_err[RX_POLL_ERR_MAX];       // 5 个 poll 失败桶
    uint32_t cqe_err[RXCQE_ERR_MAX];          // 6 个 CQE 异常桶
    uint32_t dataset_err[RX_DATASET_ERR_MAX]; // 4 个数据提取失败桶
};
```

**终端输出**: `TerminalDisplay::DisplayRxStatInfo()` 按 per-socket 行输出, 字段对齐 + 着色规则同 stat 命令。

#### 2.3.6 跨节点诊断场景

| 症状 | 检查 | 结论 |
|------|------|------|
| A→B 数据丢失 | B 端 fd=5 的 `poll_fail > 0` | B 端拉取失败, 本端问题 |
| A→B 对端无响应 | B 端 fd=5 的 `rxe_ack_timeout > 0` | B 端视角: A 端未回 ACK, A 端宕机或网络丢包 |
| A→B 流控频繁 | B 端 fd=5 的 `rxe_fc > 0` | 跨节点流控失败 |
| A→B 对端协议错误 | B 端 fd=5 的 `rxe_remote > 0` | A 端发送的协议格式 B 端不支持 |
| B 端接收异常 | B 端 fd=5 的 `rxe_local > 0` | B 端本端接收错误 |
| 连接断开 | B 端 fd=5 的 `peer_closed > 0` | A 端 TCP 连接已关闭 |

**两端配合**: A 端 TX-STAT 看 A→B 发送失败, B 端 RX-STAT 看对应链路接收失败, 两个视角交叉确认可精确定位问题在 A 端、B 端还是跨节点链路。

---

### 2.4 StatExporter — 后台自动导出

**核心文件**:
- `profiling/statistics/stat_exporter.h` / `.cpp` — 导出器实现
- `profiling/statistics/stat_exporter_defs.h` — 配置项与常量

#### 2.4.1 设计目标

将三种统计 (StatsMgr / TxStatReporter / RxStatReporter) 的完整快照按周期自动导出到文件, 导出内容与 CLI 显示一致, 便于离线分析和跨节点问题回溯。默认导出到 `/tmp/ubsocket/statistics`, 将路径设为空可关闭导出。

#### 2.4.2 配置项

通过环境变量配置, 在 `ubsocket_init()` 时读取并生效:

```cpp
struct StatExportConfig {
    std::string export_path;       // UBS_STAT_EXPORT_PATH, 默认 /tmp/ubsocket/statistics, 空则不导出
    uint32_t interval_sec;         // UBS_STAT_EXPORT_INTERVAL, 默认 10, 范围 1~3600
    uint32_t copies;               // UBS_STAT_EXPORT_COPIES, 默认 3, 范围 1~10
};
```

| 配置项 | 环境变量 | 默认值 | 范围 | 说明 |
|--------|---------|--------|------|------|
| 导出路径 | `UBS_STAT_EXPORT_PATH` | `/tmp/ubsocket/statistics` | 合法目录路径 | 留空则不启用导出 |
| 导出周期 | `UBS_STAT_EXPORT_INTERVAL` | 10 | 1 ~ 3600 | 秒 |
| 保留副本 | `UBS_STAT_EXPORT_COPIES` | 3 | 1 ~ 10 | 每轮 3 个文件, 超出轮转删除最旧 |

**校验逻辑** (`stat_exporter.cpp:Init()`):
- `export_path` 为空 → 不启动导出线程, `IsEnabled()` 返回 false
- `export_path` 非空但目录不存在 → 尝试 `mkdir -p` 创建; 失败则记日志, 不启动
- `interval_sec` < 1 → 钳位为 1; > 3600 → 钳位为 3600
- `copies` < 1 → 钳位为 1; > 10 → 钳位为 10

#### 2.4.3 导出线程

**线程模型**: 复用现有 `PrintStatsMgr` 后台线程 (`ubsocket_print_stats_mgr.h`), 不新增线程。

```
PrintStatsMgr 后台线程
    |
    +-- 每个 interval_sec 周期:
        |
        +-- if (!StatExporter::IsEnabled()) return
        |
        +-- StatExporter::ExportAll(now):
        |   |
        |   +-- ExportStatsMgr(now)     -> <pid>_stat_<timestamp>.txt
        |   |   +-- 遍历 ArraySet<Socket>, 调用 GetSocketCLIData()
        |   |   +-- 格式化为文本表格 (同 CLI stat 输出)
        |   |   +-- 写入文件
        |   |
        |   +-- ExportTxStat(now)       -> <pid>_txstat_<timestamp>.txt
        |   |   +-- 遍历 ArraySet<Socket>, 读取 UmqTxOps::tx_stat_counters_
        |   |   +-- 格式化为文本表格 (同 CLI txstat 输出)
        |   |   +-- 写入文件
        |   |
        |   +-- ExportRxStat(now)       -> <pid>_rxstat_<timestamp>.txt
        |   |   +-- 遍历 ArraySet<Socket>, 读取 UmqRxOps::rx_stat_counters_
        |   |   +-- 格式化为文本表格 (同 CLI rxstat 输出)
        |   |   +-- 写入文件
        |   |
        |   +-- RotateFiles():
        |       +-- 扫描目录, 按 <pid>_* 前缀匹配
        |       +-- 按时间戳排序, 每类保留最近 copies 轮
        |       +-- 删除超出 copies 的最旧文件
        |
        +-- sleep(interval_sec)
```

**退出处理** (`StatExporter::Finalize()`): 进程退出 (`ubsocket_uninit()`) 时执行最后一次导出, 确保最后一批数据落盘。

#### 2.4.4 文件格式

文件命名: `<pid>_<type>_<unix_timestamp>.txt`

- `<pid>`: 进程 ID
- `<type>`: `stat` / `txstat` / `rxstat`
- `<unix_timestamp>`: 导出时刻的 Unix 时间戳 (秒)

文件内容与 CLI 终端输出格式一致 (纯文本表格, 无 ANSI 颜色码):

**`<pid>_stat_<timestamp>.txt`** (StatsMgr):
```
CLI STATISTICS MONITOR

Total Sockets       : 3
Connect Calls       : 100
Active Conns        : 50
ReTx Count          : 3
Pool Total Capacity : 1024
Pool Available Count: 800
Pool In Use Count   : 224

SocketFd | Creation Time        | Remote Ip          | Local Eid                          | Remote Eid                         | Recv Packets | Send Packets | Recv Bytes | Send Bytes
5        | 2026-08-19 10:00:00  | fe80::1234:5678    | 0000:0000:0000:0000:0000:0000:0001 | 0000:0000:0000:0000:0000:0000:0002 | 500000       | 500002       | 52.42M     | 52.42M
...
```

**`<pid>_txstat_<timestamp>.txt`** (TxStatReporter):
```
CLI TX STATISTICS MONITOR

SocketFd | eagain_all | eagain_part | enobufs_all | enobufs_part | emlink | timeout | eflowctl | no_badqbuf | other | cqe_rnr | cqe_ack_timeout | cqe_fc | cqe_remote | cqe_local | cqe_other
5        | 0          | 0           | 0           | 0            | 0      | 0       | 0        | 0          | 0     | 0       | 1               | 0      | 0          | 0         | 0
...
```

**`<pid>_rxstat_<timestamp>.txt`** (RxStatReporter):
```
CLI RX STATISTICS MONITOR

SocketFd | get_event_fail | poll_fail | refill_alloc_fail | refill_post_fail | qbuf_pop_fail | rxe_fc | rxe_remote | rxe_local | rxe_ack_timeout | rxe_rnr | rxe_other | dataset_no_block | flow_ctrl_failed | rearm_fail | peer_closed
5        | 0              | 0         | 0                 | 0                | 0             | 1      | 0          | 0         | 0               | 0       | 0         | 0                | 0                | 0          | 1
...
```

#### 2.4.5 轮转策略

- 每次导出生成 3 个文件 (1 轮)
- 目录内按 `<pid>_*` 前缀匹配, 按时间戳排序
- 每类 (`stat` / `txstat` / `rxstat`) 保留最近 `copies` 轮, 超出的最旧文件删除
- 最大磁盘占用: `copies` × 3 文件 × 单文件大小 (取决于 socket 数量)

**磁盘占用估算** (N=40000, 每行约 200B):
- 单文件 ≈ 40000 × 200B ≈ 8MB
- 3 文件/轮 × 3 轮 (默认) ≈ 72MB 上限

#### 2.4.6 数据采集与 CLI 查询复用

导出器调用与 CLI 响应相同的采集函数, 保证数据一致:

| 导出项 | CLI 命令 | 共用采集函数 | 共用格式化函数 |
|--------|---------|-------------|---------------|
| StatsMgr | `ubstat stat` | `StatsMgr::GetSocketCLIData()` | `TerminalDisplay::PrintHeader()` + `PrintData()` (去除颜色码) |
| TxStatReporter | `ubstat txstat` | `UmqTxOps::GetTxStatCLIData()` | `TerminalDisplay::DisplayTxStatInfo()` (去除颜色码) |
| RxStatReporter | `ubstat rxstat` | `UmqRxOps::GetRxStatCLIData()` | `TerminalDisplay::DisplayRxStatInfo()` (去除颜色码) |

> **格式复用**: CLI 输出中的 ANSI 颜色码 (`\033[...m`) 在导出时通过 `TerminalDisplay` 的 `plain_text` 模式跳过, 输出纯文本表格。

---

## 3. 影响性分析

### 3.1 内存影响

以下从"统计开启"与"统计关闭"两个角度对比, 以 N=40000 (4 万 socket 连接) 为满载场景。统计默认开启, 关闭时 per-socket 计数器为 `nullptr`, 不申请内存。

#### StatsMgr

| 对比项 | 统计未开启 | 统计开启 | 本次调整变化 |
|--------|-----------|---------|-------------|
| 全局内存 | 12B (连接计数 atomic 始终存在) | 12B | -60B (删除 6 个 `atomic<uint64_t>`) |
| per-socket 内存 | 0 (`m_recorder_vec` 为 nullptr) | 56B (6 槽 Recorder, 堆分配) | -16B (删除 2 个空槽, 且改为惰性分配) |
| N=40000 总量 | ≈ 12B | ≈ 2.1MB | 未开启时节省 2.1MB; 开启时节省 640KB |

#### TxStatReporter

| 对比项 | 统计未开启 | 统计开启 | 本次调整变化 |
|--------|-----------|---------|-------------|
| 全局内存 | 0 | 0 | -640B (删除原全局变量) |
| per-socket 内存 | 0 (`tx_stat_counters_` 为 nullptr) | 60B (堆分配) | 从内嵌改为指针惰性分配, 未开启时 0 |
| N=40000 总量 | 0 | ≈ 2.3MB | 未开启时 0; 开启时 +2.3MB |

#### RxStatReporter

| 对比项 | 统计未开启 | 统计开启 | 本次调整变化 |
|--------|-----------|---------|-------------|
| 全局内存 | 0 | 0 | 0 |
| per-socket 内存 | 0 (`rx_stat_counters_` 为 nullptr) | 60B (堆分配) | 全新功能, 未开启时 0 |
| N=40000 总量 | 0 | ≈ 2.3MB | 未开启时 0; 开启时 +2.3MB |

#### 三者合计

| 对比项 | 统计未开启 | 统计开启 | 说明 |
|--------|-----------|---------|------|
| 全局内存 | 12B | 12B | 连接计数始终存在 |
| per-socket 内存 | **0** | 176B (56 + 60 + 60) | 未开启时全部 nullptr |
| N=40000 总量 | **≈ 12B** | ≈ 6.7MB | 未开启时仅 12B, 开启时 6.7MB，本次新增4.6MB（原来就有StatsMgr消耗） |

### 3.2 热路径性能影响

统计默认开启。关闭时 (`UBS_STAT_ENABLE=off`) 所有热路径宏通过 `nullptr` 判断短路返回, **零开销**。

#### StatsMgr

| 对比项 | 统计未开启 | 统计开启 |
|--------|-----------|---------|
| 正常路径 (收发包/字节) | 0 (`m_recorder_vec == nullptr` 短路) | <1ns (per-socket `Recorder::m_cnt +=`, 非 atomic) |
| 连接建立/断开 | ~5ns (全局 atomic, 始终生效) | ~5ns (同左, 连接计数不受开关影响) |
| CLI 查询 | 返回空 | 遍历 `ArraySet<Socket>` 读 `Recorder::GetCnt()`, 仅 CLI 请求时触发 |
| 跨核竞争 | 无 | 无 (收发计数 per-socket, 连接计数低频) |

#### TxStatReporter

| 对比项 | 统计未开启 | 统计开启 |
|--------|-----------|---------|
| 提交侧正常路径 (post 成功) | 0 | 0 (不计数) |
| 提交侧失败路径 (post 失败) | 0 (`tx_stat_counters_ == nullptr` 短路) | ~1ns (1 次 nullptr 判断 + 1 次 volatile ++) |
| 完成侧正常路径 (CQE 成功) | 0 | 0 (不计数) |
| 完成侧失败路径 (CQE 异常, sock 已知) | 0 (同上短路) | ~1ns |
| 完成侧失败路径 (CQE 异常, 全局轮询需反查 sock) | 0 (同上短路) | ~11ns |
| 跨核竞争 | 无 | 无 (per-socket 计数) |

#### RxStatReporter

| 对比项 | 统计未开启 | 统计开启 |
|--------|-----------|---------|
| Poll 阶段正常路径 | 0 | 0 (不计数) |
| Poll 阶段失败路径 | 0 (`rx_stat_counters_ == nullptr` 短路) | ~1ns |
| CQE 处理正常路径 | 0 | 0 (不计数) |
| CQE 处理失败路径 | 0 (同上短路) | ~1ns |
| 数据提取正常路径 | 0 | 0 (不计数) |
| 数据提取失败路径 | 0 (同上短路) | ~1ns |
| 跨核竞争 | 无 | 无 (per-socket 计数) |

#### 三者合计

| 对比项 | 统计未开启 | 统计开启 | 增量 |
|--------|-----------|---------|------|
| 正常路径开销 | **0** | <1ns (仅 StatsMgr 收发计数) | <1ns |
| 失败路径开销 | **0** (nullptr 短路) | ~1ns (per-socket volatile ++) | ~1ns |
| 跨核 cache line bounce | 无 | 无 (全部 per-socket) | 消除 |
| CLI 查询对数据面影响 | 无 | 无 (仅 CLI 请求时触发) | 0 |

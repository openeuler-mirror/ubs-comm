# stat 与 iobuf 命令行使用指导

## 1. statistics 功能

### 1.1 功能介绍

statistics 提供 UBSocket 连接状态、累计收发数据和缓冲资源的统计信息，支持命令行查询及周期性 dump。

`StatCounters` 提供连接总数、主动连接侧数量、底层 `retry_count` 缓存，以及每个 socket 的累计收发包数、
字节数和大数据包数，用于观察连接规模、收发流量及大数据路径使用情况，并辅助排查 bond 故障切换重发。

### 1.2 开关控制

使用 URMA 后端时，UBSocket 初始化会启动 CLI 服务，`ubstat stat` 和 `ubstat iobuf` 可直接查询。后台周期采集和落盘默认关闭，在启动业务进程前设置 `UBS_STAT_EXPORT_ENABLE=true` 即可开启。
后台线程启动后立即尝试采集并落盘，此后按配置等待并重复采集。CLI 查询和后台落盘都独立于 `UBS_PROF_ENABLE`。

#### 1.2.1 环境变量

| 环境变量 | 默认值 | 取值范围 | 说明 |
| --- | --- | --- | --- |
| `UBS_STAT_EXPORT_ENABLE` | `false` | `true` 或 `false` | 控制后台周期采集和落盘。CLI 查询独立运行。 |
| `UBS_STAT_INTERVAL` | `120` | 整数，1～300 秒 | 后台每轮采集和落盘完成后的等待时间。实际周期还包含采集、写文件和归档耗时。 |
| `UBS_STAT_FILE_PATH` | `/tmp/ubsocket/log` | 路径字符串 | 指定 KPI JSON 和 TXT 共用的落盘目录。路径非空且长度不超过 512 字节，业务进程需具备对应目录和文件的读写权限。 |
| `UBS_FC_STAT_ENABLE` | `false` | `0` 或 `1` | 控制 KPI JSON 中 `flowControl` 段的流控计数是否统计。关闭时该段各字段恒为 0；RX 侧字段（`ubsStatFcRx*`）非零值仅在 `UBS_FLOW_CONTROL=rx_fc` 或 `tx_rx_fc` 且非 busy_poll 时产生，TX 侧字段（`ubsStatFcTx*`）仅在 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 且 `UBS_FC_TX_CREDIT_BYTES` 非 0 时产生。 |
| `UBS_FC_TX_CREDIT_SHARD_CHUNK` | `524288`（512KB） | `0`~`1073741824` | 借出式分片 chunk 大小。0=禁用；>0 时写线程准入走本地原子账户。影响 `ubsStatFcTxBorrowCount`/`FoldBackCount`/`ReclaimCount` 等分片字段的产生。 |

#### 1.2.2 命令行

使用 `ubstat stat` 查询统计信息，通过 `-p, --pid` 指定目标进程。加上 `-w, --watch` 后，命令每轮查询结束后等待 1 秒再刷新，直至按 `Ctrl+C` 停止。

```bash
# 基础流量统计
ubstat stat -p <pid>       # 单次查询
ubstat stat --pid <pid> -w  # 持续刷新
```

UBSocket v2 的 stat IPC 要求客户端和服务端使用相同的消息格式。部署时请配套更新 `ubstat` 和目标进程加载的 UBSocket 库。

单次 stat 查询、协议校验或终端输出失败时，命令返回非零退出码；watch 模式遇到查询失败会继续按周期重试。

使用 `ubstat iobuf` 查看缩容内存池的 DFX 快照，输出采用 DFX 原有文本格式。

```bash
ubstat iobuf -p <pid>       # Query once
ubstat iobuf --pid <pid> -w # Refresh once per second
```

缩容内存池关闭或 DFX 采集失败时，单次查询会向 stderr 输出原因并返回非零。watch 模式每秒重试。

### 1.3 输出信息

#### 1.3.1 命令行输出

`ubstat stat` 基础流量统计输出：

全局指标（表格头部）：

```text
CLI URMA STATISTICS

Sample Time             : 2026-11-03 10:00:00
PID                     : 12345
Process Start Ticks     : 900000
Total Connections       : 1
Active Connections      : 1
ReTx Count              : 3
Pool Reserved Bytes     : 4 GiB
Mini Total Blocks       : 1024 (64 KiB/block)
Mini Global Free Blocks : 800 (64 KiB/block)
Direct Total Bytes      : 16 MiB
Direct Free Bytes       : 15.75 MiB
Mini Alloc Failures     : 0
Direct Alloc Failures   : 0
```

per-socket 指标（每行对应 fd 表中已登记的一个 URMA socket）：

```text
SocketFd | Conn Id | Role   | State       | Close Directions | Peer IP    | Local EID                               | Remote EID                              | Recv Packets | Send Packets | Recv Bytes | Send Bytes | Large Tx Packets | Large Rx Packets | Error Packets | Lost Packets | Send Ring Capacity | Send Ring Available
42       | 1001    | CLIENT | ESTABLISHED | NONE             | 192.0.2.20 | 2001:0db8:0000:0000:0000:0000:0000:0001 | 2001:0db8:0000:0000:0000:0000:0000:0002 | 150          | 180          | 2 MiB      | 4 MiB      | 12               | 8                | 0             | 0            | 128 KiB            | 96 KiB
```

交互式终端中，标题和收发包数用绿色显示，表头用蓝色，字节数用黄色，大包计数用青色，非零分配失败次数用红色。数值为零或不可用时用灰色。watch 在终端清屏刷新，重定向时逐次输出纯文本。TXT 也使用纯文本。

#### 1.3.2 dump 输出

后台按同一次采集的数据分别追加 KPI JSON 和 TXT。新建活动文件时使用 `0640`，实际权限受进程 umask 影响，压缩归档发布前设置为 `0440`。归档压缩需要业务进程的 `PATH` 中有可执行的 `gzip`。

追加写入与归档压缩分别使用跨进程锁，压缩期间其他进程仍可向活动文件追加。超过阈值的活动文件先改名为 `.pending`，压缩成功后发布为 `.gz`。后续周期会尝试回退未完成的追加、清理残留的 `.gz.tmp`，以及继续处理待压缩文件。运行期间的导出失败日志每个进程最多每 30 秒记录一次。

##### 1.3.2.1 KPI JSON 文件

- **活动文件**：`<dump_dir>/ubsocket_kpi.json`，同目录的业务进程共用，每轮追加一条 JSON，通过内容中的 `pid` 区分来源。
- **归档文件**：`<dump_dir>/ubsocket_kpi.json.<YYYYMMDD-HHMMSS>.gz`。同一秒内重复归档时，在时间戳后加上 9 位补零序号（如 `.000000001`）。保留最新 3 份历史（含待压缩文件），活动文件另计。
- **单文件阈值**：固定为 20 MiB（20971520 字节），完整写入一条记录后，活动文件严格超过阈值才归档。

完整 JSON 对象示例如下，每条记录占一行：

```json
{"timeStamp":"2026-11-03 10:00:00","pid":"12345","trafficRecords":{"totalConnections":1,"activeConnections":1,"reTxCount":3,"sendPackets":180,"receivePackets":150,"sendBytes":4194304,"receiveBytes":2097152,"errorPackets":0,"lostPackets":0},"flowControl":{"ubsStatFcRxParkCount":12,"ubsStatFcRxRepeatParkCount":2,"ubsStatFcRxMaxParkDurationNs":35200,"ubsStatFcRxTotalParkDurationNs":86400,"ubsStatFcRxParkedWaiters":3,"ubsStatFcRxWakeCount":10,"ubsStatFcRxZeroGrantCount":5,"ubsStatFcTxParkCount":8,"ubsStatFcTxRepeatParkCount":1,"ubsStatFcTxMaxParkDurationNs":28800,"ubsStatFcTxTotalParkDurationNs":61200,"ubsStatFcTxParkedWaiters":2,"ubsStatFcTxWakeCount":7,"ubsStatFcTxDenyCount":14,"ubsStatFcTxGateSkipCount":96,"ubsStatFcTxMatchMissCount":3,"ubsStatFcTxOversizeGrantCount":0,"ubsStatFcTxBorrowCount":24,"ubsStatFcTxFoldBackCount":3,"ubsStatFcTxReclaimCount":2,"ubsStatFcTxReleaseFoldCount":18}}
```

| JSON 字段 | 类型 | 说明 |
| --- | --- | --- |
| `timeStamp` | string | 采样结束的本地时间，格式为 `YYYY-MM-DD HH:MM:SS`。 |
| `pid` | string | 本条记录所属业务进程的 PID。 |
| `totalConnections` | number（uint32） | UB 建链成功后已登记、且统计对象尚未析构的连接对象数。 |
| `activeConnections` | number（uint32） | 上述对象中主动发起连接一侧的数量，不表示有流量或连接健康。 |
| `reTxCount` | number（uint64） | 底层 `retry_count` 缓存，在支持该指标的 bond 场景中表示故障切换重发触发次数。后台落盘开启时由后台线程在每轮采集前尝试刷新，关闭时由 `ubstat stat` 查询触发刷新。初始为 0，刷新失败时保留旧值。 |
| `sendPackets` | number（uint64） | 累计成功提交的逻辑数据包数汇总。 |
| `receivePackets` | number（uint64） | 累计首次接收就绪的逻辑数据包数汇总。 |
| `sendBytes` | number（uint64） | 累计成功提交的业务字节数汇总，单位为 byte。 |
| `receiveBytes` | number（uint64） | 累计交付给应用的业务字节数汇总，单位为 byte。 |
| `errorPackets` | number | 固定为 `0` 的兼容占位，不表示已确认没有错误。 |
| `lostPackets` | number | 固定为 `0` 的兼容占位，不表示已确认没有丢包。 |
| `flowControl.ubsStatFcRxParkCount` | number（uint64） | 流控开启时，READ 链因信用不足新转入停等的累计次数；同一停等链的重试刷新不重复计，链中途续批再停等算新一次。流控关闭或 `UBS_FC_STAT_ENABLE=false` 时恒为 0。 |
| `flowControl.ubsStatFcRxRepeatParkCount` | number（uint64） | 同一条链第 2 次及以后的停等次数——多批长链在批边界反复停等的信号。 |
| `flowControl.ubsStatFcRxMaxParkDurationNs` | number（uint64） | 单次停等的最大时长，纳秒。 |
| `flowControl.ubsStatFcRxTotalParkDurationNs` | number（uint64） | 已结束（成功投出批次）停等的时长累加，纳秒。被拆链终止的停等不计入。除以 `flowControl.ubsStatFcRxParkCount` 得平均停等时长的下界近似（分母含未闭合停等，系统性偏低）。 |
| `flowControl.ubsStatFcRxParkedWaiters` | number（uint64） | 本条记录写入时刻存在停等需求的连接数（等待表按连接键控；单连接多条停等链计为 1，且注销依赖拥有者线程的后续扫描，存在短暂滞留）。 |
| `flowControl.ubsStatFcRxWakeCount` | number（uint64） | demand-matched 唤醒选中的等待者次数（选中即预扣预留；通知失败回滚不回退此计数，本线程自选不发生跨线程通知）。 |
| `flowControl.ubsStatFcRxZeroGrantCount` | number（uint64） | 信用池一颗都给不出的累计次数（`take == 0` 的池耗尽出口，不含部分授予被地板值拒绝的情形）。 |
| `flowControl.ubsStatFcTxParkCount` | number（uint64） | TX 门（发送侧字节闸门）累计挂起次数：批次按批全或无被拒后登记等待表的次数。`UBS_FC_STAT_ENABLE=false` 时恒为 0。 |
| `flowControl.ubsStatFcTxRepeatParkCount` | number（uint64） | 同一 fd 上前一次挂起尚未被匹配唤醒/自查归还时再次挂起的次数——被唤醒后竞争输掉或部分提交后再撞闸的信号，持续偏高说明唤醒带宽不足。 |
| `flowControl.ubsStatFcTxMaxParkDurationNs` | number（uint64） | 单次挂起到被匹配唤醒（或写者自身复查成功）的最大时长，纳秒；被关闭/拆链终止的挂起不计入。 |
| `flowControl.ubsStatFcTxTotalParkDurationNs` | number（uint64） | 已闭合挂起的时长累加，纳秒；除以 `ubsStatFcTxParkCount` 得平均挂起时长的下界近似。 |
| `flowControl.ubsStatFcTxParkedWaiters` | number（uint64） | 本条记录写入时刻等待表中的挂起 fd 数（重挂覆盖同一 fd 只计 1）。 |
| `flowControl.ubsStatFcTxWakeCount` | number（uint64） | 需求匹配唤醒成功送达的次数（`TakeMatchingWaitersLocked` 选中且 notify 成功；失败重插走 `wake_lost` 口径不进此计数）。 |
| `flowControl.ubsStatFcTxDenyCount` | number（uint64） | 按批全或无准入被拒的累计次数（含批间拒绝；`UBS_FC_TX_CREDIT_BYTES` 关闭时恒 0）。 |
| `flowControl.ubsStatFcTxGateSkipCount` | number（uint64） | 归还时可用余量低于已挂起需求下界（`min_want_`）而免锁跳过唤醒扫描的次数——饱和期正常值，持续为 0 说明从未进入饱和区。 |
| `flowControl.ubsStatFcTxMatchMissCount` | number（uint64） | 归还时取了锁、扫了等待表但没有任何等待者需求能放下的次数——与 `GateSkipCount` 合读可判断饱和深度。 |
| `flowControl.ubsStatFcTxOversizeGrantCount` | number（uint64） | 单条消息超过整个窗口、借池空透传放行的次数（每次透传瞬时超限，超限量=该消息大小）。 |
| `flowControl.ubsStatFcTxBorrowCount` | number（uint64） | 借出式分片启用（`UBS_FC_TX_CREDIT_SHARD_CHUNK`>0）时，写线程向池整段借出 chunk 的累计次数。稳态下该值增长越慢，说明分片摊薄池 CAS 的效果越好。 |
| `flowControl.ubsStatFcTxFoldBackCount` | number（uint64） | 挂起前把本线程分片残余折返还池的次数——准入被拒时的自发回收。持续偏高说明 chunk 配额与批大小不匹配。 |
| `flowControl.ubsStatFcTxReclaimCount` | number（uint64） | 挂册路径两级回收的次数（把全部写线程账户残余与 poller 归还分片抽回池，重试前池面精确）。 |
| `flowControl.ubsStatFcTxReleaseFoldCount` | number（uint64） | poller 归还分片余额过折返阈值（64KB）折返还池的次数。增长越快说明归还侧私有行批量效果越好。 |

KPI JSON 的收发包数和字节数按进程生命周期累计，包含已关闭连接产生的流量。CLI 和 TXT 在明细表中显示采集时仍在 fd 表中且已登记的 URMA socket 计数。

KPI JSON 的文件格式、字段名、字段顺序、JSON 结构以及默认导出路径是对外约定的文档接口，不得随意变动。

##### 1.3.2.2 统计快照文件

- **活动文件**：`<dump_dir>/ubsocket_stats.txt`，同目录的业务进程共用。后台线程每轮将 `stat` 和紧随其后的 `iobuf` 原文作为一组追加，用 `stat` 部分的 `PID` 区分来源。DFX 不可用时，同组写入 `iobuf: N/A`。
- **归档文件**：`<dump_dir>/ubsocket_stats.txt.<YYYYMMDD-HHMMSS>.gz`。同一秒内重复归档时，在时间戳后加上 9 位补零序号（如 `.000000001`）。保留最新 3 份历史（含待压缩文件），活动文件另计，与 KPI JSON 分开计数。
- **单文件阈值**：固定为 20 MiB（20971520 字节），完整写入一个快照后，活动文件严格超过阈值才归档。

TXT 使用与 CLI 相同的全局指标和明细列，每轮以采样时间分隔。完整快照示例如下：

```text
==================== 2026-11-03 10:00:00 ====================
CLI URMA STATISTICS

Sample Time             : 2026-11-03 10:00:00
PID                     : 12345
Process Start Ticks     : 900000
Total Connections       : 1
Active Connections      : 1
ReTx Count              : 3
Pool Reserved Bytes     : 4 GiB
Mini Total Blocks       : 1024 (64 KiB/block)
Mini Global Free Blocks : 800 (64 KiB/block)
Direct Total Bytes      : 16 MiB
Direct Free Bytes       : 15.75 MiB
Mini Alloc Failures     : 0
Direct Alloc Failures   : 0

SocketFd | Conn Id | Role   | State       | Close Directions | Peer IP    | Local EID                               | Remote EID                              | Recv Packets | Send Packets | Recv Bytes | Send Bytes | Large Tx Packets | Large Rx Packets | Error Packets | Lost Packets | Send Ring Capacity | Send Ring Available
42       | 1001    | CLIENT | ESTABLISHED | NONE             | 192.0.2.20 | 2001:0db8:0000:0000:0000:0000:0000:0001 | 2001:0db8:0000:0000:0000:0000:0000:0002 | 150          | 180          | 2 MiB      | 4 MiB      | 12               | 8                | 0             | 0            | 128 KiB            | 96 KiB
```

**全局字段**

| 字段 | 说明 |
| --- | --- |
| `Sample Time` | 本轮采样结束的本地时间。 |
| `PID` | 本快照所属业务进程的 PID。 |
| `Process Start Ticks` | 进程启动标识，单位为系统时钟 tick，配合 PID 区分进程实例。 |
| `Total Connections` | UB 建链成功后已登记、且统计对象尚未析构的连接对象数，不等于当前健康连接数或明细行数。 |
| `Active Connections` | 上述对象中主动发起连接一侧的数量，不表示有流量或连接健康。 |
| `ReTx Count` | 底层 `retry_count` 缓存，在支持该指标的 bond 场景中表示故障切换重发触发次数。后台落盘开启时由后台线程在每轮采集前尝试刷新，关闭时由 `ubstat stat` 查询触发刷新。初始为 0，刷新失败时保留旧值。 |
| `Pool Reserved Bytes` | 内存池已预留的虚拟地址空间容量，不是进程物理内存占用。 |
| `Mini Total Blocks` | mini-block 池已创建的块数，括号内标明每块大小。 |
| `Mini Global Free Blocks` | 全局缓存中的空闲 mini-block 数，不包含线程缓存空闲块。 |
| `Direct Total Bytes` | direct 池已扩展的总容量。 |
| `Direct Free Bytes` | direct 池当前空闲总容量，不保证同等大小的连续分配能够成功。 |
| `Mini Alloc Failures` | mini-block 分配最终失败的累计调用次数，上限为 `INT_MAX`。 |
| `Direct Alloc Failures` | direct 分配最终失败的累计调用次数，上限为 `INT_MAX`。 |

不可用的内存池指标和连接元数据以 `N/A` 显示。

**每个 socket 的明细字段**

| 字段 | 说明 |
| --- | --- |
| `SocketFd` | 本进程内的 socket fd，关闭后可被复用。 |
| `Conn Id` | 握手连接 ID，用于关联连接和对端记录。 |
| `Role` | 本端角色：`CLIENT` 为主动连接侧，`SERVER` 为接受连接侧。 |
| `State` | 当前诊断状态：`ESTABLISHED`、`SHUTDOWN`、`BROKEN`、`CLOSED`、`RESET` 或 `OTHER`。 |
| `Close Directions` | 本端和对端关闭方向：`LOCAL_RD`、`LOCAL_WR`、`PEER_WR`、`PEER_CLOSED`、`PEER_RESET`；无标记为 `NONE`。 |
| `Peer IP` | 建链时记录的对端 IPv4 地址。URMA 替换原 TCP fd 后仍可显示，IPv6 或未能取到地址时显示 `N/A`。 |
| `Local EID` | 本连接的本端 URMA 端点身份。 |
| `Remote EID` | Dedicated jetty 显示已导入的对端 EID。Shared jetty 显示 `N/A`。 |
| `Recv Packets` | 累计首次接收就绪的逻辑数据包数，可能尚未交付给应用。 |
| `Send Packets` | 累计成功提交的逻辑数据包数，不等于 writev 调用次数或物理包数。 |
| `Recv Bytes` | 累计交付给应用的业务字节数。 |
| `Send Bytes` | 累计成功提交的业务字节数，不表示对端已消费。 |
| `Large Tx Packets` | 累计成功提交的大数据逻辑包数，是 Send Packets 的子集。 |
| `Large Rx Packets` | 累计首次接收就绪的大数据逻辑包数，是 Recv Packets 的子集。 |
| `Error Packets` | 固定为 `0` 的兼容占位，不表示已确认没有错误。 |
| `Lost Packets` | 固定为 `0` 的兼容占位，不表示已确认没有丢包。 |
| `Send Ring Capacity` | 发送 Ring 总容量，默认 64 KiB，由建链时使用的 `UBS_CONNECTS_BUF_DEFAULT_KB` 配置确定。发送 Ring 尚未分配或已空闲回收时，容量和可用空间均显示 `N/A`。 |
| `Send Ring Available` | 发送 Ring 当前可分配空间，不等于可一次连续分配的业务 payload 大小。 |

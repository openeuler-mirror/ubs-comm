# UBSocket 报文流转跟踪 (SplitTrace)

## 1. 需求背景

### 1.1 面临的问题

在 ubsocket 中报文收发非常频繁，面临着报文丢失、跨节点无法关联的问题。SplitTrace 要解决的核心问题：

**报文流转跟踪** — 提供一种基于报文的流转跟踪机制，用于发现报文的丢弃位置和系统瓶颈点。由于报文收发是热路径，不能全量采集每个报文的完整流程，因此引入采样机制。

### 1.2 设计要求

- **低开销**: 热路径仅 `clock_gettime` + thread_local 写入 (未采样 ~2ns)，采样命中 ~10ns
- **按需启停**: 内存延迟分配 — 功能关闭时零内存开销；功能打开时分配 `GlobalTracePool`（slot 数 = 1024*1000/采样率）+ drain 线程
- **确定性采样**: 基于 `trace_id % N == 0` 判定。`trace_id = correlation_id` (cid)，cid 随报文在 wire 上传递
- **bthread-local TLS**: 通过 `u_external_tls_ops_t` 注册 bthread 感知的 TLS 访问器，解决 bthread M:N 调度跨 pthread 迁移导致 `thread_local` 丢失的问题

### 1.3 trace_id 来源

| 场景 | trace_id | 获取方式 |
|------|----------|---------|
| baidu_std 发送 | correlation_id | `PackRpcRequest`/`SendRpcResponse` 的函数参数 |
| baidu_std 接收 | correlation_id | `extract_cid_from_msg()` 从 `MostCommonMessage::meta` IOBuf 解析 protobuf field 4 |
| HTTP 发送 | correlation_id | `PackHttpRequest` 的函数参数 / `Socket::correlation_id()` |
| HTTP 接收 | correlation_id | `Socket::correlation_id()` / `H2StreamContext::correlation_id()` |
| TX_POST_ASYNC | seq_no | `umq_buf_pro_t::imm.user_data`（epoll 线程，无法获取 cid） |

**关键设计**：cid 不再通过 `ubs_extract_rpc_id` 从 segment raw 数据提取（已删除），而是由 brpc 侧的 `extract_cid_from_msg()` 从 `ParseRpcMessage` 切出的 message meta 中提取，确保 cid 与消息边界对齐。

---

## 2. 架构

### 2.1 TracePath

4 条路径各自独立采样、独立 slot、独立 drain：

| Path | 枚举值 | 说明 | 线程 | Point 数 |
|------|--------|------|------|---------|
| `PATH_UB_TX_ASYNC` | 0 | TxCqePoller 异步 CQE 处理 | TxCqePoller epoll 线程 | 4 |
| `PATH_UB_TX` | 1 | 发送请求/响应全流程 | 业务 bthread | 8 |
| `PATH_UB_RX` | 2 | 接收请求/响应全流程 | OnUbNativeMessages bthread | 9 |
| `PATH_BRPC_PROC` | 3 | 业务处理（独立 bthread） | ProcessRpcRequest/Response bthread | 4 |

### 2.2 Point 定义

#### PathUBTxPoint (PATH_UB_TX) — 发送请求/响应

| Index | Point | 含义 | 打点位置 |
|-------|-------|------|---------|
| 0 | `BRPC_PROC_SND_REQ` | PackRpcRequest 入口（client 发送请求） | `baidu_rpc_protocol.cpp` / `http_rpc_protocol.cpp` |
| 1 | `BRPC_TX_SERIALIZE` | 序列化+打包完成 | `baidu_rpc_protocol.cpp` / `http_rpc_protocol.cpp` |
| 2 | `BRPC_TX_SOCKET_WRITE` | DoUbsNativeWrite 入口 | `socket.cpp` |
| 3 | `TX_POST_ENTRY` | ubs_post 入口 | `ubsocket_data.cpp` |
| 4 | `TX_POST_ROUTE` | TrySenderPost 路由完成 | `ubsocket_bigdata.cpp` |
| 5 | `TX_POST_UMQ_POST` | umq_post 提交完成 | `ubsocket_bigdata.cpp` |
| 6 | `TX_POST_EXIT` | ubs_post 返回 | `ubsocket_data.cpp` |
| 7 | `BRPC_PROC_SND_RESP` | SendRpcResponse 入口（server 发送响应） | `baidu_rpc_protocol.cpp` / `http_rpc_protocol.cpp` |

`STRACE_END(PATH_UB_TX)` 在 `DoUbsNativeWrite` 中 `ubs_post` 之后调用，cid 从 `WriteRequest::ub_trace_cid` 获取（随请求数据传递，不受 KeepWrite bthread 迁移影响）。

#### PathUBTxAsyncPoint (PATH_UB_TX_ASYNC) — TX CQE 异步回收

| Index | Point | 含义 | 打点位置 |
|-------|-------|------|---------|
| 0 | `TX_ASYNC_UMQ_POLL_BEGIN` | umq_poll(tx) 开始 | `umq_tx_helper.cpp` |
| 1 | `TX_ASYNC_UMQ_POLL` | umq_poll(tx) 返回 | `umq_tx_helper.cpp` |
| 2 | `TX_ASYNC_PROCESS_CQE` | ProcessTxCqe 处理 | `umq_tx_helper.cpp` |
| 3 | `TX_ASYNC_BUF_FREE` | umq_buf_free 完成 | `umq_tx_helper.cpp` |

trace_id = seq_no（epoll 线程无法获取 cid），不跨节点配对。

#### PathUBRxPoint (PATH_UB_RX) — 接收请求/响应

| Index | Point | 含义 | 打点位置 |
|-------|-------|------|---------|
| 0 | `RX_EPOLL_RUN_PROCESS_EVENT` | ubscomm ProcessOneEvent 入口 | ubscomm `umq_share_jfr_epoll_runner_ops.cpp` |
| 1 | `RX_EPOLL_RUN_QUANTUM` | ubscomm RxPollQuantum 入口 | ubscomm `umq_share_jfr_epoll_runner_ops.cpp` |
| 2 | `BRPC_RX_EPOLL` | brpc OnInputEvent 入口 | `input_messenger.cpp` (从 `Socket::_epoll_ts` 读取) |
| 3 | `BRPC_RX_MSG_ENTRY` | OnUbNativeMessages 入口 | `input_messenger.cpp` |
| 4 | `RX_POLL_ENTRY` | ubs_poll 入口 | `ubsocket_data.cpp` |
| 5 | `RX_POLL_GET_AND_POP` | GetAndPopQbuf 完成 | `ubsocket_data.cpp` |
| 6 | `RX_POLL_DELIVER_SEG` | segment 交付完成 | `ubsocket_data.cpp` |
| 7 | `BRPC_RX_ADOPT` | DoUbsNativeRead segment adopt | `socket.cpp` |
| 8 | `BRPC_RX_DISPATCH` | ProcessNewMessage 切割完成 | `input_messenger.cpp` |

`RX_EPOLL_RUN_PROCESS_EVENT` 和 `RX_EPOLL_RUN_QUANTUM` 的时间戳在 ubscomm epoll 线程中通过 `SplitTraceNowNs()` 获取，存入 `UmqSocket::rx_process_event_ts` / `rx_notify_fd_ts`（atomic），brpc `OnInputEvent` 通过 `ubs_get_rx_timestamps()` 读取后用 `STRACE_POINT_TIMER` 记录到 TLS。

`STRACE_END(PATH_UB_RX)` 在 `ProcessNewMessage` 的 while(1) 循环中每条消息调用，cid 从 `extract_cid_from_msg()` 提取。

#### PathBrpcProcPoint (PATH_BRPC_PROC) — 业务处理

| Index | Point | 含义 | 打点位置 |
|-------|-------|------|---------|
| 0 | `BRPC_PROC_SND_REQ` | PackRpcRequest 入口 | `baidu_rpc_protocol.cpp` |
| 1 | `BRPC_PROC_RCV_REQ` | ProcessRpcRequest 处理请求 | `baidu_rpc_protocol.cpp` |
| 2 | `BRPC_PROC_SND_RESP` | SendRpcResponse 入口 | `baidu_rpc_protocol.cpp` |
| 3 | `BRPC_PROC_RCV_RESP` | ProcessRpcResponse 处理响应 | `baidu_rpc_protocol.cpp` / `http_rpc_protocol.cpp` |

`BRPC_PROC_SND_REQ` 和 `BRPC_PROC_SND_RESP` 在 `PackRpcRequest`/`SendRpcResponse` 中立即 `STRACE_END` + `STRACE_RESET` 输出（只含 1 个 point）。

`BRPC_PROC_RCV_REQ` 和 `BRPC_PROC_RCV_RESP` 在 `ProcessRpcRequest`/`ProcessRpcResponse` 中 `STRACE_END` + `STRACE_RESET`，cid 从 `meta.correlation_id()` 获取。

### 2.3 PointData

```cpp
template <uint16_t N>
struct PointData {
    uint64_t ts[N];           // 时间戳
    uint32_t count[N];        // 连续进入次数（每次覆盖 ts，count 自增）
    std::atomic<uint64_t> point_bitmap[(N + 63) / 64];  // point 存在位图
};
```

- `ts[i]`：最后一次进入该 point 的时间戳（覆盖式写入）
- `count[i]`：该 point 连续进入次数（如 `RX_POLL_GET_AND_POP` 在 ubs_poll 循环中多次执行）
- `point_bitmap`：标记哪些 point 有数据

### 2.4 TraceSlot

```cpp
struct TraceSlot {
    static constexpr uint8_t STATE_IDLE = 0;
    static constexpr uint8_t STATE_DONE = 1;

    std::atomic<uint8_t> state{0};
    uint8_t path{0};
    int32_t fd{-1};
    uint64_t trace_id{0};

    union {
        PointData<TX_ASYNC_POINT_COUNT>      tx_post_async;
        PointData<BRPC_TX_POINT_COUNT>         brpc_tx;
        PointData<BRPC_RX_POINT_COUNT>         brpc_rx;
        PointData<BRPC_PROC_POINT_COUNT>    brpc_proc;
    } points;
};
```

- 只有 `STATE_IDLE` 和 `STATE_DONE` 两种状态
- Slot 在 `STRACE_END` 时分配并立即设为 DONE，下一个 drain 周期消费
- `MAX_POINT_COUNT = 9`（BRPC_RX 和 BRPC_TX 的最大值）

### 2.5 GlobalTracePool — 环形缓冲区

```cpp
class GlobalTracePool {
    TraceSlot *slots_{nullptr};
    uint32_t num_slots_{0};                    // 动态: 1024*1000/sample_rate
    std::atomic<uint32_t> write_index_{0};     // fetch_add O(1) 分配
    std::atomic<uint32_t> drain_index_{0};     // 顺序排空
};
```

**slot 数动态计算**: `num_slots_ = 1024 * 1000 / sample_rate`，最小 1024。

| sample_rate | slots 数 | 内存 |
|-------------|---------|------|
| 1 | 1024000 | ~140MB |
| 100 | 10240 | ~1.4MB |
| 1000 | 1024 | ~140KB |

**AllocAndFillSlot**: `fetch_add` 获取下一个位置 → CAS `IDLE→DONE` → 从 TLS 批量填充 point → 返回。O(1)，无扫描。

**DrainAll**: 顺序遍历 `[drain_index, write_index)`，输出 DONE 的 slot 并 Reset。

### 2.6 Thread-local point 缓冲

```cpp
static thread_local uint64_t t_pts[PATH_COUNT][MAX_POINT_COUNT] = {{0}};
static thread_local uint32_t t_count[PATH_COUNT][MAX_POINT_COUNT] = {{0}};
```

每个 path 独立的时间戳和计数数组。`STRACE_POINT` 写入 ts 并自增 count，`STRACE_END` 时从数组批量填充到 slot，`STRACE_RESET` 清零对应 path。

**bthread-local TLS**: brpc 通过 `u_external_tls_ops_t` 注册 bthread 感知的访问器：

```cpp
struct BrpcSplitTraceTls {
    uint64_t pts[PATH_COUNT][MAX_POINT_COUNT];
    uint32_t count[PATH_COUNT][MAX_POINT_COUNT];
};
```

使用 `bthread_key_t` + `bthread_getspecific/setspecific` 实现 bthread-local 存储，解决 bthread M:N 调度跨 pthread 迁移问题。

### 2.7 SplitTraceNowNs

```cpp
static inline uint64_t SplitTraceNowNs() {
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return (uint64_t)tp.tv_sec * 1000000000ULL + (uint64_t)tp.tv_nsec;
}
```

使用 `CLOCK_MONOTONIC`，与 brpc 的 `butil::cpuwide_time_ns()` 在同一时间域。不使用 `ubsocket_get_timeNs()`（aarch64 上读 `cntvct_el0`，零点与 `CLOCK_MONOTONIC` 不同）。

---

## 3. API

### 3.1 核心宏

```cpp
// 记录 point 时间戳到 TLS（自动取时间戳）
#define STRACE_POINT(path, idx)

// 记录 point 时间戳到 TLS（使用预捕获时间戳）
#define STRACE_POINT_TIMER(path, idx, ts)

// 采样判定 + 分配 slot + 批量填充 + 设 DONE
#define STRACE_END(fd, trace_id, path)

// 清零指定 path 的 TLS
#define STRACE_RESET(path)
```

所有宏都被 `GlobalSetting::UBS_SPLIT_TRACE_ENABLED` 守卫，关闭时零开销。

### 3.2 C API

```cpp
// 从 ubscomm UmqSocket 读取 RX 时间戳（ProcessOneEvent / RxPollQuantum）
int ubs_get_rx_timestamps(int fd, uint64_t *process_ts, uint64_t *notify_ts);
```

### 3.3 u_external_tls_ops_t

```cpp
typedef struct {
    uint64_t *(*get_trace_pts)();       // 返回 PATH_COUNT*MAX_POINT_COUNT 数组
    uint32_t *(*get_trace_count)();     // 返回 PATH_COUNT*MAX_POINT_COUNT 数组
} u_external_tls_ops_t;
```

brpc 通过 `TraceRegistry::RegisterTlsOps` 注册 bthread-local TLS 访问器。

---

## 4. 发送流程

### 4.1 完整发送流程

```
业务 bthread:
  PackRpcRequest / PackHttpRequest (client) 或 SendRpcResponse (server):
    ● STRACE_POINT(PATH_BRPC_PROC, BRPC_PROC_SND_REQ/SND_RESP)
    ● STRACE_END(fd, correlation_id, PATH_BRPC_PROC)   ← 立即输出
    ● STRACE_RESET(PATH_BRPC_PROC)
    ● STRACE_POINT(PATH_UB_TX, BRPC_TX_SERIALIZE)
    ... 序列化 ...

  Socket::Write → StartWrite → DoUbsNativeWrite:
    cid = WriteRequest::ub_trace_cid  ← 随请求传递，不受 KeepWrite 迁移影响
    ● STRACE_POINT(PATH_UB_TX, BRPC_TX_SOCKET_WRITE)
    ubs_post(fd, data_list):
      ● STRACE_POINT(PATH_UB_TX, TX_POST_ENTRY)
      TrySenderPost:
        ● STRACE_POINT(PATH_UB_TX, TX_POST_ROUTE)
        umq_post:
          ● STRACE_POINT(PATH_UB_TX, TX_POST_UMQ_POST)
      ● STRACE_POINT(PATH_UB_TX, TX_POST_EXIT)
    ● STRACE_END(fd, cid, PATH_UB_TX)
    ● STRACE_RESET(PATH_UB_TX)

TxCqePoller epoll 线程 (异步):
  umq_poll(tx) → CQE:
    ● STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_UMQ_POLL_BEGIN)
    ● STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_UMQ_POLL)
    ProcessTxCqe:
      ● STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_PROCESS_CQE)
    umq_buf_free:
      ● STRACE_POINT(PATH_UB_TX_ASYNC, TX_ASYNC_BUF_FREE)
    ● STRACE_END(fd, seq_no, PATH_UB_TX_ASYNC)
    ● STRACE_RESET(PATH_UB_TX_ASYNC)
```

### 4.2 WriteRequest::ub_trace_cid

cid 存储在 `WriteRequest::ub_trace_cid` 中（`#if BRPC_WITH_URMA` 守卫），在 `Socket::Write` 中从 `WriteOptions::ub_trace_cid` 或 `opt.id_wait.value` 设置。这解决了 KeepWrite bthread 迁移导致 `Socket::correlation_id()` 被其他 RPC 覆盖的问题。

---

## 5. 接收流程

### 5.1 完整接收流程

```
ubscomm epoll runner 线程:
  ProcessOneEvent:
    cur_process_event_ts_ = SplitTraceNowNs()  ← 存入成员变量
    RxPollQuantum:
      for each socket:
        umq_obj->rx_process_event_ts = cur_process_event_ts_  ← 存入 UmqSocket
        umq_obj->rx_notify_fd_ts = SplitTraceNowNs()
        TryDirectDispatchEvent or AddReadableEvent

brpc OnInputEvent (epoll 或 direct dispatch):
  ubs_get_rx_timestamps(fd, &_rx_process_ts, &_rx_notify_ts)  ← 从 UmqSocket 读取
  _epoll_ts = butil::cpuwide_time_ns()

brpc OnUbNativeMessages bthread:
  ● STRACE_POINT_TIMER(PATH_UB_RX, RX_EPOLL_RUN_PROCESS_EVENT, _rx_process_ts)
  ● STRACE_POINT_TIMER(PATH_UB_RX, RX_EPOLL_RUN_QUANTUM, _rx_notify_ts)
  ● STRACE_POINT_TIMER(PATH_UB_RX, BRPC_RX_EPOLL, _epoll_ts)
  ● STRACE_POINT(PATH_UB_RX, BRPC_RX_MSG_ENTRY)

  while loop:
    DoUbsNativeRead → ubs_poll(fd):
      ● STRACE_POINT(PATH_UB_RX, RX_POLL_ENTRY)
      while 循环 (per-segment):
        GetAndPopQbuf:
          ● STRACE_POINT(PATH_UB_RX, RX_POLL_GET_AND_POP)
        AdoptQbufAsPollBlock:
          ● STRACE_POINT(PATH_UB_RX, RX_POLL_DELIVER_SEG)
      ● STRACE_POINT(PATH_UB_RX, BRPC_RX_ADOPT)

    ProcessNewMessage → while(1) loop (per-message):
      CutInputMessage → msg
      ● STRACE_POINT(PATH_UB_RX, BRPC_RX_DISPATCH)
      cid = extract_cid_from_msg(msg)  ← 从 message meta 提取
      ● STRACE_END(fd, cid, PATH_UB_RX)
      ● STRACE_RESET(PATH_UB_RX)
      QueueMessage → bthread(ProcessRpcRequest/Response)

ProcessRpcRequest bthread:
  ● STRACE_POINT(PATH_BRPC_PROC, BRPC_PROC_RCV_REQ)
  cid = meta.correlation_id()
  ● STRACE_END(fd, cid, PATH_BRPC_PROC)
  ● STRACE_RESET(PATH_BRPC_PROC)

ProcessRpcResponse bthread:
  ● STRACE_POINT(PATH_BRPC_PROC, BRPC_PROC_RCV_RESP)
  cid = meta.correlation_id()
  ● STRACE_END(fd, cid, PATH_BRPC_PROC)
  ● STRACE_RESET(PATH_BRPC_PROC)
```

### 5.2 跨线程时间戳传递

| 时间戳 | 产生线程 | 传递方式 | 消费位置 |
|--------|---------|---------|---------|
| `rx_process_event_ts` | ubscomm epoll 线程 | `UmqSocket::rx_process_event_ts` (atomic) → `ubs_get_rx_timestamps()` → `Socket::_rx_process_ts` | `OnUbNativeMessages` STRACE_POINT_TIMER |
| `rx_notify_fd_ts` | ubscomm epoll 线程 | 同上 → `Socket::_rx_notify_ts` | 同上 |
| `_epoll_ts` | brpc OnInputEvent 线程 | `Socket::_epoll_ts` (atomic) | `OnUbNativeMessages` STRACE_POINT_TIMER |

### 5.3 extract_cid_from_msg

从 `MostCommonMessage::meta` IOBuf 中解析 protobuf wire format，提取 field 4 (correlation_id)。不依赖 `ubs_extract_rpc_id`（已删除），避免 segment 边界与 PRPC 消息边界不对齐导致的 cid 不一致。

---

## 6. 输出格式

### 6.1 Timeline 头部

```
===<PATH_NAME> fd=<fd> trace_id=0x<trace_id> local=<local_addr> remote=<remote_addr>
```

### 6.2 Point 行

```
<POINT_NAME>,ts=<timestamp_ns>,count=<count>
```

### 6.3 完整示例

```
===PATH_UB_TX fd=541 trace_id=0xff00000002 local=141.62.33.45:37892 remote=141.62.33.71:8735
BRPC_PROC_SND_REQ,ts=1004473847825556,count=1
BRPC_TX_SERIALIZE,ts=1004473847826000,count=1
BRPC_TX_SOCKET_WRITE,ts=1004473847834000,count=1
TX_POST_ENTRY,ts=1004473847835900,count=1
TX_POST_ROUTE,ts=1004473847846600,count=1
TX_POST_UMQ_POST,ts=1004473847855200,count=1
TX_POST_EXIT,ts=1004473847860100,count=1
BRPC_PROC_SND_RESP,ts=0,count=0

===PATH_UB_RX fd=541 trace_id=0xff00000002 local=141.62.33.45:37892 remote=141.62.33.71:8735
RX_EPOLL_RUN_PROCESS_EVENT,ts=1004492691680000,count=1
RX_EPOLL_RUN_QUANTUM,ts=1004492701400000,count=1
BRPC_RX_EPOLL,ts=1004492705100000,count=1
BRPC_RX_MSG_ENTRY,ts=1004492712660000,count=1
RX_POLL_ENTRY,ts=1004492712710000,count=1
RX_POLL_GET_AND_POP,ts=1004492713000000,count=2
RX_POLL_DELIVER_SEG,ts=1004492713110000,count=1
BRPC_RX_ADOPT,ts=1004492713300000,count=1
BRPC_RX_DISPATCH,ts=1004492715030000,count=1
```

---

## 7. 可视化工具 (splittrace_visualizer.py)

### 7.1 三维匹配

按 `(src_addr, dst_addr, CID)` 三维匹配，不区分 client/server：

- cid trace: 按 `(local, remote, cid)` 分组，`(A→B, cid)` 与 `(B→A, cid)` 配对合并
- seq_no trace: 独立，不跨节点配对

### 7.2 模板驱动

预定义 `CALL_TREE_TEMPLATE` 定义完整调用层次，按 node_a/node_b 角色填充：

```
Client:                           Server:
发送请求 (8 points)               接收请求 (9 points)
  PackRpcRequest                    ProcessOneEvent
    → DoUbsNativeWrite              → RxPollQuantum
      → ubs_post                      → OnInputEvent
        → TrySenderPost                  → OnUbNativeMessages
                                        → ubs_poll
                                          → GetAndPopQbuf
                                          → AdoptQbufAsPollBlock
                                        → DoUbsNativeRead
                                        → ProcessNewMessage
                                 处理请求 (1 point)
                                   ProcessRpcRequest
                                 发送响应 (8 points)
                                   SendRpcResponse
                                   → DoUbsNativeWrite
                                     → ubs_post
                                       → TrySenderPost
接收响应 (9 points)               (同接收请求结构)
处理响应 (1 point)
  ProcessRpcResponse
```

### 7.3 四点差值法网络时延

跨节点网络时延不使用两节点时间戳直接相减（时钟未对齐），而是采用四点差值法：

```
网络时延 = [(client RX_EPOLL_RUN_PROCESS_EVENT - client TX_POST_EXIT)
          - (server TX_POST_EXIT - server RX_EPOLL_RUN_PROCESS_EVENT)] / 2
```

- `client_span = RX - TX`：包含 去程网络 + server处理 + 回程网络
- `server_span = TX - RX`：只包含 server 处理时间
- `network = (client_span - server_span) / 2`：去程和回程的平均网络时延

网络时延标注在 server/client 的 `RX_EPOLL_RUN_PROCESS_EVENT` point 上，显示为 `净→Xus`。

### 7.4 输出文件

- `client_server_splittrace.html` — 跨节点匹配 top 500 trace
- `client_splittrace.html` — client 单节点 top 500 trace
- `server_splittrace.html` — server 单节点 top 500 trace
- `index.html` — 索引页

每个 HTML 文件最多展示 500 条 trace，列表和详情都限制在 500 条内。

---

## 8. 内存布局

### 8.1 sizeof(TraceSlot)

```
元数据:        1+1+4+8 = 14 bytes + padding ≈ 16 bytes
union points:  max(
                    BRPC_TX:       8×(8+4) + 8 = 104 bytes
                    BRPC_RX:       9×(8+4) + 16 = 124 bytes
                    BRPC_PROC:     4×(8+4) + 8 = 56 bytes
                    TX_ASYNC:      4×(8+4) + 8 = 56 bytes
                  ) = 124 bytes
─────────────────────────────────────
总计:          ~140 bytes (对齐)
```

### 8.2 GlobalTracePool

```
num_slots_ = 1024 * 1000 / sample_rate (最小 1024)
slots_:        num_slots_ × 140 bytes
write_index_:  4 bytes
drain_index_:  4 bytes
─────────────────────────────────────
sample_rate=1:    1024000 × 140 = ~140 MB
sample_rate=100:  10240 × 140 = ~1.4 MB
sample_rate=1000: 1024 × 140 = ~140 KB
```

### 8.3 Thread-local / bthread-local

```
t_pts[4][9]:     4 × 9 × 8 = 288 bytes (per pthread)
t_count[4][9]:   4 × 9 × 4 = 144 bytes (per pthread)
BrpcSplitTraceTls: 288 + 144 = 432 bytes (per bthread)
```

---

## 9. Drain 线程

- 每 10ms 执行一次 `DrainAll`
- 顺序遍历 `[drain_index, write_index)` 区间
- STATE_DONE 的 slot：输出日志 + Reset
- STATE_IDLE 的 slot：跳过
- 遍历完毕后更新 `drain_index`

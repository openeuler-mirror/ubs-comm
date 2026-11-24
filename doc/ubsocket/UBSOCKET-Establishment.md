# UBSocket 建链全流程

> **作用**：介绍UBSocket V2建链的完整流程，包括整体框架、运行时交互、同步 、半异步、全异步三种建链模式的设计与差异。
>
>
> **相关文档**：
> - [`UBSOCKET-CLIENT-ASYNC-CONN-DESIGN.ch.md`](UBSOCKET-CLIENT-ASYNC-CONN-DESIGN.ch.md)：Client 全异步建链设计
> - [`UBSOCKET-SERVER-ASYNC-CONN-DESIGN.ch.md`](UBSOCKET-SERVER-ASYNC-CONN-DESIGN.ch.md)：Server 全异步建链设计
> - [`UBSOCKET-CLOSE-FLOW.ch.md`](UBSOCKET-CLOSE-FLOW.ch.md)：断链 / close 流程
> - [`config_and_constants_usage.md`](config_and_constants_usage.md)：配置项与环境变量
> - [`UBSOCKET-ARCHITECTURE.ch.md`](UBSOCKET-ARCHITECTURE.ch.md)：整体架构

---

## 0. 简介

UBSocket 建链 = **TCP 连接建立** + **URMA 控制面三轮交换** + **完成通知**。

三种建链模式**不改变 wire 协议**，只改变：

1. 这套流程在哪个线程上执行；
2. 应用线程是否被阻塞；
3. 建链完成后如何把 fd 交还应用。

---

## 1. 建链模式总览

**模式开关**：

| 配置 | 来源 | 取值 | 默认值 |
|------|------|------|--------|
| `UBS_CONNECTS_MODE` | env `UBS_CONNECTS_MODE` / gflag `ubsocket_connects_mode` | `sync` / `half_async` / `full_async` | `full_async` |

> `u_init_options_t` 中的 `server_async_enable`、`async_connector_enable`、`async_acceptor_thread_count`、
> `async_connector_thread_count`、`async_epoll_thread_count` 等旧字段已从项目中移除；建链模式统一由
> `UBS_CONNECTS_MODE` 控制，线程数统一由 `UBS_CONNECTS_POLL_THREAD_NUM` 控制。

对应的枚举为 `ock::ubs::ConnMode`（`common/ubsocket_global_setting.h`）：

```cpp
enum class ConnMode : uint8_t {
    SYNC = 0,       /*同步建链 */
    HALF_ASYNC = 1, /*半异步建链；Client 不支持，走同步 */
    FULL_ASYNC = 2  /*全异步建链*/
};
```
### 1.1 三种模式对照

| 维度 | `sync` | `half_async` | `full_async` |
|------|--------|--------------|--------------|
| Server accept | 应用线程内完成全部握手 | 投递 `ExecutorService`，worker 内完成握手 | 投递共享 `ConnDispatcher`，poll 线程状态机推进 |
| Client connect | 应用线程内完成全部握手 | **不支持，走同步** | 非阻塞 `connect`，poll 线程状态机推进 |
| Server `accept()` 返回 | 建链完成后返回 fd | 提交成功立即 `-1` + `EAGAIN`；再次 accept 从 `ready_queue` 取 | 同左 |
| Client `connect()` 返回 | 建链完成后返回 `0` | 同步语义 | 立即 `-1` + `EINPROGRESS` |
| 握手执行线程 | 应用线程 | `ExecutorService` worker | 共享建链 poll 线程池 |
| 完成通知 | 函数直接返回 | `ready_queue` + `UbsocketWakeupEvent` eventfd | Server 同左；Client 延迟 epoll 注册 + `EPOLLOUT` |
| 线程数旋钮 | 无 | `UBS_CONNECTS_POLL_THREAD_NUM` | `UBS_CONNECTS_POLL_THREAD_NUM` |

### 1.2 共享线程数

`UBS_CONNECTS_POLL_THREAD_NUM`（env 同名，默认 `1`）半异步与全异步共用：

- `half_async`时：作为 `ExecutorService` 的 worker 数；
- `full_async`时：作为 `ConnDispatcher` 的 poll 线程数。

---

## 2. 整体框架

### 2.1 分层视图

```mermaid
flowchart TB
    APP["应用 / brpc"] --> API["POSIX API 入口<br/>ubsocket_sock.cpp<br/>connect / accept / close / epoll_ctl"]
    API --> SB["SocketBase<br/>会话对象、状态、epoll 关联"]

    SB --> SYNC["同步与半异步设施<br/>Connector / Acceptor<br/>ConnectorOps / AcceptorOps"]
    SB --> ASYNC["全异步设施<br/>ConnectAsync / CreateConnOps<br/>UBConnOpsBase / UrmaConnOps"]

    SYNC --> URMA["UrmaSocket<br/>CreateUrmaResources<br/>BuildLocalSegExInfo / ImportPeerSegments<br/>CommitRemotePeer / ExchangeSocketResources"]
    ASYNC --> URMA

    ASYNC --> REACTOR["ConnDispatcher / ConnReactorThread<br/>共享 poll 池、eventfd、负载均衡"]
    SYNC --> POOL["ExecutorService<br/>半异步 accept worker"]

    API --> SET["ArraySet Socket<br/>ArraySet EventPoll"]
```

### 2.2 核心组件职责

| 组件 | 位置 | 职责 |
|------|------|------|
| `ubsocket_connect` / `ubsocket_accept` | `csrc/ubsocket_sock.cpp` | POSIX 入口；`UBS_NATIVE_TCP_MODE` 透传；Client 全异步分流；accept 的异步结果出队 |
| `SocketBase` | `core/ubsocket_socket.{h,cpp}` | 会话对象；持有 `Connector` / `Acceptor`；连接状态、`connect_error_`、延迟 epoll 注册 |
| `Connector` | `core/ubsocket_socket_connector.{h,cpp}` | 同步 Client 建链骨架：`PrepareConnect -> Negotiate -> CreateSocketResources` |
| `Acceptor` | `core/ubsocket_socket_acceptor.{h,cpp}` | 同步 / 半异步 / 全异步 Server 入口分流；`DoAccept` 同步握手；`ready_queue` 出队 |
| `ConnectorOps` | `core/ubsocket_socket_connector.h` | 传输层同步 Client 操作接口 |
| `AcceptorOps` | `core/ubsocket_socket_acceptor.h` | 传输层同步 Server 操作接口 |
| `UrmaConnectorOps` | `core/urma/urma_socket_connector_ops.{h,cpp}` | URMA Client 同步协商与资源交换 |
| `UrmaAcceptorOps` | `core/urma/urma_socket_acceptor_ops.{h,cpp}` | URMA Server 同步协商与资源交换 |
| `UrmaSocket` | `core/urma/urma_socket.{h,cpp}` | URMA 数据面资源；同步 `ExchangeSocketResources` 与异步分步接口 |
| `UBConnOpsBase` | `core/ubsocket_conn_ops_base.{h,cpp}` | 全异步状态机基类：fd、增量读、暂存待发、Abort、超时、close 策略 |
| `UrmaConnOps` | `core/urma/urma_conn_ops.{h,cpp}` | Client / Server 统一全异步状态机实现 |
| `ConnDispatcher` | `core/ubsocket_conn_reactor.{h,cpp}` | 进程级共享建链分发器；按负载选线程 |
| `ConnReactorThread` | 同上 | 单 poll 线程：eventfd + 连接 fd 数组 + 状态机 `Execute` |
| `ConnEventFdTable` | 同上 | 线程 eventfd 到负载的映射，用于负载均衡 |
| `ExecutorService` | `common/ubsocket_thread_pool.{h,cpp}` | 半异步 accept 的阻塞任务线程池 |
| `UbsocketWakeupEvent` | `core/ubsocket_wakeup_event.{h,cpp}` | 异步 accept 完成时唤醒应用 epoll |
| `ArraySet<Socket>` | `common/ubsocket_set.h` | fd 到 `Socket` 对象的全局映射；降级时替换实现 |
| `EventPoll` / `UrmaEventPoll` | `core/ubsocket_event_epoll.*`、`core/urma/urma_event_epoll.*` | 应用 epoll 注册；支持建链期延迟注册 |

### 2.3 模式分流总览

```mermaid
flowchart TD
    C0["应用调用 connect(fd, addr)"] --> C1{"UBS_NATIVE_TCP_MODE?"}
    C1 -->|"是"| C2["LibcApi::connect 直接透传"]
    C1 -->|"否"| C3{"fd 在 ArraySet 中?"}
    C3 -->|"否"| C4["UBS_DIRECT_IO_ENABLE 时透传<br/>否则 -1 / EBADF"]
    C3 -->|"是"| C5{"FULL_ASYNC 且 非阻塞 fd<br/>且 非 TFO 且 非纯 TCP?"}
    C5 -->|"是"| C6{"当前已 CONNECTING?"}
    C6 -->|"是"| C7["LibcApi::connect 透传<br/>得到 EALREADY / EISCONN"]
    C6 -->|"否"| C8["ConnectAsync<br/>CreateConnOps + Submit<br/>返回 -1 / EINPROGRESS"]
    C5 -->|"否"| C9["同步 Connector::Connect<br/>half_async 的 Client 也走这里"]

    A0["应用调用 accept(listen_fd)"] --> A1{"mode != SYNC 且<br/>ready_queue 非空?"}
    A1 -->|"是"| A2["TryPopAsyncReadyFd<br/>直接返回已建链 fd"]
    A1 -->|"否"| A3["LibcApi::accept"]
    A3 --> A4{"fd 有效且是 UB 连接?"}
    A4 -->|"否"| A5["RawSocket::SetRawSocket<br/>返回纯 TCP fd"]
    A4 -->|"是"| A6{"建链模式"}
    A6 -->|"FULL_ASYNC"| A7["InitWakeupEvent<br/>CreateConnOps + Submit<br/>返回 -1 / EAGAIN"]
    A6 -->|"HALF_ASYNC"| A8["InitWakeupEvent<br/>ExecutorService 投递<br/>返回 -1 / EAGAIN"]
    A6 -->|"SYNC"| A9["ProcessUBConnection<br/>同步握手后返回 fd"]
```

**关键点**：

- `half_async` 的 Client 没有半异步实现，走同步 `Connector::Connect`。
- 全异步 Client 只接收**非阻塞 fd、非 TFO、非纯 TCP** 的连接；TFO 会临时切阻塞，不能进入共享 poll 线程。
- 异步 accept 提交失败会回退同步 `ProcessUBConnection`，避免丢连接。

---

## 3. 控制面协议

### 3.1 TCP 连接前置

UBSocket 支持两种 UB 识别方式：

| 握手模式 | 配置 | Client 行为 | Server 行为 |
|----------|------|-------------|-------------|
| `UB_SOCK_OPT`（默认） | `UBS_OPT_LINK_HANDSHAKE_ENABLE=true` | `setsockopt(TCP_UB_SOCKET_HANDSHAKE)` 后 `connect()` | `listen` 前设置同一 sockopt；内核标记 UB 连接 |
| `TFO` | `UBS_OPT_LINK_HANDSHAKE_ENABLE=false` | 临时切阻塞，`sendto(MSG_FASTOPEN)` 携带 8B magic；无 Cookie 时新建 fd 重试并 `dup3` | `accept` 后先消费 SYN 前导 magic，再进入长度前缀帧解析 |

说明：

- `UB_SOCK_OPT` 若内核不支持（`ENOPROTOOPT` / `EOPNOTSUPP`），会一次性把全局模式切到 TFO。
- TFO 的 SYN 前导只携带 `CONTROL_PLANE_PROTOCOL_NEGOTIATION` magic（8B），**版本号在 `UrmaNegotiateReq` body 中**。
- 非 UB 连接（`SocketConnHelper::IsUbsConnection(fd) == false`）直接替换为 `RawSocket(SOCK_TYPE_TCP)`，
  后续完全走 libc 语义，不再进入 URMA 控制面。

### 3.2 三轮控制面交换

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant S as Server
    C->>S: TCP 建连（UB_SOCK_OPT 或 TFO SYN 前导 magic 8B）
    S-->>C: TCP 建连完成
    C->>S: 4B body_len + UrmaNegotiateReq
    S-->>C: 4B body_len + UrmaNegotiateRsp
    Note over C,S: 协商版本、trans_mode、buf_size、conn_flag、context、conn_id
    Note over C,S: 双方创建 URMA 资源并组 local seg
    C->>S: local seg
    S-->>C: local seg
    Note over C,S: ImportRemoteJetty + store_remote_target_seg + 预投空 recv WR
    C->>S: ack Result 4B
    S-->>C: ack Result 4B
    Note over C,S: CommitRemotePeer + BIND_REMOTE 连接可用
```

#### 控制面消息

| 消息 | 方向 | 格式 | 主要内容 |
|------|------|------|----------|
| `UrmaNegotiateReq` | Client -> Server | `[4B body_len][body]` | 版本、`trans_mode`、收发 buf KB、`conn_flag`、context 健康列表、对端上次坏链 `last_conn_id` |
| `UrmaNegotiateRsp` | Server -> Client | `[4B body_len][body]` | `ret_code`、协商版本、`trans_mode`、buf KB、`conn_flag`、选中的 context index、分配的 `conn_id` |
| local seg | 双向 | 裸 `UrmaSockSegExInfo`（约 408B） | 本端 jetty、token、send/recv buf、pool 起始地址、`urma_seg_t` |
| ack | 双向 | 裸 `Result`（4B） | 本端导入结果 |

> URMA 控制面在非 TFO 模式下**没有 magic**：`UrmaAcceptorOps::ValidateProtocol` 对非 TFO 直接返回成功，
> 双方直接从长度前缀帧开始。

#### 协商内容

- **版本**：`UBS_PROTOCOL_VERSION`；Major 不一致时 Server 回 `selected_context_index = -1` 的 rsp，
  并在 `negotiated_version` 中携**本端版本号**（不能发 0），Client 据此降级 TCP。
- **传输模式**：`std::min(peer trans_mode, local UBS_TRANS_MODE)`。
- **缓冲大小**：两端 `UBS_CONNECTS_BUF_DEFAULT_KB` 必须一致，否则 Server 回 `ret_code != 0`。
- **context**：Client 上报本端 context 健康列表，Server 通过 `SelectContext` 选健康 pair，并在 rsp 中返回 index。
- **坏链清理**：Client 在 req 中携带该对端上次坏链的 `conn_id`，Server 用它清理陈旧连接。
- **conn_id**：Server 通过 `AllocConnId()` 分配，Client 从 rsp 获取。

### 3.3 超时常量

| 常量 | 值 | 用途 |
|------|----|------|
| `NEGOTIATE_ACCEPT_TIMEOUT_MS` | 10ms | 同步 / 半异步 Server worker 等 Client 协商请求（快速失败） |
| `NEGOTIATE_REPLY_TIMEOUT_MS` | 2000ms | Client 等 Server 协商响应；全异步 Client 在 `kWaitNegotiate` 阶段也使用该预算 |
| `CONTROL_PLANE_TIMEOUT_MS` | 2000ms | 段信息 / ack 交换阶段的单次收发预算 |
| `CONN_IDLE_TIMEOUT_MS` | 10000ms | 全异步连接空闲超时默认值 |

> 同步路径的 `SendLengthPrefixed` / `RecvLengthPrefixed` / `SendSocketData` / `RecvSocketData` 都带超时，
> 不会无限阻塞。全异步路径用非阻塞 fd + reactor 有效时钟做超时回收。

### 3.4 降级为纯 TCP

降级由返回码中的 `UBS_DEGRADABLE_MASK` 驱动：

```cpp
inline bool IsDegradable(Result result)
{
    return (result & static_cast<Result>(UBS_DEGRADABLE_MASK)) != 0;
}
```

| 路径 | 降级动作 |
|------|----------|
| 同步 Client | `Connector::Connect` 中 `IsDegradable(ret)` -> `RawSocket::SetRawSocket(fd, SOCK_CREATE_TYPE_CONNECT)`，返回成功 |
| 同步 Server | `DoAccept` 中 `IsDegradable(ret)` -> `RawSocket::SetRawSocket(fd, SOCK_CREATE_TYPE_ACCEPT)` |
| 半异步 Server | worker 内 `DoAccept` 同上；`ready_queue` 中返回的是降级后的 fd |
| 全异步 Client | `UrmaConnOps::ClientOnConnFailed` 中 `degradable_` -> `DegradeToTcp()`，置 `connect_error_ = 0` 并补投可写 |
| 全异步 Server | 版本 mismatch 时在协商阶段直接 `DegradeToTcp(SOCK_CREATE_TYPE_ACCEPT)` 并返回 `kDone` |

降级后 `ArraySet<Socket>[fd]` 被替换为 `RawSocket`，应用看到的 fd 仍是同一个，后续 `epoll_ctl` / `readv` /
`writev` 全部走 libc。

---

## 4. 同步建链（`ConnMode::SYNC`）

同步模式下，应用线程自己完成 TCP 建连和全部 URMA 控制面交换。

### 4.1 Server 同步 accept

```mermaid
flowchart TD
    A["应用调用 accept(listen_fd)"] --> B["Acceptor::Accept"]
    B --> C{"mode != SYNC 且 ready_queue 有 fd?"}
    C -->|"是"| D["TryPopAsyncReadyFd<br/>返回已建链 fd"]
    C -->|"否"| E["LibcApi::accept"]
    E --> F{"fd 有效?"}
    F -->|"否"| G["返回 -1，保留 EAGAIN / EINTR 等 errno"]
    F -->|"是"| H{"IsUbsConnection(fd)?"}
    H -->|"否"| I["RawSocket::SetRawSocket<br/>返回纯 TCP fd"]
    H -->|"是"| J["ProcessUBConnection"]
    J --> K["SetNonBlocking + ValidateProtocol"]
    K --> L["DoAccept"]
    L --> M["eventfd + SocketBase::Create(UrmaSocket)<br/>PrepareConnect + Negotiate<br/>ArraySet OverrideItem<br/>CreateSocketResources"]
    M --> N{"结果"}
    N -->|"成功"| O["create_type = SOCK_CREATE_TYPE_ACCEPT<br/>建链完成 返回 fd"]
    N -->|"可降级"| P["RawSocket::SetRawSocket<br/>返回 fd"]
    N -->|"不可降级"| Q["清理 ArraySet / eventfd<br/>返回错误"]
    O --> R["恢复原阻塞态<br/>返回 fd"]
    P --> R
```

关键调用链：

```text
ubsocket_accept(fd)
 └─ SocketBase::Accept
     └─ Acceptor::Accept
         ├─ TryPopAsyncReadyFd                 // 非 SYNC 模式才尝试
         ├─ LibcApi::accept                    // 同步取 TCP 连接
         └─ ProcessUBConnection                // 仅 UB 连接
             ├─ SocketConnHelper::SetNonBlocking
             ├─ AcceptorOps::ValidateProtocol  // 仅 TFO 校验 magic
             └─ Acceptor::DoAccept
                 ├─ eventfd
                 ├─ SocketBase::Create(..., SOCK_TYPE_URMA)
                 ├─ AcceptorOps::PrepareConnect
                 ├─ AcceptorOps::Negotiate
                 ├─ ArraySet<Socket>::OverrideItem
                 └─ AcceptorOps::CreateSocketResources
                     ├─ UrmaSocket::InitBufs
                     ├─ UrmaSocket::GenerateSocketCommOps
                     └─ UrmaSocket::ExchangeSocketResources(send_first = false)
```

要点：

- 握手期间 fd 被临时设为非阻塞，但 `SocketConnHelper` 内部用 `poll` + 超时模拟阻塞语义；
  `ProcessUBConnection` 结束后恢复原阻塞态。
- `DoAccept` 失败且不可降级时，会清理 `ArraySet` 和 eventfd；`ProcessUBConnection` 仍返回 `true`，
  但调用方拿到的 fd 已不可用，属于错误兜底路径。
- 同步 Server 的 `accept()` 返回时，URMA 资源、jetty 导入、`BIND_REMOTE` 均已完成。

### 4.2 Client 同步 connect

```mermaid
flowchart TD
    A["应用调用 connect(fd, addr)"] --> B["ubsocket_connect"]
    B --> C["SocketBase::Connect"]
    C --> D["Connector::Connect"]
    D --> E["ConnectorOps::PrepareConnect"]
    E --> F{"握手模式"}
    F -->|"UB_SOCK_OPT"| G["setsockopt TCP_UB_SOCKET_HANDSHAKE<br/>LibcApi::connect"]
    F -->|"TFO"| H["临时阻塞 + sendto MSG_FASTOPEN<br/>必要时新建 fd + dup3"]
    F -->|"其他"| I["LibcApi::connect"]
    G --> J["SetTcpNoDelay / 非阻塞则恢复"]
    H --> J
    I --> J
    J --> K["ConnectorOps::Negotiate<br/>SendLengthPrefixed + RecvLengthPrefixed"]
    K --> L{"成功?"}
    L -->|"否"| M{"IsDegradable?"}
    M -->|"是"| N["RawSocket::SetRawSocket<br/>返回成功"]
    M -->|"否"| O["返回失败"]
    L -->|"是"| P["ConnectorOps::CreateSocketResources<br/>InitBufs + GenerateSocketCommOps<br/>+ ExchangeSocketResources(send_first = true)"]
    P --> Q{"成功?"}
    Q -->|"是"| R["create_type = SOCK_CREATE_TYPE_CONNECT<br/>返回 0"]
    Q -->|"否"| M
```

关键调用链：

```text
ubsocket_connect(fd, addr)
 └─ SocketBase::Connect
     └─ Connector::Connect
         ├─ ConnectorOps::PrepareConnect       // TCP 握手
         ├─ ConnectorOps::Negotiate            // 版本 / buf / context 协商
         ├─ ConnectorOps::CreateSocketResources
         │   ├─ UrmaSocket::InitBufs
         │   ├─ UrmaSocket::GenerateSocketCommOps
         │   └─ UrmaSocket::ExchangeSocketResources(send_first = true)
         └─ IsDegradable -> RawSocket::SetRawSocket
```

要点：

- 非阻塞 fd 上 `connect` 返回 `EINPROGRESS` / `EALREADY` 会被归一为 `UBS_OK`，后续 `Negotiate` 的
  `SendLengthPrefixed` 用 `poll` 等待可写，因此不会直接失败。
- `EISCONN` 视为 TCP 已连接，继续协商。
- 其他 errno（`EINTR` / `EADDRNOTAVAIL` / `EHOSTUNREACH` 等）直接返回失败，不进入 UB 握手。
- `Connector::Connect` 结束时会把 fd 恢复为调用前的阻塞属性。

## 5. 半异步建链（`ConnMode::HALF_ASYNC`）

半异步**只作用于 Server accept**；Client 侧不支持半异步，`ubsocket_connect` 直接走同步 `Connector::Connect`。

### 5.1 启动

`ubsocket_init` 在 `GetConnMode() == ConnMode::HALF_ASYNC` 时启动进程级 `ExecutorService`：

```cpp
if (GlobalSetting::GetConnMode() == ConnMode::HALF_ASYNC) {
    if (!ExecutorService::GetExecutorService()->Start()) {
        UBS_VLOG_WARN("executor service start failed, half_async accept falls back to sync\n");
    }
}
```

`ExecutorService::Start` 使用 `UBS_CONNECTS_POLL_THREAD_NUM` 作为 worker 数。

### 5.2 Accept 流程

```mermaid
sequenceDiagram
    autonumber
    participant APP as 应用线程
    participant ACC as Acceptor
    participant POOL as ExecutorService worker
    participant PEER as 对端
    APP->>ACC: accept(listen_fd)
    ACC->>ACC: LibcApi::accept + IsUbsConnection
    ACC->>ACC: InitWakeupEvent
    Note over ACC: 把 ready eventfd 注册到 listen_fd 所在 epoll
    ACC->>POOL: Execute(lambda: ProcessUBConnection)
    ACC-->>APP: -1 errno=EAGAIN
    POOL->>PEER: TCP 已完成；阻塞式完成 URMA 三轮交换
    POOL->>ACC: ready_queue.push(fd, addr, addrlen)
    POOL->>ACC: WakeUpReadyEventFd(listen_fd)
    ACC-->>APP: epoll_wait 返回 listen_fd 的 EPOLLIN
    APP->>ACC: accept(listen_fd)
    ACC-->>APP: TryPopAsyncReadyFd 返回已建链 fd
```

细节：

1. `Acceptor::Accept` 先走同步 `libc accept` 拿到 TCP fd，并判断是否 UB 连接。
2. `InitWakeupEvent()` 为当前 listener 初始化 `wakeup_event_`：
   - 在 listen fd 所在 epoll 上注册 ready eventfd；
   - 把回调挂到 `EventPoll` 的 wakeup 表；
   - 初始化失败则本次 accept 回退同步 `ProcessUBConnection`。
3. 提交任务前 `asyncTaskNum.fetch_add(1)`；提交失败回滚并回退同步。
4. worker 内调用与同步 Server 完全相同的 `ProcessUBConnection`：
   - 握手是阻塞式的（内部 `poll` + 超时）；
   - 每个连接占用一个 worker，因此并发上限受 `ExecutorService` worker 数约束。
5. `ProcessUBConnection` 返回 `true` 后，把 `(fd, addr, addrlen)` 放入
   `ubSocket_async_accept_info.ready_queue`，并写 `wakeup_event_` 的 eventfd；
   协议校验失败返回 `false` 时 fd 已被关闭，不会入队。
6. 应用 epoll 被唤醒后再次调用 `accept`，`TryPopAsyncReadyFd` 从队列取 fd 返回。


## 6. 全异步建链（`ConnMode::FULL_ASYNC`）

全异步模式把 Server accept 和 Client connect 的握手都交给**进程级共享建链 poll 线程池**：
`ConnDispatcher` + `ConnReactorThread`。应用线程只负责提交和收完成事件。

### 6.1 启动与线程模型

`ubsocket_init` 在 `GetConnMode() == ConnMode::FULL_ASYNC` 时启动共享池：

```cpp
if (GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC) {
    result = ConnDispatcher::Instance().Start(GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
    if (result != UBS_OK) {
        UBS_VLOG_WARN("conn dispatcher start failed, ret: %d, fallback to sync conn\n", result);
    }
}
```

每个 `ConnReactorThread`：

- 创建专属 `eventfd`；
- 注册到 `ConnEventFdTable`（用于负载均衡）；
- 进入 `poll` 循环，监听 eventfd + 本线程负责的所有连接 fd；
- 连接一旦分配即**固定在该线程**（fd 亲和），状态机单线程推进，无需锁。

`ConnDispatcher::Submit`：

1. `ConnEventFdTable::GetLeastLoadedIndex()` 选负载最轻线程；
2. 调用方先经工厂 `SocketBase::CreateConnOps(...)` 创建 `UBConnOpsBase`；
3. `ConnReactorThread::AddConnection`：插入 `conn_ops_map_` -> `IncLoad` -> fd 置非阻塞 ->
   入 `event_queue_` -> 写 eventfd 唤醒。

### 6.2 poll 线程主循环

```mermaid
flowchart TD
    S["RunLoop 开始"] --> T["ScanTimeoutConnections<br/>计算最近 deadline"]
    T --> P["LibcApi::poll<br/>eventfd + socket fd 数组"]
    P --> Q{"poll 返回值"}
    Q -->|"负值且 EINTR"| S
    Q -->|"负值且已 Stop"| E["退出"]
    Q -->|"0"| S
    Q -->|"正值"| R["记录 begin_ms<br/>计算 effective_now_ms"]
    R --> U["遍历就绪 fd"]
    U --> V{"eventfd?"}
    V -->|"是"| W["HandleEventFd<br/>消费计数 + Cancel 队列 + 新连接队列"]
    V -->|"否"| X["HandleSocketFd<br/>ops->Execute(effective_now_ms)"]
    W --> Y{"Execute 结果"}
    X --> Y
    Y -->|"kPending"| Z["保留监听<br/>WantsWritable 时追加 POLLOUT"]
    Y -->|"kDone / kFailed"| F["FinishConnection<br/>移出监听 + 清映射 + 收尾"]
    Z --> AA["busy_ms_ += 处理耗时"]
    F --> AA
    AA --> S
```

**有效时钟**：

```cpp
uint64_t ConnReactorThread::EffectiveNow() const
{
    uint64_t now_ms = SocketConnHelper::GetTimeMs();
    return (now_ms > busy_ms_) ? (now_ms - busy_ms_) : 0;
}
```

`busy_ms_` 只累计“处理就绪 fd”的耗时（包括内联重活），不累计 poll 等待时间。
这样线程忙于连接 A 的内联重活时，等待对端的连接 B 不会被误判为空闲超时。

### 6.3 统一状态机

Client / Server 共用一套 `ConnState`（`core/ubsocket_conn_types.h`）：

```cpp
enum class ConnState : uint8_t {
    kWaitTcpConnect = 0, // 仅 Client：非阻塞 TCP 握手 + SO_ERROR
    kWaitNegotiate,      // Client 等 Rsp / Server 等 Req
    kWaitPeerRes,        // 双方：发 local seg / 收 peer seg
    kWaitPeerAck,        // 双方：发 ack / 收 peer ack
    kConnEstablished,    // 终态
    kConnFailed,         // 终态
};
```

`UBConnOpsBase::Execute` 是 poll 线程唯一入口：

```cpp
ConnStageResult UBConnOpsBase::Execute(uint64_t effective_now_ms)
{
    last_active_ms_ = effective_now_ms;
    if (IsAborted()) {
        return ConnStageResult::kFailed;
    }
    switch (State()) {
        case ConnState::kWaitTcpConnect: return DoWaitTcpConnect();
        case ConnState::kWaitNegotiate:  return DoWaitNegotiate();
        case ConnState::kWaitPeerRes:    return DoWaitPeerRes();
        case ConnState::kWaitPeerAck:    return DoWaitPeerAck();
        case ConnState::kConnEstablished: return ConnStageResult::kDone;
        case ConnState::kConnFailed:      return ConnStageResult::kFailed;
    }
    return ConnStageResult::kFailed;
}
```

```mermaid
stateDiagram-v2
    [*] --> kWaitTcpConnect: Client 初始态
    [*] --> kWaitNegotiate: Server 初始态

    kWaitTcpConnect --> kWaitNegotiate: POLLOUT 且 SO_ERROR 为 0
    kWaitTcpConnect --> kConnFailed: SO_ERROR 非 0 或超时

    kWaitNegotiate --> kWaitPeerRes: 收满对端协商帧 内联建资源
    kWaitNegotiate --> kConnEstablished: Server 版本 mismatch 带内降级 TCP
    kWaitNegotiate --> kConnFailed: 版本 参数 或资源失败

    kWaitPeerRes --> kWaitPeerAck: 收满 peer seg 内联导入对端
    kWaitPeerRes --> kConnFailed: IO 或导入失败

    kWaitPeerAck --> kConnEstablished: 收满 ack 内联 CommitRemotePeer
    kWaitPeerAck --> kConnFailed: IO 或 Commit 失败

    kConnEstablished --> [*]
    kConnFailed --> [*]
```

### 6.4 阶段拆分

| 状态 | Client | Server | 收满后内联重活 |
|------|--------|--------|----------------|
| `kWaitTcpConnect` | `PrepareConnect` 发起非阻塞 `connect`，置 `wants_writable_`；`POLLOUT` 后 `getsockopt(SO_ERROR)`；构造 `UrmaNegotiateReq` | 不进入 | 无 |
| `kWaitNegotiate` | 续发 `NegotiateReq`；增量读 `NegotiateRsp`；校验版本 / context / buf | 消费 TFO 前导；增量读 `NegotiateReq`；构建并续发 `NegotiateRsp` | Client：`GenerateSocketCommOps` + `CreateUrmaResources` + `BuildLocalSegExInfo`<br/>Server：`EnsureSocketCreated` + `ApplyNegotiatedConfig` + `CreateUrmaResources` + `BuildLocalSegExInfo` |
| `kWaitPeerRes` | 续发 local seg；读 peer seg | 同 Client；额外先 `RegisterSocket` | `ImportPeerSegments`，暂存 ack |
| `kWaitPeerAck` | 续发 ack；读 peer ack | 同 Client | `CommitRemotePeer`；Server 置 `ESTABLISHED` 并恢复原阻塞态 |
| `kConnEstablished` | `OnConnDone`：置 `ESTABLISHED`、`writable_ready_=true`、延迟 epoll 注册 | 阶段内已完成状态切换 | 无 |
| `kConnFailed` | `OnConnFailed`：降级或记录 `connect_error_` / `EPOLLERR` | `OnConnFailed`：清理 `ArraySet` | 无 |

**执行形态**（每次 `Execute`）：

```text
Execute()
  ├─ 若有 pending_send_buf_：FlushPendingSend()
  │    └─ EAGAIN -> 置 wants_writable_，返回 kPending
  ├─ 非阻塞增量 recv 本阶段消息
  │    └─ 半包 -> 返回 kPending
  ├─ 收满 -> 当前 poll 线程内联执行本地重活
  │    ├─ 失败 -> kFailed
  │    └─ 成功 -> 下一阶段待发帧暂存 pending_send_buf_，切 state
  └─ 返回 kPending，等下一次 POLLIN / POLLOUT
```

要点：

- 重活只在 recv 收满后执行，且只调用本地方法（建资源、导入段、Commit）；
- 重活内**不发起阻塞 send/recv**，控制面帧一律暂存 `pending_send_buf_`，由后续 `Execute` 非阻塞续发；
- 暂存后必须置 `wants_writable_`，否则 reactor 只监听 `POLLIN`，双方互等 seg / ack 会死锁；
- 不存在“重活在途”状态，`Execute` 返回时状态必为某个等待态或终态。

### 6.5 全异步 Server 运行时

```mermaid
sequenceDiagram
    autonumber
    participant APP as 应用线程
    participant API as API_SocketBase
    participant POLL as ConnReactorThread
    participant PEER as 对端
    APP->>API: accept(listen_fd)
    API->>API: LibcApi::accept + IsUbsConnection
    API->>API: InitWakeupEvent
    API->>POLL: CreateConnOps(kServer) + Submit
    API-->>APP: -1 errno=EAGAIN
    POLL->>PEER: 非阻塞 TCP + 三轮 URMA 控制面交换
    Note over POLL: 收满一帧后内联建资源 / 导入 / Commit
    POLL->>POLL: FinishConnection kDone
    POLL->>API: OnConnDone + done_cb
    API->>API: ready_queue.push + WakeUpReadyEventFd
    API-->>APP: epoll_wait 返回 listen_fd 的 EPOLLIN
    APP->>API: accept(listen_fd)
    API-->>APP: TryPopAsyncReadyFd 返回 ESTABLISHED fd
```

与半异步的区别：

- 半异步 worker 内执行**同步** `ProcessUBConnection`；
- 全异步 poll 线程内执行**非阻塞状态机**，一个线程可同时推进成百上千个连接；
- 全异步 Server 不使用 `ExecutorService`。

### 6.6 全异步 Client 运行时

```mermaid
sequenceDiagram
    autonumber
    participant APP as 应用线程
    participant API as API_SocketBase
    participant POLL as ConnReactorThread
    participant PEER as 对端
    APP->>API: connect(fd, addr)（非阻塞 fd）
    API->>API: State = SOCK_STAT_CONNECTING<br/>SetWritableReady(false)<br/>SetEvents(0)
    API->>POLL: ConnectAsync + CreateConnOps(kClient) + Submit
    API-->>APP: -1 errno=EINPROGRESS
    APP->>API: epoll_ctl(ADD, fd, EPOLLOUT)
    API->>API: 建链中延迟注册<br/>只记录 pending epoll，不碰内核
    POLL->>PEER: 非阻塞 TCP + 三轮 URMA 控制面交换
    POLL->>API: OnConnDone
    API->>API: State = ESTABLISHED<br/>writable_ready_ = true<br/>RegisterPendingEpollAdd
    API-->>APP: epoll_wait 返回 EPOLLOUT
```

Client 全异步的 POSIX 语义：

- `connect()` 立即返回 `-1` + `errno = EINPROGRESS`（与 libc 非阻塞 connect 一致）。
- 建链中再次 `connect()` 直接透传 libc，得到 `EALREADY` / `EISCONN` / `0`，**不会重复提交状态机**。
- 建链中 `epoll_ctl(ADD/MOD/DEL)` **延迟注册**：
  - 只记录应用的 `EventPoll*`、`events`、`data`；
  - 收尾时按最终类型（URMA / 降级 TCP / 失败）注册；
  - 写 pending 与读状态、切终态与读 pending 构成双重检查，保证事件不丢。
- 建链中 `readv` / `writev`（经 `SocketBase::ReadV` / `WriteV`）返回 `-1`，
  `errno = connect_error_ ?: EAGAIN`，不会落入 UB 数据路径。
- 失败时：
  - 可降级：替换为 `RawSocket(SOCK_TYPE_TCP)`，视为成功，补投 `EPOLLOUT`；
  - 不可降级：`State = SOCK_STAT_CLOSE`，记录 `connect_error_`，通过 `NotifyConnectFailed` 把 `EPOLLERR`
    并入待注册事件唤醒应用。
- 建链中 `close(fd)`：先 `ConnDispatcher::Cancel(fd)`，再走 `ArraySet` 注销与 close；
  reactor 不负责 close 应用 fd（`CloseOnFailure() == false`）。

### 6.7 完成、超时与取消

| 场景 | 处理 |
|------|------|
| 成功 | `FinishConnection(kDone)` -> `OnConnDone()` -> `done_cb`（Server 把 fd 放入 `ready_queue` 并唤醒 epoll） |
| 失败 | `Abort()` -> `OnConnFailed()` -> Server 按 `CloseOnFailure()` close accept fd；Client 不 close 应用 fd |
| 空闲超时 | `ScanTimeoutConnections` 用 `EffectiveNow() - last_active_ms_ > IdleTimeoutMs()`，记 `ETIMEDOUT` 后按失败收尾 |
| Client 等协商响应 | `UrmaConnOps::IdleTimeoutMs()` 在 `kWaitNegotiate` 阶段返回 `NEGOTIATE_REPLY_TIMEOUT_MS`（2s） |
| 建链中 close | `ConnDispatcher::Cancel(fd)`：置 `Abort()`，异步从 poll 数组与映射移除 |
| `ubsocket_uninit` | `ConnDispatcher::Stop()` 先于 `UrmaBackend::UnInit()`，避免“释放后仍 poll” |

---

## 7. 三种模式对比与选型

| 维度 | `sync` | `half_async` | `full_async` |
|------|--------|--------------|--------------|
| 应用线程阻塞 | 是 | Server 否 / Client 是 | 否 |
| 单连接握手线程 | 应用线程 | 一个 worker | 共享 poll 线程 |
| 并发模型 | 一线程一连接 | 一 worker 一连接 | 一 poll 线程多连接 |
| 线程数开销 | 无额外线程 | 随并发增长 | 固定 `UBS_CONNECTS_POLL_THREAD_NUM` |
| 完成通知 | 函数返回 | ready_queue + eventfd | Server 同左；Client 延迟 epoll |
| Client 支持 | 是 | 否（回退 sync） | 是（非阻塞 + 非 TFO + URMA） |

---
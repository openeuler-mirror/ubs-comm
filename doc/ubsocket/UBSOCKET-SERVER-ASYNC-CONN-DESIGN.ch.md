# UBSocket Server 侧全异步建链设计文档

> **作用**：描述 Server 侧 `accept` 全异步建链（`full_async`）的实现，以及它与 `half_async` / `sync`
> 的关系。
>
> **当前实现要点**：
> 1. 建链模式只由 `GlobalSetting::UBS_CONNECTS_MODE`（env/gflag `UBS_CONNECTS_MODE`）决定；
>    Server 侧 `sync` / `half_async` / `full_async` 三档都可用。
> 2. Server / Client 共用一个进程级 `ConnDispatcher` poll 池；URMA 传输层统一为 `UrmaConnOps`，
>    不再有独立的 `UBServerConnOps` / `UrmaServerConnOps`。
> 3. 全异步路径不使用 `ExecutorService`；`ExecutorService` 只服务 `half_async` accept。
> 4. poll 线程内联执行 URMA 资源创建/导入等 ms 级重活，控制面帧暂存 `pending_send_buf_`
>    由后续 `Execute` 非阻塞续发。

---

## 1. 文档信息

| 项目 | 内容 |
|------|------|
| 需求 | UBSocket Server 侧建链全异步化，统一共享 poll 池 + 内联重活 |
| 目标传输层 | URMA（`csrc/core/urma/`，唯一 UB 传输后端） |
| 模式开关 | `GlobalSetting::UBS_CONNECTS_MODE`（`ConnMode` 枚举：`SYNC` / `HALF_ASYNC` / `FULL_ASYNC`） |
| 全异步判定 | `GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC` |
| poll 线程数 | `GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM`（env 同名，默认 1），Server/Client 共用 |
| 重活执行 | 无独立重活池：URMA 本地重活在 poll 线程内联执行 |
| 半异步 / ExecutorService | 仅 `HALF_ASYNC` 启动；`full_async` 不使用 |
| 共享池启动条件 | `GetConnMode() == ConnMode::FULL_ASYNC` |
| 设计原则 | 不改变建链协议与 brpc 侧 accept 语义，通过单一模式开关切换新老路径 |

---

## 2. 背景与目标

### 2.1 演进

早期 Server 侧把整个建链流程封装成阻塞任务提交线程池，每连接独占 worker 等对端回复，线程利用率低。
后续改为全异步状态机：poll 线程以 recv 为界驱动多个连接。

当前实现“**poll 线程内联重活 + 有效时钟 + 线程数旋钮**”：

- 只有涉及网络交互的阶段才非阻塞；
- 本地重活在当前 poll 线程同步完成；
- 控制面待发帧暂存，后续非阻塞续发；
- 无 `SubmitHeavyWork` / `completion_queue_` / 重活在途态。

### 2.2 目标

- **统一共享池**：进程内只保留一个全异步建链 poll 线程池，Server accept 与 Client connect
  都投递到同一个池，按负载均衡选线程。
- **两侧内联重活**：poll 线程收满一帧后在同一次 `Execute()` 内执行本地重活，不切换线程。
- **公共基类**：`UBConnOpsBase` 承载 fd / `AsyncConnBuffer` / `Abort` / `WantsWritable` /
  `SendControlNonBlocking` / `FlushPendingSend` / `pending_send_buf_` / 超时与 close 策略。
- **单一模式开关**：`UBS_CONNECTS_MODE` 同时决定 Server/Client 行为，不再保留逐项 API 开关。
- **单一线程旋钮**：`UBS_CONNECTS_POLL_THREAD_NUM` 同时服务 `half_async` 的 `ExecutorService`
  与 `full_async` 的 `ConnDispatcher`。
- 不改变建链协议。


## 3. 统一架构

### 3.1 共享 vs 角色差异

| 组件 | 归属 | Server/Client 差异 |
|------|------|--------------------|
| `ConnReactorThread` | 共享 | 无差异：poll 循环、event fd、fd 槽位、`event_queue_` / `cancel_queue_` |
| `ConnDispatcher` | 共享 | 无差异：按负载选线程、`Submit` / `Cancel` |
| `ConnEventFdTable` | 共享 | 无差异：统一最轻负载均衡 |
| `UBConnOpsBase` | 共享 | `CloseOnFailure()` 按角色区分；`IdleTimeoutMs()` 可被派生类覆盖 |
| `ConnStageResult` | 共享 | 仅 `kPending` / `kDone` / `kFailed` |
| `ConnState` | 共享 | 统一状态枚举；`kWaitTcpConnect` 仅 Client 进入 |
| `UrmaConnOps` | urma | Client / Server 统一实现，差异收敛为 `PrepareSocket` / `BeforeImportPeer` / `OnConnEstablished` |

依赖方向：通用层（`core/ubsocket_conn_*.{h,cpp}`）不得 `#include "urma/..."`；具体实现经工厂 `SocketBase::CreateConnOps(...)` 创建。

### 3.2 组件总览

| 组件 | 层级 | 职责 |
|------|------|------|
| `ConnStageResult` | 通用 | 阶段执行结果（`kPending` / `kDone` / `kFailed`） |
| `ConnState` | 通用 | 统一建链状态（Client/Server 共用） |
| `AsyncConnBuffer` | 通用 | 每连接非阻塞增量读缓冲（`CONN_CTRL_BUF_SIZE = 512`） |
| `LengthPrefixedReader` | 通用 | 长度前缀帧增量解析（跨版本安全） |
| `UBConnOpsBase` | 通用 | 状态机公共基类（fd / 缓冲 / 续发 / Abort / 超时 / close 策略） |
| `ConnEventFdTable` | 通用 | 全局 event fd 注册表（thread event fd -> 负载） |
| `ConnReactorThread` | 通用 | poll 线程：专属 event fd + 任务队列 + 监听 fd 数组 |
| `ConnDispatcher` | 通用 | 分发器：启动共享 poll 池、按负载最轻唤醒线程、`Submit` / `Cancel` |
| `UrmaConnOps` | urma | Server/Client 统一状态机实现（非阻塞 IO + 内联重活） |
| `Acceptor` | 通用 | accept 入口分流；全异步提交 reactor，半异步提交 `ExecutorService`，同步直接握手 |
| `UbsocketWakeupEvent` | 通用 | 异步 accept 完成时唤醒应用 epoll |
| `ExecutorService` | 通用 | 仅半异步 accept 的阻塞任务线程池 |

### 3.3 执行模型：poll 线程内联重活 + 非阻塞 IO

一次 `Execute()` 的通用形态（Server/Client 同构）：

```text
Execute()  [运行于共享 poll 线程]
  ├─ 若 pending_send_buf_ 非空：FlushPendingSend()        // 非阻塞续发
  │    └─ EAGAIN -> 置 wants_writable_，返回 kPending（reactor 追加 POLLOUT）
  ├─ 非阻塞增量 recv 对端本阶段消息
  │    └─ 半包(EAGAIN) -> 返回 kPending（fd 保留在监听数组）
  ├─ 收满 -> 在当前线程内联执行本地重活（建资源 / 导入对端 / 收尾）
  │    ├─ 失败 -> 返回 kFailed
  │    └─ 成功 -> 把下一阶段待发帧暂存 pending_send_buf_，切 state_
  └─ 返回 kPending（下一阶段由后续 POLLIN/POLLOUT 驱动）
```

关键点：

- 重活只在 recv 收满后执行，且只调用本地方法，不发起任何阻塞 IO。
- 重活结果若需发送，不在重活内发送，而是暂存 `pending_send_buf_`，由后续 `Execute()` 非阻塞续发。
- 由于重活在 poll 线程内联，不存在“重活在途”状态，`Execute()` 返回时 `state_` 必定是某个
  “等待 recv”态或终态。

### 3.4 总体架构

```mermaid
flowchart TD
    subgraph IN["入口"]
        SA["brpc accept -> Acceptor::Accept"]
        CA["应用 connect(fd, addr) 非阻塞"]
    end

    SA --> SD{"UB 连接 且 GetConnMode 为 FULL_ASYNC"}
    SD -->|"否"| SYNC["同步 / 半异步建链<br/>ProcessUBConnection 或 ExecutorService"]
    SD -->|"是"| SUB["SocketBase::CreateConnOps + ConnDispatcher::Submit"]

    CA --> CD{"FULL_ASYNC 且 非阻塞且非 TFO 且非 TCP"}
    CD -->|"否"| CSYNC["同步 Connector::Connect"]
    CD -->|"是"| SUB

    subgraph DISP["共享分发器 ConnDispatcher"]
        SUB --> LB["ConnEventFdTable 选负载最轻线程"]
        LB --> EQ["任务入该线程 event_queue 并写 event fd 唤醒"]
    end

    subgraph POOL["共享 poll 线程池 进程启动"]
        INIT["Start N 线程 每线程专属 event fd"]
        INIT --> REG["注册进 ConnEventFdTable"]
        REG --> LOOP["每线程 poll 循环"]
    end

    EQ --> LOOP

    subgraph POLL["poll 线程循环 核心"]
        LOOP --> P["poll 监听 event fd 加 socket fd 数组"]
        P --> Q{"遍历就绪 fd"}
        Q -->|"event fd"| R["read 消费计数 取 event_queue_ 新任务"]
        R --> T["加入监听数组 POLLIN"]
        T --> U["取 UBConnOpsBase 执行 Execute"]
        Q -->|"socket fd"| U
        U --> V{"Execute 返回值"}
        V -->|"kPending"| P
        V -->|"kDone"| X["移出监听 清映射 OnConnDone done_cb 通知"]
        V -->|"kFailed"| Y["移出监听 清映射 Abort OnConnFailed 按策略 close"]
        X --> P
        Y --> P
    end

    subgraph INLINE["内联重活 同一 poll 线程内完成"]
        U -. "收满后内联" .-> H1["CreateUrmaResources / BuildLocalSegExInfo / ImportPeerSegments"]
        H1 -. "暂存 pending_send_buf_" .-> U
    end
```

**读图要点**：Server/Client 只共享“分发器 + poll 池 + 通用基类”；两侧的重活都在 `Execute()` 内联，
不产生跨线程完成通知，因此没有 `completion_queue_`。

---

## 4. 协议序列

### 4.1 Server 侧 URMA 控制面序列

| 序号 | 方向 | 内容 | 格式 | 执行线程 |
|------|------|------|------|----------|
| R1 | recv | `UrmaNegotiateReq` | `[4B body_len][body]`（LengthPrefixed） | poll |
| S_rsp | send | `UrmaNegotiateRsp` | `[4B body_len][UrmaNegotiateRsp]`（major mismatch 时 `selected_context_index = -1`） | poll（非阻塞续发） |
| L1 | 本地 | `EnsureSocketCreated` + `ApplyNegotiatedConfig` + `CreateUrmaResources` + 组 local seg | — | **poll 内联** |
| S_local | send | local seg | 裸 `UrmaSockSegExInfo`（约 408B） | poll（非阻塞续发） |
| R2 | recv | peer seg | 裸 `UrmaSockSegExInfo` | poll |
| L2 | 本地 | `RegisterSocket`（ArraySet）+ `ImportPeerSegments` | — | **poll 内联** |
| S_ack | send | ack | 裸 `Result`（4B） | poll（非阻塞续发） |
| R3 | recv | peer_ret | 裸 `Result`（4B） | poll |
| L3 | 本地 | `CommitRemotePeer` + 置 `SOCK_STAT_ESTABLISHED` | — | **poll 内联** |

> 非 TFO 模式 URMA 控制面没有 magic，Server 直接从长度前缀帧开始。
> TFO 模式 Server 需先非阻塞消费 SYN 前导 magic(8B)，再进入长度前缀帧解析。

### 4.2 阶段拆分：三阶段

- **Server 全异步建链是三阶段，通过recv划分**：Server 的 fd 由 `accept` 返回时 TCP 连接已经建立，
  状态机直接从 `kWaitNegotiate` 开始，**不会进入 `kWaitTcpConnect`**。

下文描述 Server 的三阶段；每阶段内先由 poll 线程收帧 + 轻量应答，读满后在同一 poll 线程内联执行重活：

| 阶段 | 状态 | poll 动作 | 收满后内联重活 |
|------|------|-----------|----------------|
| 阶段一 | `kWaitNegotiate` | 收 R1 + 构建并续发 S_rsp | `EnsureSocketCreated` + `ApplyNegotiatedConfig` + `CreateUrmaResources` + `BuildLocalSegExInfo`（暂存 S_local） |
| 阶段二 | `kWaitPeerRes` | 续发 S_local + 收 R2 + 内联 `RegisterSocket` | `ImportPeerSegments`（暂存 S_ack） |
| 阶段三 | `kWaitPeerAck` | 续发 S_ack + 收 R3 | `CommitRemotePeer` + `ESTABLISHED` |

---

## 5. 核心类型设计

### 5.1 状态与返回值枚举

`ConnStageResult`（`csrc/core/ubsocket_conn_types.h`）：

```cpp
enum class ConnStageResult : uint8_t {
    kPending = 0, // 本阶段 recv 半包或非阻塞续发 EAGAIN，fd 保留在监听数组
    kDone,        // 建链完成，fd 移出监听 + 通知用户
    kFailed,      // 建链失败，fd 移出监听 + 清映射 + 按策略 close
};
```

`ConnState`（Server/Client 共用）：

```cpp
enum class ConnState : uint8_t {
    kWaitTcpConnect = 0, /* 仅 Client：非阻塞 TCP 握手 */
    kWaitNegotiate,      /* Server：等 UrmaNegotiateReq；Client：等 UrmaNegotiateRsp */
    kWaitPeerRes,        /* 双方：等 peer seg */
    kWaitPeerAck,        /* 双方：等 peer ack */
    kConnEstablished,    /* 终态 */
    kConnFailed,         /* 终态 */
};
```

超时：

```cpp
constexpr uint64_t CONN_IDLE_TIMEOUT_MS = 10000; /* 默认空闲超时 */
```

`UrmaConnOps::IdleTimeoutMs()` 对 Client 的 `kWaitNegotiate` 阶段返回
`NEGOTIATE_REPLY_TIMEOUT_MS`（2s），其余阶段返回 `CONN_IDLE_TIMEOUT_MS`。

> 因无重活在途态，超时扫描不需要跳过任何状态。

### 5.2 `AsyncConnBuffer` 与 `LengthPrefixedReader`

- `AsyncConnBuffer`（`csrc/core/ubsocket_conn_buffer.{h,cpp}`）：
  `Advance` 循环 `recv` 到期望长度，`EAGAIN` 时不阻塞返回已读字节；`Consume` 保留多读字节。
- `LengthPrefixedReader`（`csrc/core/ubsocket_conn_lp_reader.{h,cpp}`）：
  `[4B body_len][body]` 增量解析；body 大于本地结构体时按 `min(body_len, target_size)` 读入，
  不足零填、超出丢弃，保证跨版本兼容。

### 5.3 `UBConnOpsBase`

Server/Client 状态机公共基类，承载 fd / 缓冲 / 续发 / 中止 / 超时 / close 策略：

```cpp
class UBConnOpsBase : public std::enable_shared_from_this<UBConnOpsBase> {
public:
    UBConnOpsBase(ConnRole role, int fd, const struct sockaddr &addr, socklen_t addr_len);
    virtual ~UBConnOpsBase() = default;

    /* poll 线程唯一入口：按 state_ 分发；effective_now_ms 为 reactor 有效时钟 */
    ConnStageResult Execute(uint64_t effective_now_ms);

    const char *StateName() const;
    virtual uint64_t IdleTimeoutMs() const { return CONN_IDLE_TIMEOUT_MS; }
    bool CloseOnFailure() const { return role_ == ConnRole::kServer; }

    virtual void OnConnDone() {}
    virtual void OnConnFailed() {}

    void Abort();
    bool IsAborted() const;
    bool WantsWritable() const;
    uint64_t LastActiveMs() const;
    void SetFailureErrno(int err);
    int FailureErrno() const;

protected:
    virtual ConnStageResult DoWaitTcpConnect() { return ConnStageResult::kFailed; }
    virtual ConnStageResult DoWaitNegotiate() = 0;
    virtual ConnStageResult DoWaitPeerRes() = 0;
    virtual ConnStageResult DoWaitPeerAck() = 0;

    Result SendControlNonBlocking(const void *data, size_t size, size_t &sent);
    Result FlushPendingSend();
    void StageControl(const void *data, size_t size);

    int fd_;
    struct sockaddr addr_;
    socklen_t addr_len_ = 0;
    ConnRole role_;
    AsyncConnBuffer buf_;
    std::vector<uint8_t> pending_send_buf_;
    size_t pending_send_off_ = 0;
    std::atomic<ConnState> state_;
    uint64_t last_active_ms_{0};
    std::atomic<bool> aborted_{false};
    std::atomic<int> failure_errno_{0};
    bool wants_writable_ = false;
};
```

> 无 `SubmitHeavyWork` / `HeavyDoneCallback` / `RunHeavyWork` / `completion_queue_`；
> 也不存在“重活在途”状态值。

### 5.4 `ConnReactorThread` / `ConnDispatcher` / `ConnEventFdTable`

```cpp
class ConnReactorThread {
public:
    using DoneCallback = std::function<void(int fd, const struct sockaddr &addr, socklen_t addr_len)>;

    Result Init(int thread_index);
    Result AddConnection(int fd, const std::shared_ptr<UBConnOpsBase> &ops, const DoneCallback &done_cb);
    void Cancel(int fd);
    void Stop();

private:
    void RunLoop();
    void HandleEventFd(uint64_t effective_now_ms);
    void HandleCancelQueue();
    void HandleSocketFd(int fd, uint64_t effective_now_ms);
    void AddPollFd(int fd, short events);
    void RemovePollFd(int fd);
    void FinishConnection(int fd, ConnStageResult result);
    int ScanTimeoutConnections();
    uint64_t EffectiveNow() const;

    static constexpr int kPollTimeoutMs = 100;
    static constexpr uint64_t kEventQueueCapacity = 8192;

    int event_fd_ = -1;
    std::thread thread_;
    std::vector<struct pollfd> poll_fds_;
    std::unordered_map<int, ConnEntry> conn_ops_map_;
    std::mutex conn_map_mutex_;
    MPSCRingQueue<int> event_queue_{kEventQueueCapacity};
    MPSCRingQueue<int> cancel_queue_{kEventQueueCapacity};
    std::atomic<bool> started_{false};
    std::atomic<bool> stopped_{false};
    uint64_t busy_ms_ = 0;
};
```

`ConnDispatcher`：

- `Start(num_threads)` 只创建 poll 线程、注册 `ConnEventFdTable`，**不启停 `ExecutorService`**；
- `Stop()` 逆序停止各 poll 线程并 join，幂等；
- `Submit(fd, addr, addr_len, done_cb, ops)` 由调用方先经工厂创建 `UBConnOpsBase` 再传入；
- `Cancel(fd)` 遍历线程，命中者执行 `Abort()` + `cancel_queue_` 跨线程投递。

`ConnEventFdTable` 维护 thread event fd 到负载的映射，提供 `GetLeastLoadedIndex()` 等接口。

### 5.5 `UrmaConnOps`（Server 角色）

Server 和 Client 共用同一个 `UrmaConnOps`，由 `role_` 区分：

```cpp
class UrmaConnOps : public UBConnOpsBase {
public:
    UrmaConnOps(ConnRole role, int fd, const SocketPtr &sock, const ConnectorOpsPtr &connector_ops,
                const struct sockaddr &addr, socklen_t addr_len);

    void OnConnDone() override;
    void OnConnFailed() override;
    uint64_t IdleTimeoutMs() const override;

protected:
    ConnStageResult DoWaitTcpConnect() override; /* 仅 Client */
    ConnStageResult DoWaitNegotiate() override;
    ConnStageResult DoWaitPeerRes() override;
    ConnStageResult DoWaitPeerAck() override;

private:
    Result PrepareSocket();      /* Server: EnsureSocketCreated + ApplyNegotiatedConfig */
    Result BeforeImportPeer();   /* Server: RegisterSocket；Client: no-op */
    void OnConnEstablished();    /* Server: ESTABLISHED + 恢复 blocking；Client: no-op */

    Result CreateResourcesAndStageLocal();
    Result ImportPeerAndStageAck();
    bool EnsureSocketCreated();
    Result RegisterSocket();
    /* ... */
};
```

Server 侧关键行为：

- `EnsureSocketCreated`（poll 内联）：创建 `UrmaSocket`（`SocketBase::Create`）、eventfd、
  `GenerateSocketCommOps`，并置 `create_type_ = SOCK_CREATE_TYPE_ACCEPT`；`sock_` 非空时幂等返回。
- `DoWaitNegotiate`：消费 TFO 前导（仅 TFO）-> 增量读 req -> `BuildNegotiateReply` 暂存 rsp ->
  `FlushStaged` -> 内联 `CreateResourcesAndStageLocal` -> `kWaitPeerRes`。
  - 版本 Major mismatch：rsp 携带本端版本与 `selected_context_index = -1`，发出后带内降级 TCP 并 `kDone`。
  - 无可用 context：rsp 已发出，本侧直接按失败处理。
- `DoWaitPeerRes`：续发 local seg -> 增量读 peer seg -> `BeforeImportPeer` 内联 `RegisterSocket` ->
  `ImportPeerAndStageAck` -> `kWaitPeerAck`。
- `DoWaitPeerAck`：续发 ack -> 读满 peer_ret -> `CommitRemotePeer` -> `OnConnEstablished`
  （置 `SOCK_STAT_ESTABLISHED`、恢复原阻塞态）-> `kDone`。
- `OnConnFailed`：`registered_` 时清 `ArraySet`；其余 socket / URMA 资源随 ops 与 socket 引用释放。
- `OnConnDone`：Server 为 no-op；成功通知由 reactor 的 `done_cb` 完成。

---

## 6. 执行模型

### 6.1 初始化（进程启动）

`ubsocket_init` 在 backend `Init()` 之后按模式启动：

```cpp
if (GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC) {
    result = ConnDispatcher::Instance().Start(GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
    /* 失败可回退：server 回退同步 accept，client 回退同步 connect */
}

if (GlobalSetting::GetConnMode() == ConnMode::HALF_ASYNC) {
    if (!ExecutorService::GetExecutorService()->Start()) {
        UBS_VLOG_WARN("executor service start failed, half_async accept falls back to sync\n");
    }
}
```

- `ConnDispatcher::Start` 只创建 poll 线程、注册 `ConnEventFdTable`，不启动 `ExecutorService`。
- `ExecutorService` 只在 `HALF_ASYNC` 启动；`full_async` 不使用。
- 旧 API 字段（`server_async_enable`、`async_connector_enable` 等）已移除，`ubsocket_init` 不再读取它们。

### 6.2 poll 线程数

`ConnDispatcher::Start` 直接使用 `UBS_CONNECTS_POLL_THREAD_NUM`（env 同名，默认 1），
Server/Client 共用同一数值，不做 `max`/`sum` 合并。


### 6.3 分发

`ConnDispatcher::Submit`：

1. `ConnEventFdTable::GetLeastLoadedIndex()` 取负载最轻线程；
2. 调用方先经工厂 `SocketBase::CreateConnOps(ConnRole::kServer, ...)` 创建 `UBConnOpsBase`；
3. `ConnReactorThread::AddConnection`：加锁插入 `conn_ops_map_` -> `IncLoad` -> fd 置非阻塞 ->
   入 `event_queue_` -> 写 event fd 唤醒。

- Server 的 `done_cb`：push `ready_queue` + `WakeUpReadyEventFd`（`OnConnDone` 后由 reactor 调用）。
- Client 的 `done_cb`：为空；完成通知由 `UrmaConnOps::OnConnDone` 内的延迟 epoll 注册完成。

### 6.4 poll 线程循环

1. 初始化 poll 只监听 event fd。
2. 每轮先 `ScanTimeoutConnections()`，返回本次 poll 等待时间（按最近 deadline 收窄，≤ 100ms）。
3. 分发器写 event fd -> poll 被唤醒；遍历就绪 fd：
   - **event fd**（`HandleEventFd`）：`read` 消费计数 -> 处理 cancel 队列 -> 取 `event_queue_`
     新任务 -> 加入监听数组 `POLLIN` -> 逐个执行一次建链任务。
   - **socket fd**（`HandleSocketFd`）：取 `UBConnOpsBase::Execute(EffectiveNow())`，按返回值处置：
     - `kPending`：fd 保留监听（`WantsWritable()` 时追加 `POLLOUT`）；
     - `kDone` / `kFailed`：`FinishConnection` 移出监听并收尾。
4. **有效时钟记账**：每轮 poll 返回后记 `begin_ms`，处理完所有就绪 fd 后
   `busy_ms_ += GetTimeMs() - begin_ms`。这段时间是本线程花在“处理其它连接（含内联重活）”上的，
   **不计入任何连接的空闲**；poll 等待时间照常计入连接空闲。

> 无 `kHeavyPending` 分支，`completion_queue_` 不存在。

### 6.5 内联重活

- 内联重活在 `DoWaitXxx` 内直接调用本地方法（`CreateResourcesAndStageLocal` /
  `ImportPeerAndStageAck` / `CommitRemotePeer`），不发起阻塞 IO。
- 发送一律“暂存 `pending_send_buf_` + 后续 `Execute()` 非阻塞续发”。
- 可对单次重活耗时打点（复用 `PROF_RECORD`），据实测反推线程数。

### 6.6 建链完成 / 失败清理

```text
RemovePollFd -> 加锁 move 出 ConnEntry 并 erase（先清表）-> DecLoad
kDone:   ops->OnConnDone();  if (done_cb) done_cb(fd, ops->Addr(), ops->AddrLen());   // 不 close
kFailed: ops->Abort(); ops->OnConnFailed(); if (ops->CloseOnFailure()) LibcApi::close(fd);
```

- `CloseOnFailure()` 由 `UBConnOpsBase` 按角色实现：Server 返回 `true`（accept fd 自持），
  Client 返回 `false`（fd 归应用）。
- 失败时 `Abort()` 仅用于阻止后续阶段推进，无需等待在途重活（重活已内联完成）。

### 6.7 空闲超时扫描（有效时钟）

**问题**：内联重活会长时间占用 poll 线程。若空闲扫描用墙钟比较，则线程忙于 A/C/D 的内联重活时，
正在等对端数据的 B 的 `last_active` 得不到刷新，可能在“线程被其它连接占满 > `IdleTimeoutMs()`”时被误杀。

**方案**：给每个 poll 线程维护“有效时钟”，只累计真正空闲等待的时间：

```cpp
uint64_t ConnReactorThread::EffectiveNow() const
{
    uint64_t now_ms = SocketConnHelper::GetTimeMs();
    return (now_ms > busy_ms_) ? (now_ms - busy_ms_) : 0;
}
```

- `busy_ms_` 仅由 poll 线程在每轮处理就绪 fd 后累加，无需锁。
- `Execute(effective_now_ms)` 进入时执行 `last_active_ms_ = effective_now_ms`。
- `ScanTimeoutConnections` 用 `effective_now = EffectiveNow()`，判据：
  `last_active_ms_ != 0 && (effective_now - last_active_ms_) >= ops->IdleTimeoutMs()`。
- 数学上，连接空闲 = `(t_scan - t_refresh) - (busy(t_scan) - busy(t_refresh))`，
  即扣除了期间本线程的内联重活耗时；线程空转在 poll 里等待的时间照常累计。

> **代价**：若某线程持续被内联重活占满，其上连接的“死连接”检测会被推迟。可接受——真正死连接
> 由对端 close 触发 `recv=0` 快速回收，空闲扫描仅兜底“对端开着但静默”的泄漏连接。
> 此处宁可晚杀也不误杀。

### 6.8 取消 / close

`ConnDispatcher::Cancel(fd)`：置 ops `Abort()`；从 poll 移除、从 map 删除、队列中 fd 惰性丢弃。
ops 持 `SocketPtr`（Client）保活，应用先 `close` 也不会释放对象。Server 侧连接 fd 由 acceptor/自身
持有，失败即 close，无需 `Cancel` 的保活语义（但仍可复用同一接口）。

### 6.9 反初始化（`ubsocket_uninit`）

`ubsocket_uninit` 的顺序：

```text
ConnDispatcher::Stop()
ExecutorService::Stop()
TxCqePoller::Stop()
PostCloseToPeer / ArraySet<Socket>::ReleaseAll
ArraySet<EventPoll>::ReleaseAll
CleanAllSocketEpollMappers
UBS_BACKEND_UNINIT()
```

- `ConnDispatcher::Stop()` 放资源回收最前，先逆序 `Stop()` 各 poll 线程（join），避免“释放后仍 poll”。
- `Stop()` 幂等；非 `FULL_ASYNC` 模式下 `ConnDispatcher` 从未启动，直接 early-return。
- `ExecutorService::Stop()` 是独立调用，不由 `ConnDispatcher::Stop()` 承担；`HALF_ASYNC` 进程正常停止，
  `FULL_ASYNC` 进程该池从未启动，调用为安全 no-op。

---

## 7. 状态机

### 7.1 状态枚举与转移表（Server）

> Server 的 fd 由 `accept` 返回时 TCP 连接已建立，因此 Server 状态机从 `kWaitNegotiate` 开始，
> **不进入 Client 专有的 `kWaitTcpConnect`**；完整四阶段见 §4.2 与 Client 设计文档。

| 状态 | 执行线程 | 入口先做 | 边界（recv） | 收满后内联重活 | 成功后 | 失败后 |
|------|----------|----------|--------------|----------------|--------|--------|
| `kWaitNegotiate` | poll | 消费 TFO 前导 + 收 R1 + 暂发 S_rsp | `UrmaNegotiateReq` | `CreateResourcesAndStageLocal`（暂存 S_local） | `kWaitPeerRes` | `kConnFailed` |
| `kWaitPeerRes` | poll | 续发 S_local + 内联 `RegisterSocket` | peer seg | `ImportPeerAndStageAck`（暂存 S_ack） | `kWaitPeerAck` | `kConnFailed` |
| `kWaitPeerAck` | poll | 续发 S_ack | peer_ret | `CommitRemotePeer` + `ESTABLISHED` | `kConnEstablished` | `kConnFailed` |
| `kConnEstablished` | poll 收尾 | `OnConnDone` + `done_cb`（ready_queue） | — | — | 终态 | — |
| `kConnFailed` | poll 收尾 | `OnConnFailed` + close | — | — | — | 终态 |

### 7.2 状态机图

```mermaid
stateDiagram-v2
    [*] --> kWaitNegotiate
    kWaitNegotiate --> kWaitPeerRes: 收满 req 内联建资源 暂存 local
    kWaitNegotiate --> kConnEstablished: 版本 mismatch 带内降级 TCP
    kWaitNegotiate --> kConnFailed: 版本 参数 或 IO 失败

    kWaitPeerRes --> kWaitPeerAck: 收满 peer seg 内联导入 暂存 ack
    kWaitPeerRes --> kConnFailed: 内联失败 或 IO 失败

    kWaitPeerAck --> kConnEstablished: 收满 ack 内联 commit
    kWaitPeerAck --> kConnFailed: 内联失败 或 IO 失败

    kConnEstablished --> [*]
    kConnFailed --> [*]
```

---

## 8. 与同步 / 半异步 accept 的关系

### 8.1 三种模式

| 模式 | Server accept 行为 | 完成通知 |
|------|--------------------|----------|
| `SYNC` | 应用线程内执行 `ProcessUBConnection`，握手完成后返回 fd | 函数直接返回 |
| `HALF_ASYNC` | `ExecutorService` worker 内执行 `ProcessUBConnection`，提交后返回 `EAGAIN` | `ready_queue` + `UbsocketWakeupEvent` |
| `FULL_ASYNC` | `ConnDispatcher` poll 线程推进 `UrmaConnOps` 状态机，提交后返回 `EAGAIN` | `done_cb` push `ready_queue` + `UbsocketWakeupEvent` |

### 8.2 半异步实现

`Acceptor::Accept` 在 `HALF_ASYNC` 下：

1. `InitWakeupEvent()` 初始化 ready eventfd 并挂到 listen fd 所在 epoll；
2. `asyncTaskNum++`；
3. `ExecutorService::Execute(lambda)`：
   - worker 内调用同步 `ProcessUBConnection(fd, ip)`；
   - 返回 `true` 时 push `ready_queue` + `WakeUpReadyEventFd`；
   - 返回 `false`（协议校验失败、fd 已关闭）时不入队；
4. 提交成功返回 `-1` + `EAGAIN`；提交失败回退同步 `ProcessUBConnection`。

worker 内是阻塞式控制面收发（带超时），每个连接独占一个 worker。

### 8.3 全异步实现

`Acceptor::Accept` 在 `FULL_ASYNC` 下：

1. `InitWakeupEvent()` 失败则回退同步；
2. `SocketBase::CreateConnOps(ConnRole::kServer, ...)` 创建 `UrmaConnOps`；
3. `ConnDispatcher::Submit(fd, addr, len, done_cb, ops)`；
4. 提交成功返回 `-1` + `EAGAIN`；失败回退同步 `ProcessUBConnection`；
5. poll 线程完成 `kDone` 后调用 `OnConnDone` + `done_cb`，把 fd 放入 `ready_queue` 并唤醒 epoll；
6. 应用下一次 `accept` 先 `TryPopAsyncReadyFd` 取已建链 fd。

---
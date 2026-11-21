# UBSocket Client 侧全异步建链设计

> **作用**：描述 Client 侧非阻塞 `connect()` 的全异步建链实现。
>
> **当前实现要点**：
> 1. 建链模式由 `GlobalSetting::UBS_CONNECTS_MODE`（env/gflag `UBS_CONNECTS_MODE`）决定；
>    Client 只有 `full_async` 档启用全异步，`sync` / `half_async` 都走同步 `Connector::Connect`。
> 3. Server / Client 共用同一套 `ConnDispatcher` / `ConnReactorThread` / `UBConnOpsBase`；
>    URMA 传输层只有统一实现 `UrmaConnOps`，不再有独立的 `UBClientConnOps` / `UrmaClientConnOps`。
> 4. 全异步 Client 只接管**非阻塞 fd、非 TFO、非纯 TCP** 的 URMA `connect`；其它情况回退同步。
> 5. 建链中的 `epoll_ctl(ADD/MOD/DEL)` 由 `UrmaEventPoll` 延迟注册，收尾时按最终类型落注册。

---

## 1. 文档信息

| 项目 | 内容 |
|------|------|
| 需求 | UBSocket Client 侧建链全异步化（复用共享 poll 池） |
| 目标传输层 | URMA（`csrc/core/urma/`，唯一 UB 传输后端） |
| 控制开关 | `GlobalSetting::UBS_CONNECTS_MODE`（`ConnMode` 枚举，env/gflag `UBS_CONNECTS_MODE`） |
| 开关判定 | `GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC`；Client 便捷判断为 `ClientAsyncConnectEnabled()` |
| poll 线程数 | `GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM`（env 同名，默认 1），Server/Client 共用 |
| poll 池 | 共享 `ConnDispatcher`（进程级单例） |
| 重活执行 | 无独立重活池：URMA 本地重活在 poll 线程内联执行 |
| 设计原则 | 不改变 `connect()` 的 POSIX 语义与建链协议，通过单一模式开关切换新老路径 |

---

## 2. 复用的共享设施

| 设施 | 位置 | 复用方式 |
|------|------|----------|
| `ConnReactorThread` | `csrc/core/ubsocket_conn_reactor.{h,cpp}` | 共享 poll 线程：event fd + `event_queue_` + `cancel_queue_` + fd 监听数组 + `busy_ms_` 有效时钟 |
| `ConnDispatcher` / `ConnEventFdTable` | 同上 | 共享实例：按负载最轻选线程、`Submit` / `Cancel` |
| `UBConnOpsBase` | `csrc/core/ubsocket_conn_ops_base.{h,cpp}` | 状态机基类：fd / `AsyncConnBuffer` / `Abort` / `WantsWritable` / `SendControlNonBlocking` / `FlushPendingSend` / `pending_send_buf_` / 超时与 close 策略 |
| `ConnStageResult` | `csrc/core/ubsocket_conn_types.h` | `kPending` / `kDone` / `kFailed` |
| `ConnState` | 同上 | Client / Server 统一建链状态枚举 |
| `AsyncConnBuffer` | `csrc/core/ubsocket_conn_buffer.{h,cpp}` | 非阻塞增量收帧 |
| `LengthPrefixedReader` | `csrc/core/ubsocket_conn_lp_reader.{h,cpp}` | 长度前缀帧增量解析（跨版本安全） |
| `NotifyWritable` 链路 | `csrc/core/ubsocket_socket.h` | 建链成功向应用注入 `EPOLLOUT` |

> 依赖方向：通用层（`core/ubsocket_conn_*.{h,cpp}`）不得 `#include "urma/..."`；
> 具体实现由工厂 `SocketBase::CreateConnOps(...)` 创建。

---

## 3. 组件总览

| 组件 | 层级 | 职责 |
|------|------|------|
| `ConnState` | 通用 | Client / Server 统一状态：`kWaitTcpConnect` / `kWaitNegotiate` / `kWaitPeerRes` / `kWaitPeerAck` / 终态 |
| `UBConnOpsBase` | 通用 | 状态机基类：`Execute` 按状态分发，提供 fd、增量读、续发、Abort、超时、close 策略 |
| `ConnReactorThread` | 通用（共享） | 单 poll 线程：event fd + 任务队列 + 监听数组；负责 `Execute` 与收尾 |
| `ConnDispatcher` | 通用（共享） | 共享 poll 池：启动、按负载选线程、`Submit` / `Cancel` |
| `UrmaConnOps` | urma | Client / Server 统一状态机实现（poll 非阻塞 IO + 内联本地重活） |
| `SocketBase` | 通用 | `ConnectAsync`、`CreateConnOps` 工厂、`connect_error_`、延迟 epoll 注册 |

> 当前代码中不存在独立的 `ClientConnState`、`UBClientConnOps`、`UrmaClientConnOps`。
> Client / Server 的差异收敛为 `ConnRole` 与 `UrmaConnOps` 内的三个钩子：
> `PrepareSocket` / `BeforeImportPeer` / `OnConnEstablished`。

---

## 4. 状态机设计

### 4.1 统一状态枚举

```cpp
enum class ConnState : uint8_t {
    kWaitTcpConnect = 0, /* 仅 Client：非阻塞 TCP 握手 + 校验 SO_ERROR */
    kWaitNegotiate,      /* Client：续发 Req -> 收 Rsp；Server：收 Req -> 回 Rsp */
    kWaitPeerRes,        /* 双方：续发 local seg -> 收 peer seg -> 内联 ImportPeerSegments */
    kWaitPeerAck,        /* 双方：续发 ack -> 收 peer ack -> 内联 CommitRemotePeer */
    kConnEstablished,    /* 终态 */
    kConnFailed,         /* 终态 */
};
```

超时：

```cpp
constexpr uint64_t CONN_IDLE_TIMEOUT_MS = 10000; /* 默认空闲超时 */
```

`UrmaConnOps::IdleTimeoutMs()` 在 Client 的 `kWaitNegotiate` 阶段返回
`NEGOTIATE_REPLY_TIMEOUT_MS`（2s），其余阶段沿用 `CONN_IDLE_TIMEOUT_MS`。

### 4.2 Client 阶段拆分

> Client 是主动发起方，比 Server 多一个 `kWaitTcpConnect` 阶段（非阻塞 TCP 握手），
> 因此 **Client 四阶段、Server 三阶段**。`ConnState` 中其余三个等待阶段两侧共用。

| 状态 | 执行线程 | 入口先做 | 边界（recv） | 收满后内联重活 | 成功后 | 失败后 |
|------|----------|----------|--------------|----------------|--------|--------|
| `kWaitTcpConnect` | poll | `PrepareConnect` 发起非阻塞 TCP 握手；`POLLOUT` 后 `getsockopt(SO_ERROR)` | TCP 握手（非对端消息） | 无 | `kWaitNegotiate`（并暂存 req） | `kConnFailed` |
| `kWaitNegotiate` | poll | 续发 `NegotiateReq` | `UrmaNegotiateRsp` | `GenerateSocketCommOps` + `CreateUrmaResources` + `BuildLocalSegExInfo` | `kWaitPeerRes` | `kConnFailed` |
| `kWaitPeerRes` | poll | 续发 local seg | `peer seg` | `ImportPeerSegments` + 暂存 ack | `kWaitPeerAck` | `kConnFailed` |
| `kWaitPeerAck` | poll | 续发 ack | `peer ack` | `CommitRemotePeer` | `kConnEstablished` | `kConnFailed` |
| `kConnEstablished` | poll 收尾 | `OnConnDone`：置 `ESTABLISHED` + 延迟 epoll 注册 | — | — | 终态 | — |
| `kConnFailed` | poll 收尾 | `OnConnFailed`：降级或记录 `connect_error_` | — | — | — | 终态 |

> 没有“重活在途”状态。上表的“收满后内联重活”发生在同一次 `Execute()` 内，
> 完成后立即切到下一个 recv 等待态并返回 `kPending`。

### 4.3 状态机图

```mermaid
stateDiagram-v2
    [*] --> kWaitTcpConnect
    kWaitTcpConnect --> kWaitNegotiate: POLLOUT 且 SO_ERROR 为 0
    kWaitTcpConnect --> kConnFailed: SO_ERROR 非 0 或 超时

    kWaitNegotiate --> kWaitPeerRes: Rsp 收满 校验通过 内联建资源
    kWaitNegotiate --> kConnFailed: 版本不匹配 或 失败

    kWaitPeerRes --> kWaitPeerAck: peer seg 收满 内联导入对端
    kWaitPeerRes --> kConnFailed: 内联失败 或 IO 失败

    kWaitPeerAck --> kConnEstablished: peer ack 收满 内联收尾
    kWaitPeerAck --> kConnFailed: 内联失败 或 IO 失败

    kConnEstablished --> [*]
    kConnFailed --> [*]
```

### 4.4 `UrmaConnOps` 的 Client 角色

`UrmaConnOps` 继承 `UBConnOpsBase`，通过 `role_ == ConnRole::kClient` 进入 Client 分支：

```cpp
class UrmaConnOps : public UBConnOpsBase {
public:
    UrmaConnOps(ConnRole role, int fd, const SocketPtr &sock, const ConnectorOpsPtr &connector_ops,
                const struct sockaddr &addr, socklen_t addr_len);

    void OnConnDone() override;       /* Client：置 ESTABLISHED + 可写 + 延迟 epoll 注册 */
    void OnConnFailed() override;     /* Client：降级或记录 connect_error_ / EPOLLERR */
    uint64_t IdleTimeoutMs() const override;

protected:
    ConnStageResult DoWaitTcpConnect() override; /* 仅 Client */
    ConnStageResult DoWaitNegotiate() override;
    ConnStageResult DoWaitPeerRes() override;
    ConnStageResult DoWaitPeerAck() override;

private:
    SocketPtr sock_;                /* 应用传入并保活 */
    ConnectorOpsPtr connector_ops_; /* per-socket 有状态 ops，route/retry 状态必须复用同一实例 */
    bool tcp_connect_started_ = false;
    bool degradable_ = false;       /* 仅 poll 线程访问 */
    LengthPrefixedReader lp_reader_;
    UrmaNegotiateReq req_{};
    UrmaNegotiateRsp rsp_{};
    UrmaSockSegExInfo local_seg_ex_{};
    UrmaSockSegExInfo peer_seg_ex_{};
};
```

> `CloseOnFailure()` 在 `UBConnOpsBase` 中按角色实现：Client 返回 `false`，Server 返回 `true`。
> Client 的 fd 归应用所有，失败时 reactor 不 close。

---

## 5. 初始化与入口分流

### 5.1 进程初始化

共享池由 `ubsocket_init` 统一启动，Client 不再自建池：

```cpp
if (GlobalSetting::GetConnMode() == ConnMode::FULL_ASYNC) {
    result = ConnDispatcher::Instance().Start(GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM);
    /* 失败可回退同步 connect */
}
```

- `ConnDispatcher::Start` 只创建 poll 线程、注册 `ConnEventFdTable`，不启动 `ExecutorService`。
- `half_async` 时 `ubsocket_init` 启动 `ExecutorService`，全异步 Client 不使用。
- `UBS_CONNECTS_POLL_THREAD_NUM` 默认 1，Server / Client 共用；旧
  `UBSOCKET_SERVER_ASYNC_HANDLER_NUM` 已不再读取。

### 5.2 `ubsocket_connect` 分流

```cpp
bool nonblocking = !SocketConnHelper::IsBlocking(fd);
bool tfo = (GlobalSetting::UBS_HAND_SHAKE_MODE == UBHandshakeMode::TFO);

if (GlobalSetting::ClientAsyncConnectEnabled() && nonblocking && !tfo &&
    sock->Type() != SocketType::SOCK_TYPE_TCP) {
    if (sock->State() == SOCK_STAT_CONNECTING) {
        return LibcApi::connect(fd, address, address_len); /* 二次 connect 透传 */
    }
    if (sockBase->ConnectAsync(sock, address, address_len) == 0) {
        errno = EINPROGRESS;
        return -1;
    }
    /* 提交失败，回退同步 */
}

return sockBase->Connect(sock, address, address_len);
```

`SocketBase::ConnectAsync`：

1. `State(SOCK_STAT_CONNECTING)`；`SetWritableReady(false)`；`SetEvents(0)`；
   `connect_error_ = 0`。
2. 经工厂 `SocketBase::CreateConnOps(ConnRole::kClient, ...)` 创建 `UrmaConnOps`。
3. `ConnDispatcher::Instance().Submit(fd, addr, addr_len, done_cb, ops)`：
   按负载选线程、置非阻塞、入 `event_queue_` + `eventfd_write` 唤醒。Client 的 `done_cb` 为空。
4. 返回 `0`，调用方返回 `-1` + `errno = EINPROGRESS`；提交失败则回退同步 `Connect`。

---

## 6. 阶段执行流程

### 6.1 阶段 A：`kWaitTcpConnect`

1. 首次进入调用 `connector_ops_->PrepareConnect(fd, &addr, addr_len, sock)`。
   - `DoTcpConnect` 在非阻塞 fd 上 `connect` 返回 `EINPROGRESS` / `EALREADY` 时归一为 `UBS_OK`。
   - TFO 模式 `DoConnectViaTfo` 会临时切阻塞；**全异步 Client 整体排除 TFO**。
   - `UB_SOCK_OPT` 若内核不支持会自动 fallback 到 TFO；首次 fallback 连接可能在 poll 线程短暂阻塞一次，
     之后新连接按 TFO 走同步。
2. 置 `wants_writable_ = true`，返回 `kPending`，等 reactor 监听 `POLLOUT`。
3. `POLLOUT` 重入：`getsockopt(fd, SOL_SOCKET, SO_ERROR, &err)`。
   - `err != 0`：`MarkFailure(err, false)`，返回 `kFailed`。
   - `err == 0`：`SetTcpNoDelay(fd)`；记录 `conn_add_id`。
4. 构造 `UrmaNegotiateReq` 暂存 `pending_send_buf_`，置 `wants_writable_ = true`，
   切 `kWaitNegotiate`。

> 阶段 A 只做非阻塞 TCP 握手，不发送业务数据。建链期 `wants_writable_` 兼作“需要 reactor 监听
> `POLLOUT`”的开关（等 TCP 可写 / 有暂存待发帧）；`FlushPendingSend` 发完清位。

### 6.2 阶段 B：`kWaitNegotiate`

- 先 `FlushStaged()` 续发 `NegotiateReq`；`EAGAIN` 返回 `kPending`。
- 用 `LengthPrefixedReader` 增量收 `UrmaNegotiateRsp`；半包返回 `kPending`。
- 收满后校验：
  - `rsp.ret_code != 0` -> 失败；
  - `ValidateNegotiated` Major mismatch -> `MarkFailure(..., true)`（可降级）；
  - 解析 `selected_context_index`，无有效 context -> 失败（按 `DegradeEnable()` 决定可降级性）。
- 校验通过后内联重活：
  `GenerateSocketCommOps(sock)` + `CreateUrmaResources()` + `BuildLocalSegExInfo(local_seg_ex_)`；
  把 local seg 暂存 `pending_send_buf_`，切 `kWaitPeerRes`。

### 6.3 阶段 C：`kWaitPeerRes`

- 先 `FlushStaged()` 续发 local seg。
- `RecvFixedRaw(&peer_seg_ex_, sizeof(peer_seg_ex_))` 增量收 peer seg；半包返回 `kPending`。
- 收满后内联重活：`ImportPeerSegments(peer_seg_ex_)`，暂存 `ack_ret`（`Result`），切 `kWaitPeerAck`。
- Client 的 socket 在 `connect` 前已注册进 `ArraySet`，无需 Server 的 `RegisterSocket()`。

### 6.4 阶段 D：`kWaitPeerAck`

- 先 `FlushStaged()` 续发 ack。
- `RecvFixedRaw(&peer_ack, sizeof(peer_ack))` 收 peer ack；半包返回 `kPending`。
- 收满后 `CommitRemotePeer(peer_seg_ex_)`（内部置 `URMA_SOCKET_MASK_BIND_REMOTE`），
  `OnConnEstablished()` 对 Client 为 no-op，切 `kConnEstablished`，返回 `kDone`。

### 6.5 成功收尾（`OnConnDone`）

1. `connector_ops_->conn_info.type_fd = 1`；`sock_->create_type_ = SOCK_CREATE_TYPE_CONNECT`；
   `State(SOCK_STAT_ESTABLISHED)`；trace stats `CONN_COUNT` / `ACTIVE_OPEN_COUNT`。
2. `connect_error_ = 0`。
3. 通知应用：先 `SetWritableReady(true)`，再 `RegisterPendingEpollAdd()` 按最终类型注册；
   注册路径据 `writable_ready_` 投递 `EPOLLOUT`，无需再调 `NotifyWritable()` 以免重复投递。
   若应用尚未 ADD（无 pending），则维持 `writable_ready_ = true`，应用后续 `epoll_ctl(ADD)` 时补投。

### 6.6 失败收尾（`ClientOnConnFailed`）

1. 若 `degradable_` 且 `DegradeToTcp()` 成功：替换为 `RawSocket(SOCK_TYPE_TCP)`，
   `connect_error_ = 0`、`SetWritableReady(true)`、`RegisterPendingEpollAdd()`，视为成功。
2. 否则：`OnConnCleanup()`（`DestroyUrmaResources`）；`connect_error_ = FailureErrno()`（缺省
   `ECONNREFUSED`）；`State(SOCK_STAT_CLOSE)`；`NotifyConnectFailed()` 把 `EPOLLERR` 并入待注册事件。
3. **不 close(fd)**：fd 归应用所有，由应用按 POSIX 语义关闭；`CloseOnFailure() == false`。

---

## 7. POSIX 语义与 epoll 衔接

### 7.1 `EINPROGRESS` 返回值

`UB_API_WRAP(connect)` 分流到 `ConnectAsync` 时，必须返回 `-1` 且 `errno = EINPROGRESS`，
与 libc 非阻塞 `connect` 一致。

### 7.2 `getsockopt(SO_ERROR)` 现状

当前 `getsockopt` 对 `level < SOL_UB` 仍直接透传 libc：

- TCP 阶段失败时，内核 `SO_ERROR` 可反映错误；
- 若 TCP 已成功、失败发生在 UB 协商/资源交换阶段，错误记录在 `SocketBase::connect_error_`，
  目前不会通过 `getsockopt(SO_ERROR)` 返回；
- `SocketBase::ReadV` / `WriteV` 在 `CONNECTING` 期会读取 `connect_error_`，返回
  `-1` 且 `errno = connect_error_ ?: EAGAIN`。

### 7.3 CONNECTING 期 epoll 延迟注册

**问题**：应用在 `connect()` 返回 `EINPROGRESS` 后通常会 `epoll_ctl(ADD, fd, EPOLLOUT)`。
此刻 `UrmaSocket` 尚未完成，且连接可能降级为纯 TCP，最终类型未知：

- 直接注册 raw fd（带 `EPOLLOUT`）：TCP 握手一完成内核立即上报可写，早于 UB 握手完成；
- 直接注册内部 `event_fd`：降级为纯 TCP 后，可读/可写由 raw fd 产生，事件会丢。

**机制**：

1. `UrmaEventPoll::EpollCtlAdd` 发现 `sock->State() == SOCK_STAT_CONNECTING` 时：
   - 只记录应用的 `EventPoll*`、`events`、`data` 到 `SocketBase` 的 `pending_ops_`（`PendingConnectOps` 对象，构造中创建、含内部互斥锁）；
   - 不调用内核 `epoll_ctl`，返回 `0`。
2. `EpollCtlMod` 仅更新 `pending_ops_` 对象内的 events/data。
3. `EpollCtlDel` 清空 `pending_ops_`，不碰内核。
4. 建链收尾（成功 UB / 降级 TCP / 失败）调用 `RegisterPendingEpollAdd()`：
   - 取出并清空 pending；
   - 调 `ep->EpollCtl(EPOLL_CTL_ADD, raw_socket_, &ev)`；
   - 此时 `ArraySet[fd]` 已是最终类型，`UrmaEventPoll` 按 URMA / RawSocket 分支注册。

**并发双重检查**：

- `EpollCtlAdd`：先写 `pending_ops_`，再读 `State()`；若已非 `CONNECTING`，立即自行注册。
- 收尾：先把 `State()` 切到终态，再读 `pending_ops_`；非空则注册并清空。
- 两次“写后读”保证 pending 要么被收尾消费、要么被 `EpollCtlAdd` 自己消费，不丢事件。

### 7.4 `writable_ready_` 初值陷阱

`SocketBase::writable_ready_{true}` 默认“可写”。对 connecting socket，
`UrmaEventPoll::EpollCtlAdd` 非 raw 分支会因 `ExchangeWritableReady(false) == true` 立即上送 `EPOLLOUT`。

因此 `ConnectAsync` 必须先 `SetWritableReady(false)`；成功后置 `true`，由延迟注册路径
（或应用稍后 `epoll_ctl(ADD)`）补投 `EPOLLOUT`。

### 7.5 CONNECTING 期 API 行为

原则：**数据面拒绝、控制面透传 libc、epoll 延迟注册**。

| API | 当前行为 |
|-----|----------|
| `readv` / `writev` | `-1`，`errno = connect_error_ ?: EAGAIN`（`SocketBase::ReadV/WriteV` 守卫） |
| `getsockopt(SO_ERROR)` | 透传 libc；UB 层错误暂不在此返回（见 §8.2） |
| `getsockopt(other)` / `setsockopt` | 透传 libc（raw fd） |
| `epoll_ctl(ADD/MOD/DEL)` | 延迟注册，不碰内核 |
| `connect`（二次调用） | 透传 libc：`EALREADY` / `EISCONN` / `0`，不重复提交 |
| `close` | `ConnDispatcher::Cancel(fd)` + `ArraySet` 注销 + close |
| `shutdown` | 未连接时由底层返回 `ENOTCONN` |
| 其他数据面桩函数 | 当前部分仍返回 `0`，见 `AGENTS.md` 已知 POSIX 语义缺陷 |

> `connect` 二次调用不能重复提交到 dispatcher，否则会创建第二个 ops 覆盖第一个。
> 分流处先查 `State() == SOCK_STAT_CONNECTING`，命中则直接透传 libc。

---

## 8. 超时、取消与生命周期

### 8.1 空闲超时

`ConnReactorThread::ScanTimeoutConnections` 使用有效时钟：

```cpp
EffectiveNow() - last_active_ms_ > ops->IdleTimeoutMs()
```

- `EffectiveNow()` = 墙钟 − 本线程 `busy_ms_`（`busy_ms_` 只累计处理就绪 fd 的耗时）；
- 不能用裸墙钟，否则内联重活占满线程时会把等待中的连接误杀；
- 无重活在途态，超时扫描不需要跳过任何状态；
- `ScanTimeoutConnections` 返回本次 poll 的等待时间，按最近 deadline 收窄（≤ `kPollTimeoutMs`）。

### 8.2 取消 / close

`ubsocket_close(fd)` 非 native 路径，若 `sock->State() == SOCK_STAT_CONNECTING`：

1. `ConnDispatcher::Instance().Cancel(fd)`：置 ops `Abort()`；从 poll 移除、从 map 删除，
   队列中的 fd 惰性丢弃；
2. 再走原 `ArraySet` 注销/析构。

> ops 持 `SocketPtr`，应用先 `close` 也不会释放对象；`Cancel` 保证 reactor 不再碰该 fd。

### 8.3 反初始化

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

`ConnDispatcher::Stop()` 必须在 backend `UnInit()` 之前，避免“释放后仍 poll”。
`Stop()` 幂等；非 `FULL_ASYNC` 模式下 `ConnDispatcher` 从未启动，直接 early-return。

---
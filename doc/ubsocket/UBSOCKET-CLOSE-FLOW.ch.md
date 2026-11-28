# UBSocket 断链模块流程梳理（v2 / URMA 后端）

> 本文梳理 UBSocket（URMA 传输后端）断链模块的完整流程，覆盖三大主题：
> 1. 基础断链流程（异步释放资源）
> 2. 断链支持 Linger（`SO_LINGER` 影子配置）
> 3. 断链通知对方（CLOSE / SHUTDOWN / 异常通知）
>
> 涉及核心代码：
> `ubsocket_sock.cpp`（API 入口）、`urma_socket.cpp`（`PostCloseToPeer`/`Shutdown`/资源销毁）、
> `urma_backend.cpp`（pending-close hold 注册表 / CQE 分发）、`ubsocket.cpp`（`ubsocket_uninit`）。

---

## 0. 总览：断链的触发源与关键机制

### 0.1 断链触发源

| 触发源 | 入口 | 语义 |
|--------|------|------|
| 应用主动关闭 | `close(fd)` | 全关闭，发 FIN-like CLOSE 通知对端 |
| 应用半关闭 | `shutdown(fd, how)` | SHUT_WR 发 SHUTDOWN 通知；SHUT_RD 仅本地生效 |
| 应用退出 | `ubsocket_uninit()` | 对所有存活 URMA socket 广播 CLOSE 后统一回收 |
| keepalive 判死 | `UrmaAliveManager::CheckSocket` | 探测超限 → 对端视角 RESET（`ECONNRESET`） |
| 连接级错误 CQE | `UrmaBackend::HandleErrorCqe` | 可路由切换错误 → `SOCK_STAT_BROKEN` |
| 建链失败清理 | `UrmaConnOps::OnConnCleanup` 等 | 提前销毁 URMA 资源（不走 `~UrmaSocket` 主路径） |

### 0.2 关键状态与数据结构

**SocketState**（`ubsocket_core_types.h:22`，socket 实例级生命周期）：

```
INIT → RAW_ESTABLISHED → ESTABLISHED → SHUTDOWN/BROKEN/CLOSE
             ↑（降级 TCP 后数据面直走 libc）
```

**PeerCloseState**（`urma_socket_types.h:141`，对端侧关闭状态，单向偏序 + 终态吸收）：

```
NONE → SHUT_WR → CLOSED      （终态：CLOSED / RESET 吸收后续事件，CAS 无锁推进）
     → RESET
```

**LocalCloseState**（`urma_socket_types.h:152`，本端半关闭位标志，位或合并）：

```
SHUT_WR(1) | SHUT_RD(2) → SHUT_RDWR(3)
```

**PendingCloseSlot 注册表**（`urma_backend.h:154`，per-fd 无锁槽位，容量与 `ArraySet<Socket>` 对齐）：

| 字段 | 作用 |
|------|------|
| `sock` | pending-close hold 持有的 `Socket*`（先 `IncreaseRef` 再发布） |
| `placeholder_taken` | fd 号已被 `/dev/null` 占位（dup3），释放时需 close 归还 |
| `retired` | fd 已进入关闭流程，晚到 CQE 日志降级为 DEBUG |

**fd 世代号 CqeGeneration**（`urma_socket.cpp:44`）：per-fd 世代表，同一 fd 复用构造 `UrmaSocket` 时自增，盖章进所有 WR 的 `user_ctx`；CQE 分发时比对世代即可丢弃上一连接的晚到 CQE。

---

## 1. 基础断链流程（异步释放资源）

### 1.1 close 入口主流程

入口：`UB_API_WRAP(close)`（`ubsocket_sock.cpp:75`）。

```mermaid
flowchart TD
    A["应用调用 close fd"] --> B{"UBS_NATIVE_TCP_MODE?"}
    B -- 是 --> B1["LibcApi close 透传内核"]
    B -- 否 --> C["ArraySet GetItem fd 取 SocketPtr 引用加1"]
    C --> D{"State == SOCK_STAT_CONNECTING?"}
    D -- 是 --> E["ConnDispatcher Cancel fd，停止异步建链推进并移出 poll 监听"]
    D -- 否 --> F["sock State SOCK_STAT_CLOSE，同时 TRACE_FLUSH split trace"]
    E --> F
    F --> G["sock OnLocalClose，MarkFdRetired fd 且 locally_closed 置 true"]
    G --> H["ArraySet OverrideItem fd nullptr，fd 摘除 DecreaseRef"]
    H --> I["OnSocketClosed fd 清理 epoll 层注册"]
    I --> J{"PostCloseToPeer 成功?"}
    J -- "true: fd 已被 dev null 占位" --> K["return 0，fd 号由 hold 释放路径 close 归还"]
    J -- "false: 跳过或 post 失败" --> L["LibcApi close fd 关闭真实 fd"]
```

要点：

- **CONNECTING 中 close**（`ubsocket_sock.cpp:83`）：先 `ConnDispatcher::Instance().Cancel(fd)`——同步置 `Abort()` 让 poll 线程立即停止推进、移出监听（`ubsocket_conn_reactor.cpp:188`），fd 归应用侧继续关闭。
- **`OnLocalClose` 钩子**（`urma_socket.cpp:150`）：在 fd 从 ArraySet 摘除前打 `retired` 标记 + `locally_closed_=true`，使后续 CQE 日志可安全降级、keepalive 停发。
- **`SOCK_STAT_CLOSE` 置位**（`ubsocket_core_types.h:172`）：伴随 `TRACE_FLUSH`，拆链 trace 落盘。
- 纯 TCP socket（`RawSocket`）：`PostCloseToPeer` 基类默认返回 false，直接走 `LibcApi::close(fd)`，语义与原生完全一致。

### 1.2 epoll 层收尾（OnSocketClosed）

`OnSocketClosed(fd)`（`ubsocket_event_epoll.cpp:98`）负责把该 fd 从用户态 epoll 追踪体系中摘除（无论应用是否主动 `EPOLL_CTL_DEL`）：

1. 从全局 `g_socket_epoll_mappers` 借出该 fd 的 `EpollMapper`（引用计数保活，防并发析构 UAF）；
2. 遍历该 fd 注册过的所有 epfd，逐个调用 `EventPoll::OnSocketClosed(fd)`（`urma_event_epoll.cpp:164` 仅清用户态 `socket_data_`，内核侧随 fd 关闭自动注销）；
3. `CleanSocketEpollMapper(fd, mapper)`——只摘"表中仍是该对象"的基引用，防误删 fd 复用后新连接的注册。

### 1.3 资源异步释放：pending-close hold + CQE 驱动析构

`PostCloseToPeer` 成功 post CLOSE 后，本 close 调用链即可返回；**真正的资源销毁由 CLOSE 发送 CQE 异步驱动**：

```mermaid
flowchart TD
    subgraph close线程
        A["PostCloseToPeer"] --> B["HoldPendingClose fd this，IncreaseRef 后发布槽位"]
        B --> C["PostCtrlOnlyNotification CLOSE，jetty PostWriteImm 发出 CLOSE WR"]
        C --> D["TakeFdPlaceholder fd，dup3 把 fd 换成 dev null 占位"]
        D --> E["close fd 返回 0"]
    end
    subgraph poller线程
        F["DrainCqes 轮询 JFC"] --> G{"HandleCqe sender 侧: user_ctx type == CLOSE_NOTIFY?"}
        G -- 是 --> H["ReleasePendingClose fd"]
        H --> I{"placeholder_taken?"}
        I -- 是 --> J["LibcApi close fd，占位 fd 号归还内核"]
        I -- 否 --> K["不 close，调用方已自行 close"]
        J --> L["DecreaseRef"]
        K --> L
        L --> M{"引用计数归零?"}
        M -- 是 --> N["~UrmaSocket 触发 UnInitialize"]
        M -- 否 --> O["其他线程仍持有 SocketPtr，由最后一个持有者触发析构"]
    end
    E -.异步.-> F
```

**为什么需要 hold**（`urma_socket.cpp:322` 注释）：fd 已从 ArraySet 移除、close 返回后本地 `SocketPtr` 释放，若无 hold，`~UrmaSocket` 会立刻销毁 jetty 并 flush 在途的 CLOSE WR——对端将收到错误 CQE（`ECONNRESET`）而非 graceful EOF。注册表持引用直至 CLOSE 发送 CQE 到达。

**引用计数时序**（正常路径）：

```
ArraySet 基引用(1)  --OverrideItem-->  0
本地 SocketPtr(1)   --close 返回析构--> 0
hold 引用(1)        --CQE 到达 Release--> 0 → delete → UnInitialize
```

### 1.4 ~UrmaSocket → UnInitialize 资源销毁明细

`~UrmaSocket`（`urma_socket.h:68`）→ `UnInitialize()`（`urma_socket.cpp:132`）：

| 步骤 | 内容 | 说明 |
|------|------|------|
| 1 | `DestroyUrmaResources()`（`urma_socket.cpp:450`） | 持 `ctrl_mutex_`：清 BIND_REMOTE 标志 → `jetty_->Destroy()`（RC 模式先 `urma_unbind_jetty`，`urma_wrapper.cpp:932`；销毁时在途 WR 被 flush → 对端收错误 CQE）→ `jfr_/jfs_->Destroy()` → `jfc_/remote_target_segs_/context_` 置空 |
| 2 | `alive_Info_/send_buf_` 置 nullptr | Ref 引用释放 |
| 3 | `direct_release(recv_buf_addr_)` | 释放 send+recv 直连环形缓冲（一块连续内存） |
| 4 | `close(event_fd_)` | 释放事件通知 fd |

**互斥保护**：`ctrl_mutex_` 串行化所有控制面 post（CLOSE/SHUTDOWN/KEEP_ALIVE）与传输资源销毁，防 WR post 与 jetty Destroy 并发（驱动 UAF 根因，见项目 memory）。

### 1.5 pending-close hold 的四条释放路径

| # | 释放路径 | 代码位置 | 场景 |
|---|---------|---------|------|
| 1 | CLOSE 发送 CQE（正常路径） | `urma_backend.cpp:818` `HandleCqe` sender 侧 `CLOSE_NOTIFY` → `ReleasePendingClose` | CLOSE WR 已上屏送达 |
| 2 | 错误 CQE 且 ArraySet 已查无该 fd | `urma_backend.cpp:699-703` `HandleErrorCqe` → `ReleasePendingClose` | 链路异常、WR flush 出错 |
| 3 | post 失败回滚 | `urma_socket.cpp:332-334` | post 失败不会有 CQE，立即回滚 hold |
| 4 | UnInit 全量清扫（兜底） | `urma_backend.cpp:158` → `ClearPendingClose`（`urma_backend.cpp:570`） | `ubsocket_uninit` 时残留 hold（如 CLOSE WR 发送失败且链路静默） |

### 1.6 fd 复用防护：retired 标记 + fd 世代号 + /dev/null 占位

close 返回到 CLOSE CQE 到达之间存在窗口，需防 fd 号被复用后陈旧 CQE 误路由到新连接：

1. **retired 标记**（`urma_backend.cpp:540`）：`OnLocalClose`/`PostCloseToPeer` 幂等置位；`LogInvalidFd` 据此把"正常关闭收尾的残留 CQE"日志从 ERR 降级为 DEBUG；新 `UrmaSocket` 构造时 `ClearFdRetired`（`urma_socket.cpp:65`）。
2. **fd 世代号**：`CLOSE/SHUTDOWN` 之外的所有 CQE（send 完成、recv imm 等）分发前比对 `user_ctx.gen` 与 `CqeGeneration()`，世代不匹配直接丢弃并 WARN。
3. **fd 占位**（`urma_backend.cpp:591` `TakeFdPlaceholder`）：`dup3(devnull_fd, fd, O_CLOEXEC)` 把 fd 号原子换成共享 `/dev/null`——原 TCP socket 被内核关闭（FIN 发出），fd 号保持占用直到 hold 释放路径 close；窗口期内该 fd 号不可被内核复用。占位失败或发送 CQE 抢先释放 hold（竞态复查 CAS 失败）时返回 false，由调用方自行 `close(fd)`，不泄漏、不双关。

### 1.7 建链中断链与提前清理（不走 ~UrmaSocket 主路径）

| 场景 | 路径 | 行为 |
|------|------|------|
| CONNECTING 中应用 close | `close` → `ConnDispatcher::Cancel` | poll 线程 Abort + 移出监听；`PostCloseToPeer` 因 `!IsBindRemote` 返回 false → 直接 libc close |
| 全异步 client 建链失败 | `UrmaConnOps::ClientOnConnFailed`（`urma_conn_ops.cpp:244`）→ `OnConnCleanup` → `DestroyUrmaResources` | 可降级时先 `DegradeToTcp`（保留 socket 转 TCP）；否则销毁 URMA 资源 + 置 `connect_error_` + `SOCK_STAT_CLOSE` + `NotifyConnectFailed`（EPOLLERR 并入唤醒应用） |
| 同步资源交换失败 | `DoExchangeSocketResources` 的 `CLEAN_URMA_RESOURCE`（`urma_socket.cpp:808`） | 销毁后按错误码走降级/失败 |
| server 协商期发现陈旧连接 | `CleanStaleSock`（`urma_socket_acceptor_ops.cpp:63`、`urma_conn_ops.cpp:279`） | 同 `last_conn_id` 的旧连接置 `SOCK_STAT_BROKEN` + raw `shutdown(SHUT_RD)` + 唤醒可读（应用 readv 得 `EPIPE`，`ubsocket_data_rx.cpp:58`），资源仍等应用 close 后析构 |

### 1.8 进程退出：ubsocket_uninit 路径

`ubsocket_uninit()`（`ubsocket.cpp:235`）的停止顺序（顺序错误会触发底层库报错或 UAF）：

```mermaid
flowchart TD
    A["ubsocket_uninit"] --> B["Profiling Uninit / TracePrintThread Stop"]
    B --> C["ConnDispatcher Stop，全异步建链 poll 线程池"]
    C --> D["ExecutorService Stop，半异步 accept 线程池"]
    D --> E["TxCqePoller Stop"]
    E --> F["ArraySet ForEach 对每个存活 URMA socket 调 PostCloseToPeer: graceful CLOSE 广播给所有对端"]
    F --> G["ArraySet Socket ReleaseAll，全量摘 fd DecreaseRef 触发析构"]
    G --> H["ArraySet EventPoll ReleaseAll，CleanAllSocketEpollMappers"]
    H --> I["UrmaBackend UnInit"]
    I --> J --> K["ClearPendingClose: 强制释放残留 hold 并 close 占位 fd"]
    J --> K2["UnInitInner: keepalive 停止，poller 停止，对象池与IO缓冲池与jetty池与context池，urma uninit，卸载动态库"]
```

要点：

- **先广播 CLOSE 再 ReleaseAll**：让对端收到有序 EOF 而非错误 CQE（`ubsocket.cpp:269` 注释）。
- **`ClearPendingClose` 在 `UnInitInner` 之前**：残留 hold 的 socket（含其 jetty）在 poller 尚存活时先释放引用，避免"释放后仍 poll"。
- keepalive 线程依赖 `ForEach` 遍历 ArraySet，必须先于 socket 资源回收停止。

---

## 2. 断链支持 Linger

### 2.1 SO_LINGER 影子配置（shadow config）

UB 连接的 fd 在内核侧只是控制面 TCP 载体，`SO_LINGER` 需由 UBSocket 自行解释：

- `setsockopt(SOL_SOCKET, SO_LINGER)`（`ubsocket_sock.cpp:402`）：URMA socket → `SetLingerOpt`（`urma_socket.cpp:205`，仅保存到 `linger_` 成员，`urma_socket.h:374`）返回 0 表示已消费，**不透传内核**；其他 socket 类型透传 libc。
- `getsockopt(SOL_SOCKET, SO_LINGER)`（`ubsocket_sock.cpp:435`）：`GetLingerOpt` 影子回读。
- `UT 校验`：`urma_socket_test.cpp` 的 `Linger_MappingAndRoundtrip` / `SetSockOpt_SO_LINGER`。

### 2.2 语义映射：TCP vs UBSocket

| 配置 | TCP 语义 | UBSocket URMA 实现（`PostCloseToPeer`，`urma_socket.cpp:276`） |
|------|---------|----------------------------------------------------------|
| `onoff=0`（默认） | close 立即返回，FIN 异步发出 | `drain_ms=0`：不等待排空，立即 post CLOSE 后返回；hold 异步等 CQE |
| `onoff=1, linger=0` | abortive（RST 复位） | **跳过 drain 与 CLOSE post**，返回 false → 直接 `LibcApi::close`；本端随后销毁 jetty，在途 WR flush → 对端收错误 CQE，最终经 keepalive 等路径判 `RESET` → 对端 readv 得 `ECONNRESET` |
| `onoff=1, linger=N>0` | close 阻塞至数据发完+FIN 发出或 N 秒超时 | `drain_ms = N*1000ms`：先限时排空在途占用，post CLOSE 后再限时等 CLOSE 发送 CQE（对齐阻塞语义），两阶段共享同一 deadline |

派生函数（`urma_socket.h:376-383`）：

```cpp
IsAbortiveLinger(l)        // l_onoff != 0 && l_linger == 0
LingerToDrainTimeoutMs(l)  // l_onoff == 0 ? 0 : l_linger * 1000
```

### 2.3 close 时的 linger 分流流程

```mermaid
flowchart TD
    A["PostCloseToPeer timeout_ms=-1"] --> B{"前置跳过: 未建链 或 jetty 空 或 对端已 CLOSED 或 对端已 RESET 或 send_buf 空"}
    B -- 命中 --> Z["return false 调用方 libc close"]
    B -- 未命中 --> C{"timeout_ms >= 0 显式覆盖?"}
    C -- 是 --> D["drain_ms = timeout_ms"]
    C -- 否 --> E{"IsAbortiveLinger? onoff=1 且 linger=0"}
    E -- 是 --> Z2["WARN 后 return false，abortive 不发 CLOSE"]
    E -- 否 --> F["drain_ms = LingerToDrainTimeoutMs"]
    D --> G
    F --> G{"drain_ms > 0 且 send_buf Used 大于 0?"}
    G -- 是 --> H["阶段1 drain: 1ms 轮询等对端 ACK 释放 send ring，超时则 WARN 并继续"]
    G -- 否 --> I
    H --> I["HoldPendingClose 先登记"]
    I --> J{"PostCtrlOnlyNotification CLOSE 成功?"}
    J -- 失败 --> K["ReleasePendingClose 回滚，return false"]
    J -- 成功 --> L["TakeFdPlaceholder fd 占位"]
    L --> M{"drain_ms > 0?"}
    M -- 是 --> N["阶段2 CLOSE-CQE 等待: 1ms 轮询 HasPendingClose，超时仅 WARN，socket 由 hold 保活"]
    M -- 否 --> O["return placeholder_taken"]
    N --> O
```

### 2.4 双阶段阻塞与超时行为

- **阶段1（drain）**：等待 send ring 中所有在途数据被对端 `POST_WRITE`/`WRITE_IN_BAND_ACK` 释放（即数据已被对端确认接收）。超时不阻断关闭——打 WARN 后**仍然 post CLOSE**，保证 close 不会无限阻塞。
- **阶段2（CLOSE-CQE 等待）**：等 CLOSE WR 真正上屏（发送 CQE 释放 hold）。超时只打 WARN 并返回，socket 继续由 hold 保活直到 CQE 到达或 UnInit 清扫——**不会泄漏 fd 号**（占位机制兜底）。
- 两阶段共用同一个 `deadline`（进入函数时刻 + drain_ms），总阻塞时间不超过 linger 秒数。
- 当前 `timeout_ms>=0` 的显式覆盖仅保留接口能力（`Socket::PostCloseToPeer` 虚函数默认参数，`ubsocket_core_types.h:116`），现有调用方均传默认 -1 按影子配置走。

---

## 3. 断链通知对方

### 3.1 CLOSE 通知（主动端 → 对端，FIN-like）

通知载体是**空 ctrl 消息**：`PostCtrlOnlyNotification(CLOSE, CLOSE_NOTIFY)`（`urma_socket.cpp:217`），复用与数据 WRITE_IN_BAND 完全一致的 sge/post 范式，仅 opcode 不同：

| 要素 | 取值 |
|------|------|
| ring 槽位 | send ring 分配 `UrmaCtrlOnlyBufSize`（128B，`urma_socket_types.h:238`） |
| 消息头 | `UrmaMessageHead`：`sequence_no=全局 ctrl 序号`、`message_size=0`（无 payload，接收方仅消费 imm opcode） |
| sge | src=本端 `send_buf_addr_+off`（`local_ctrl_target_seg_`），dst=对端 `rmt_recv_buf_addr_+off`（`remote_ctrl_target_seg_`） |
| imm data | `WriteImmData{CLOSE, off/unit}` |
| user_ctx | `SenderCRContext{CLOSE_NOTIFY, seq_no, fd, gen}`——`type=CLOSE_NOTIFY` 时第二字段为 seq_no（CQE 侧仅按 fd 释放 hold，不查 ArraySet、不做世代比对，槽位即证明） |
| 失败回滚 | post 失败时 `send_buf_->Release` 归还 ring 槽 |

**可靠性保障——先登记再 post**（`urma_socket.cpp:322` 注释）：发送 CQE 由 poller 线程异步消费，若 post 返回早于登记，`ReleasePendingClose` 会因查不到条目而静默放过，随后登记的 hold 永无人释放。因此顺序固定为 `HoldPendingClose` → `post` →（失败则回滚 hold）。

### 3.2 端到端时序：本端 close → 对端感知 EOF

```mermaid
sequenceDiagram
    participant App1 as 主动端应用线程
    participant UBS1 as 主动端 UrmaSocket
    participant Poll1 as 主动端 poller线程
    participant Peer as 对端 UrmaSocket
    participant Poll2 as 对端 poller线程
    participant App2 as 对端应用

    App1->>UBS1: close fd
    UBS1->>UBS1: State CLOSE / OnLocalClose / 摘 ArraySet / 清 epoll 注册
    UBS1->>UBS1: HoldPendingClose 登记
    UBS1->>UBS1: post CLOSE WR (WRITE_WITH_IMM opcode=CLOSE)
    UBS1->>UBS1: dup3 devnull 占位 fd
    UBS1-->>App1: return 0 (不阻塞)

    Poll1->>Poll1: 轮询 JFC 得 CLOSE 发送 CQE
    Poll1->>UBS1: ReleasePendingClose: close占位fd + DecreaseRef
    Note over UBS1: 引用归零 -> 析构 -> UnInitialize 销毁 jetty

    Poll2->>Peer: 轮询得 WRITE_WITH_IMM CQE (imm opcode=CLOSE)
    Note over Peer: PostEmptyRecvWorkerRecords 回填 recv WR
    Poll2->>Peer: HandleRecvCqe -> OnPeerClose
    Peer->>Peer: PeerCloseState 置 CLOSED (终态吸收)
    Peer->>Peer: NotifyClosed: 置 EPOLLHUP + EPOLLRDHUP + 写 eventfd
    Poll2-->>App2: epoll_wait 返回 HUP + RDHUP
    App2->>Peer: readv 先排尽剩余数据
    App2->>Peer: readv 无数据时返回 0 (EOF)
    App2->>Peer: writev 返回 -1 EPIPE
    Note over App2: 应用随后 close -> 对端跳过 post (IsPeerClosed) 直接 libc close
```

对端读语义判据（`core/urma/tx_rx/urma_data_rx_ops.cpp:519-545`，head slot 无数据时）：

| 对端状态 | readv 返回 | writev 返回 |
|----------|-----------|------------|
| `RESET`（异常断开） | `-1 / ECONNRESET` | `-1 / EPIPE` |
| `CLOSED`（对端 CLOSE）/ `IsClosed()`（本地 HUP）/ `SHUT_WR`（对端半关） | `0`（EOF，数据已排尽后才报告） | `SHUT_WR` 时仍可写；`CLOSED` 时 `-1/EPIPE` |
| 正常（无数据） | `-1 / EAGAIN` | 正常 |

写侧拦截（`core/urma/tx_rx/urma_data_tx_ops.cpp:253-274`）：`SOCK_STAT_CLOSE / IsPeerClosed / IsPeerReset / IsClosed` → `-1/EPIPE`；`IsWriteShutdown`（本端 SHUT_WR）→ `-1/EPIPE`。

epoll 上报细节（`urma_event_epoll.cpp:313-324`）：`EPOLLHUP|EPOLLRDHUP`（closed bits）**无条件上报**（对齐内核语义，应用未关注也报告），普通事件位按 `reach & interest` 过滤；ET/ONESHOT 模式取走即清，LT 模式保留并重写 eventfd。

### 3.3 SHUTDOWN 半关闭通知

入口：`UB_API_WRAP(shutdown)`（`ubsocket_sock.cpp:61`）→ URMA socket 走 `UrmaSocket::Shutdown(how)`（`urma_socket.cpp:360`），其余透传 libc。

```mermaid
flowchart TD
    A["shutdown how"] --> B{"how 合法? SHUT_WR/SHUT_RD/SHUT_RDWR"}
    B -- 否 --> Z["-1 EINVAL"]
    B -- 是 --> C{"IsBindRemote 已建链?"}
    C -- 否 --> Z2["-1 ENOTCONN"]
    C -- 是 --> D{"含 SHUT_WR 且本端未置过?"}
    D -- 是 --> E["jetty 或 send_buf 已销毁则 -1 ENOTCONN"]
    E --> F["先 MergeLocalCloseState SHUT_WR 尽早阻断并发 writev"]
    F --> G{"对端已 CLOSED/RESET?"}
    G -- 是 --> H["跳过 post 仅本地生效"]
    G -- 否 --> I["PostShutdownWriteToPeer: post SHUTDOWN 即 SHUTDOWN_NOTIFY"]
    I -- 失败 --> J["WARN: best-effort，半关闭本地语义已生效"]
    D -- 否 --> K{"含 SHUT_RD 且未置过?"}
    K -- 是 --> L["MergeLocalCloseState SHUT_RD 仅本地生效: readv 直接 0 EOF，不通知对端"]
    K -- 否 --> M["return 0"]
    H --> M
    J --> M
    L --> M
```

- **对端收到 SHUTDOWN**（`urma_socket.cpp:538` → `OnPeerShutdownWrite`，`urma_socket.cpp:412`）：`PeerCloseState=SHUT_WR` + `EPOLLRDHUP` + eventfd 唤醒；对端 readv 排尽数据后得 `EOF`，但**对端仍可写**（本端 close 时因 `IsPeerClosed()==false` 仍会 post CLOSE——这是 SHUTDOWN 与 CLOSED 的关键区别，`urma_socket.h:210` 注释）。
- **SHUTDOWN 发送 CQE**（`urma_backend.cpp:824`）：`SHUTDOWN_NOTIFY` → `OnPostCtrlOnlyNotificationFinished`（`urma_socket.cpp:403`）释放 ctrl ring 槽（socket 保持存活，与 CLOSE 的 hold 释放不同）；世代不匹配的晚到 ctrl CQE 丢弃（防污染新连接 send_buf 记账）。
- **SHUT_RD 无通知**：对齐 TCP——对端无感知，本端 readv 立即 `0/EOF`。
- RDMA 队列保序保证 SHUTDOWN imm 排在所有已发数据之后（`core/urma/tx_rx/urma_data_rx_ops.cpp:529` 注释），故对端"排尽后 EOF"语义成立。

### 3.4 异常通知（非 graceful）

| 机制 | 触发 | 对端/本端效果 |
|------|------|--------------|
| **keepalive 判死** | 探测包发送数 ≥ `keepalive_probes`（`urma_alive_manager.cpp:146`） | 本端视角 `OnPeerReset`：`PeerCloseState=RESET` + HUP 注入 → 本端 readv `-1/ECONNRESET`（模拟"对端不可达"） |
| **连接级错误 CQE（可路由切换组）** | `ACK_TIMEOUT / RNR_RETRY_CNT_EXC / LOC_ACCESS_ERR / LOC_LEN_ERR / LOC_DATA_POISON` 且 `LinkSwitchEnable`（`urma_backend.cpp:734-776`） | `SOCK_STAT_BROKEN` + raw `shutdown(SHUT_RD)` + 唤醒可读；readv/writev 得 `EPIPE`；记录 `RecordBrokenConn`/`RecordPortError` 供重连时换端口、server 清扫陈旧连接 |
| **本端 abortive linger / post 失败 / 建链失败提前销毁** | jetty Destroy flush 在途 WR | 对端收错误 CQE（`WR_FLUSH_ERR`/远端错误类，`HandleErrorCqe` 仅日志）+ 后续数据不可达，最终由对端 keepalive 判 `RESET` |
| **陈旧连接清扫** | 重连同 peer 携带 `last_conn_id`，server `CleanStaleSock` | 旧连接置 `BROKEN` + `SHUT_RD` + 唤醒（应用感知后关闭） |

### 3.5 POSIX 语义对照总表

| POSIX 场景 | UBSocket 行为 | 实现位置 |
|-----------|--------------|---------|
| `close()` 默认 | 立即返回；FIN-like CLOSE 异步送达 | `ubsocket_sock.cpp:75` |
| `close()` 后 readv | 数据面先排尽，然后 EOF | `core/urma/tx_rx/urma_data_rx_ops.cpp:526-541` |
| `SO_LINGER{1,0}` | abortive，不发 CLOSE，对端最终 `ECONNRESET` | `urma_socket.cpp:298` |
| `SO_LINGER{1,N}` | 阻塞至排空+CLOSE 上屏或 N 秒 | `urma_socket.cpp:309-356` |
| `shutdown(SHUT_WR)` | SHUTDOWN imm 通知；对端 drain 后 EOF、仍可写 | `urma_socket.cpp:360` |
| `shutdown(SHUT_RD)` | 仅本地 EOF，无通知 | `urma_socket.cpp:386` |
| 对端 `close()` | `CLOSE` imm → HUP+RDHUP → readv EOF | `urma_socket.cpp:188` |
| 对端 RST | 错误 CQE/keepalive → `ECONNRESET` | `urma_socket.cpp:195` |
| 写已关闭连接 | `-1/EPIPE` | `core/urma/tx_rx/urma_data_tx_ops.cpp:256` |

---

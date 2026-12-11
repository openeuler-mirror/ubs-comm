# UBSocket Socket ACK 超时检测设计文档

## 1. 概述

在 URMA 连接的发送侧检测有数据在途、但持续没有有效协议 ACK 的情况，覆盖主动建链和被动接入两端。`send` 和 `writev` 统一在数据 batch 提交处记账，ACK 侧沿用现有去重。每个启用功能的进程启动一个 `PeriodicManager` 线程，扫描有待确认 batch 的连接和待摘除的过渡节点。

使用连接级 ACK 无进展超时。超时后，UBSocket 将连接标记为 `SOCK_STAT_BROKEN`。主动建链的一端还会记录旧连接号，供下次建链携带。bRPC 下次写入收到 `EPIPE` 后按已有流程关闭旧 fd，UBSocket 复用现有延迟关闭队列回收剩余发送资源。

## 2. 动机与目标

### 2.1 动机

URMA 数据 post 成功后，部分发送资源要等对端协议 ACK 才能释放。对端应用读取停顿、接收处理延迟或数据 ACK 路径异常时，KeepAlive 仍可能正常，发送侧却会持续积压待确认 batch。

### 2.2 目标

- 记录本端最近成功发送时间、最近有效 ACK 时间和在途 batch 数。
- 在超时日志中关联连接、在途数量和等待时长。
- 在 ACK 超时后让 bRPC 通过后续写入失败发现断链，沿用现有的对端通知和发送资源回收路径。
- 开启发送信用流控（`tx_fc`）时，判死的同时归还该连接在途的发送信用，不等到连接关闭（§4.5）。
- 按固定周期扫描活跃链，链表为空时休眠到下一轮。
- 保持原生 TCP 和 TCP fallback 的现有 I/O 语义。

### 2.3 范围约束

首版检测连接级 ACK 无进展。逐条消息超时需要保存每条待确认消息的发送时间，模型见 §5.5。协商启用本地 SEND CQE 释放的 shared inline batch 沿用现有完成路径。fd 生命周期由 bRPC 的现有关闭流程管理，连接失败和回收语义见 §4.5 和 §6.2。

## 3. 架构

### 3.1 系统架构

```text
URMA 发送端                                                   URMA 对端

send / writev
      |
      v
DataTx::WriteV -> UrmaTxOps -> URMA 数据 batch post --------> 接收数据
                                     |                           |
                                     | 成功 post                 | 协议 ACK
                                     v                           v
                              UrmaSocket 状态 <--------- 本端 CQE poller
                                     |                      ACK 校验和去重
                                     | 登记并持有对象引用
                                     v
                              PeriodicManager
                                     |
                                     v
                              标记 BROKEN，主动端记录旧连接号
                                     |
                                     v
                              bRPC 写失败 -> close -> UBSocket 延迟回收
```

### 3.2 架构层级

| 层级 | 职责 |
| --- | --- |
| POSIX API 和通用数据层 | 分发 `send` / `writev`，返回原有字节数和 errno。 |
| URMA 数据层 | 准备数据 WR、提交 batch、分发和校验协议 ACK。 |
| `UrmaSocket` | 保存连接级计时状态，推进 `BROKEN` 状态并记录旧连接号。 |
| `PeriodicManager` | 持有进程级监测实例，管理活跃链，判定超时、摘链、输出日志并释放监测引用。 |
| `UrmaBackend` | 读取配置，按 backend 生命周期启动和停止监测。 |
| bRPC 和现有关闭流程 | bRPC 处理连接失败并关闭 fd，UBSocket 尝试通知对端并延迟回收。 |

监测模块位于 `core/urma/urma_periodic_manager.h/.cpp`。`UrmaSocket` 内嵌 `TxAckTimerState`，在发送收尾时更新时间，有待确认 batch 时直接向 `PeriodicManager::Instance()` 登记。`UrmaBackend` 负责启停，`PeriodicManager` 在实现文件中读取连接状态并维护活跃链。

## 4. 行为设计

### 4.1 连接监测生命周期

| 状态 | 进入条件 | 后续行为 |
| --- | --- | --- |
| 空闲 | 已建链且当前没有待确认 batch | 一次发送收尾时还有未确认 batch，就开始计时并登记。 |
| 活跃 | 有待确认 batch，连接仍可监测 | post 前加计数，失败后回滚。有效 ACK 减计数并推进无进展期限。 |
| 已断链 | 一段连续无进展达到阈值且成功转入 `SOCK_STAT_BROKEN` | 同轮摘链，后续写入返回 `EPIPE`。有效的晚到 ACK 仍可回收对应资源。 |
| 待摘除 | ACK 清零或连接进入终态 | 下轮扫描摘除。清零后再次发送可复用已有登记。 |
| 停止 | 功能关闭、初始化回滚或 `ubsocket_uninit()` | 关闭登记入口，等待线程下轮摘链并退出，释放监测引用。 |

监测对象为已绑定远端 URMA 资源且有待确认 batch 的连接，覆盖 `connect()` 和 `accept()` 两端。同步和异步建链均以 `IsBindRemote()` 识别 URMA 就绪。本地 `close`、双向 shutdown、对端 `CLOSE` / `RESET` 或 `SOCK_STAT_BROKEN` 后退出监测。单独 `SHUT_WR` 阻止新数据 post，先前提交的 batch 仍可等待 ACK。

### 4.2 发送、计数与登记

| 埋点 | 覆盖和计数精度 |
| --- | --- |
| `SocketBase::Send` | 覆盖 `send`，URMA 分支把 buffer 包成一个 `iovec` 后直接调用 `tx_.WriteV`。 |
| `SocketBase::WriteV` | 覆盖 `writev`，`SocketBase::Send` 直接进入 `DataTx::WriteV`。 |
| `DataTx::WriteV` / `UrmaTxOps::WriteV` | 两个 API 都经过这里，但返回值是字节数。一次调用可能拆成多个 batch，也可能提交部分 batch 后短写。 |
| URMA 数据 post | **选定位置。** 每个预期收到协议 ACK 的 batch 在提交前加一。提交失败后回滚，首次有效 ACK 到达后减一。 |

Legacy ring 接入 `UrmaTxOps` 和 `DataTxPlanExecutor` 的数据 `PostWriteImm`。Shared conn-buf 接入 `DataTxPlanExecutor::PostImmWithBuf` 中的数据 `PostSendImmWithBuf`。零长度写、参数校验失败、流控拦截、控制面 post 及无需协议 ACK 的 batch 跳过记账。

```mermaid
sequenceDiagram
    participant App as Client 应用
    participant TX as URMA 发送路径
    participant S as UrmaSocket
    participant J as URMA Jetty
    participant M as PeriodicManager
    App->>TX: send 或 writev
    TX->>TX: 构建计划并准备本批 WR
    alt 本批预期有协议 ACK 且连接启用监测
        TX->>S: 增加在途计数，新一轮先清发送时间
        TX->>J: 锁外提交数据 post
        J-->>TX: 返回提交结果
        opt 提交失败
            TX->>S: 原子回滚在途计数
        end
    else 原有路径
        TX->>J: 提交数据 post
    end
    opt 已启用监测且本次调用有成功发送字节和在途数据
        TX->>S: 本次发送收尾更新最近发送时间一次
        opt 尚无登记
            S->>M: Register 并复核状态
        end
    end
    TX-->>App: 返回本次写入结果
```

参考 [send](../../src/ubsocket/csrc/core/ubsocket_socket.cpp#L139)、[writev](../../src/ubsocket/csrc/core/ubsocket_socket.h#L307)、[DataTx::WriteV](../../src/ubsocket/csrc/core/ubsocket_data_tx.cpp#L49)、[Legacy 数据提交](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_ops.cpp#L268)、[Shared 数据提交](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_plan_executor.cpp#L649)。

### 4.3 ACK 校验、去重与记账

| 数据类型 | 确认信号 | 记账入口 |
| --- | --- | --- |
| Large / Compose | 对端 `POST_WRITE` | `HandlePostWrite` 的 legacy ring 与 provider 成功分支。 |
| 使用协议 ACK 的 inline | 对端 `WRITE_IN_BAND_ACK` | `HandleWriteInBandAck` 的 legacy ring 与 provider 成功分支。此 ACK 在对端消费完 payload 后发出。 |
| 协商启用 `InlineCqeReleaseEnabled()` 的 shared inline | 本地 SEND CQE | `HandleInlineSendCompletion` 按现有逻辑释放发送页。跳过远端 ACK 记账。 |

```mermaid
sequenceDiagram
    participant Peer as 对端接收路径
    participant P as Client CQE poller
    participant S as UrmaSocket
    Peer-->>P: POST_WRITE 或 WRITE_IN_BAND_ACK
    P->>S: 按现有逻辑定位并校验 slot
    alt 首次有效 ACK
        S->>S: 原子写入 ACK 时间并递减在途计数
        S->>S: 完成现有 slot 消费和资源回收
        opt 计数归零
            S->>S: 等待扫描摘除，下轮预增时清空发送时间
        end
        S-->>P: 按原有语义通知可写
    else 重复过期或身份不符
        S-->>P: 按原有路径丢弃
    end
```

在 `ValidateAckSlot` 或 `ValidateProviderAckHead` 所在的成功分支中，ACK 被认领后，在 slot 释放供复用之前调用 `OnDataAck`。首次有效 ACK 更新 ACK 时间并递减在途计数。连接退出监测后，有效 ACK 沿用现有完成路径。

参考 [slot 校验与 POST_WRITE](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L1017)、[inline ACK 与本地 SEND CQE](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L1187)、[对端 inline ACK 条件](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_rx_ops.cpp#L1667)。

### 4.4 活跃连接扫描与超时判定

```mermaid
flowchart TD
    A[等待扫描周期] --> B{停止监测}
    B -->|是| K[清理登记和引用后退出]
    B -->|否| C[取走待接入链并扫描活跃链]
    C --> D{还有节点}
    D -->|否| A
    D -->|是| E[读取原子计时字段和连接状态]
    E --> F{需要摘链或超时}
    F -->|否| D
    F -->|是| I[获取计时锁并复核]
    I --> J{仍需摘链或超时}
    J -->|否| D
    J -->|是| L{确认超时且成功转为 BROKEN}
    L -->|否| G[摘链并清空登记标志]
    G --> H[解锁并释放引用]
    H --> D
    L -->|是| M[保存快照并摘链]
    M --> N[解锁后记录旧连接号并写日志]
    N --> P[释放监测引用]
    P --> D
```

统一使用单调时钟纳秒。在途 batch 大于零且已有发送收尾时间时，计算 `progress_time = max(tx_last_time_, tx_ack_time_)`。`now - progress_time >= timeout_ns` 时进入摘链候选，持计时锁复核后再推进状态。发送收尾和有效 ACK 都可以推进超时起点。

提交操作返回前也占用一个在途计数。如果本轮已有发送时间，且新的 post 长时间未返回，该等待也可以触发断链。计时字段使用原子快照，超时以摘链前的复核为准。晚到的 ACK 沿用正常完成路径。

| 示例 | 判定 |
| --- | --- |
| 阈值 100 ms，两个发送调用分别在 0 ms 和 80 ms 收尾，均无 ACK | 以最近一次发送的 80 ms 为起点，从 180 ms 起可判超时。 |
| 90 ms 首次收到有效 ACK，仍有 batch 在途，之后无新 ACK | 新一段无进展从 90 ms 起算，190 ms 起可判超时。 |
| ACK 清零后空闲一段时间，再发新 batch | 从新一轮第一次发送收尾起算。 |

### 4.5 ACK 超时断链与资源回收

```mermaid
sequenceDiagram
    participant M as PeriodicManager
    participant S as 本端 UrmaSocket
    participant B as 本端 bRPC
    participant P as 对端 UBSocket
    participant R as 现有延迟关闭队列
    M->>S: 确认超时并推进 BROKEN
    M->>M: 摘链并释放 timer 锁
    opt 由本端主动建链
        M->>S: 记录旧 conn_id
    end
    M->>S: 摘掉等待登记并归还在途发送信用
    B->>S: 下一次 send 或 writev
    S-->>B: 返回 EPIPE
    B->>S: 走现有失败处理并调用 close
    S->>R: DeferClose 持有队列引用
    opt 控制通道可用且关闭配置允许
        S-->>P: PostCloseToPeer 尝试发送 CLOSE
        P->>P: 收到 CLOSE 后调用 OnPeerClose
    end
    R->>S: 到期扫描归还队列引用
    opt 最后一份引用归还
        S->>S: UnInitialize 回收剩余在途发送资源
    end
```

1. 超时分支推进本端 `BROKEN` 状态，主动建链的一端同时记录坏链。bRPC 下次写入收到 `EPIPE` 后进入已有失败处理，回收 socket 时调用 `close()`。无后续 I/O 的连接依赖应用超时或其他现有断链事件触发关闭。
2. `close()` 摘除旧 socket 和 epoll 映射，通过 `DeferClose()` 把旧对象放入延迟队列，随后沿用 `PostCloseToPeer()` 尝试发送零 payload 的 `CLOSE`。送达后，对端读取剩余数据后看到 EOF。客户端记录了旧连接号时，下次建链可携带 `last_conn_id` 协助服务端标记旧连接失效。服务端先发现超时时，对端通过 `CLOSE` 或现有错误感知机制发现断链。
3. 当前基线通过 `UrmaBackend::ScheduleDeferredCloseSweep()` 在 `UrmaResourceReaper` 中每秒扫描一次 `DeferClose()` 队列。关闭入队满 30 秒后释放该队列引用。扫描随完整 URMA backend 初始化启动，独立于 KeepAlive 配置。
4. 最后一份引用释放时，`UnInitialize()` 扫描 dedicated send ring 的剩余 `BlockRef` 和 TX credit，shared provider 通过 `OnSocketClose()` 归还剩余 4 KiB 发送页及其引用和 credit。dedicated send ring 等已拆除的资源交给 `UrmaResourceReaper` 异步销毁。超时线程持有的引用在坏链登记和日志输出后释放。
5. 开启发送信用流控（`tx_fc`）时，判死分支同时调用一次 `socket->FcTxCredit().IsolateTxCredit()`（`UrmaFcTxCredit::IsolateTxCredit`，发端流控的整体设计见 [UBSOCKET-TX-FLOW-CONTROL-DESIGN.ch.md](UBSOCKET-TX-FLOW-CONTROL-DESIGN.ch.md)）：取走该连接在途的发送信用还回进程级信用池，给 socket 打隔离标记，并摘掉它的等待登记。`WriteVOnce` 之所以敢对 `BROKEN` 连接直接返回 `EPIPE`，前提是在途信用已经归还——错误 CQE 路径满足，ack 超时路径由此补齐。不补的话，没有后续 I/O 的死连接会一直押着信用，同一进程的其余连接全部被拒。隔离标记覆盖"写者刚过 `EPIPE` 检查、还没进信用闸门"的并发窗口，在途账为空时同样要打：否则那个写者会给死连接充上一笔永远没人确认的信用。先摘等待登记再归还，归还触发的唤醒才不会被死连接的队头吞掉。

30 秒从 bRPC 调用 `close()` 入队时起算，到达后由下一次扫描处理。它只约束延迟队列持有的引用。如果 bRPC 尚未关闭旧 fd，或 `CLOSE` 已提交但 pending-close 引用尚未释放，实际析构还会继续等待。`CLOSE` 的发送 CQE 负责释放 pending-close 引用，它不表示对端的 RDMA READ 已排空。晚到 ACK 和 CQE 继续由现有完成路径处理，超时线程只摘除计时登记，并归还在途的发送信用。

参考 [close 入口](../../src/ubsocket/csrc/ubsocket_sock.cpp#L75)、[CLOSE 通知](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L461)、[延迟关闭队列](../../src/ubsocket/csrc/core/ubsocket_socket.cpp#L61)、[连接资源回收](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L270)、[重连旧连接清理](../../src/ubsocket/csrc/core/urma/urma_conn_ops.cpp#L422)。

### 4.6 普通关闭与进程退出

```mermaid
sequenceDiagram
    participant API as ubsocket_uninit
    participant M as PeriodicManager
    participant W as 监测线程
    participant R as URMA 资源
    API->>M: Stop
    M->>M: 关闭登记入口
    W->>W: 下轮检查停止状态
    W->>W: 摘除活跃和待接入节点
    W->>W: 解锁后释放 socket 引用
    W-->>M: 线程退出
    M-->>API: join 完成
    API->>R: 原有关闭清扫与 ReleaseAll
    API->>R: 停止 URMA backend 并释放资源
```

普通 `close` 推进现有终态，由监测线程下轮摘链，关闭路径无需 join。正常退出在 URMA 关闭清扫和 `ArraySet<Socket>::ReleaseAll()` 前停止监测，初始化失败回滚也调用幂等 `Stop()`。已确认的日志快照可能在随后关闭完成后输出，日志仍关联原对象及判定时间。

参考 [OnLocalClose](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L350)、[UrmaBackend 初始化及回滚](../../src/ubsocket/csrc/core/urma/urma_backend.cpp#L123)、[ubsocket_uninit](../../src/ubsocket/csrc/ubsocket.cpp#L226)。

## 5. 接口与数据结构设计

### 5.1 `UrmaSocket` 数据结构

`UrmaSocket` 内嵌一份 `TxAckTimerState`。断链方案使用 `SOCK_STAT_BROKEN` 标记超时终态，移除原告警去重标志 `tx_ack_timeout_reported_`。

```cpp
#include <atomic>

class UrmaSocket;

struct TxAckTimerState {
    std::atomic<uint64_t> tx_last_time_{0};
    std::atomic<uint64_t> tx_ack_time_{0};
    std::atomic<uint32_t> tx_inflight_count_{0};
    std::atomic<bool> tx_timer_added_{false};
    UrmaSocket *next_for_tx_timer_{nullptr};
    SpinLock timer_spin_lock_;
};
```

| 字段 | 更新规则 |
| --- | --- |
| `tx_last_time_` | 有在途数据时，最近一次成功 `send` 或 `writev` 的收尾时间。拆包或短写时，每次调用更新一次。新一轮 `0 → 1` 时先清为 `0`，发送收尾后再开始计时。 |
| `tx_ack_time_` | 最近一次有效协议 ACK 的时间。初始值 `0` 表示尚无 ACK。 |
| `tx_inflight_count_` | 统计正在提交或等待 ACK 的 batch。post 前加一，提交失败或首次有效 ACK 到达时减一。容量须覆盖单连接最大在途 batch 数。 |
| `tx_timer_added_` | 待接入链、活跃链和扫描中的节点均视作已登记，最终摘除时才置回 `false`。发送收尾在锁外读取，登记时在锁内复核。 |
| `next_for_tx_timer_` | 侵入式单链表链接。节点在待接入链时由列表锁保护，移交后由监测线程独占。摘链时先清链接再清登记标志。 |
| `timer_spin_lock_` | 保护新一轮在途初始化、挂链和摘链。扫描发现摘链候选后持锁复核，普通节点在锁外读取。 |

新一轮先清发送时间，再以 release 发布在途计数。非零计数的加一和发送收尾、扫描读取计数使用 acquire。有效 ACK 先更新时间，再以 release 递减计数。两个时间字段和登记标志使用 relaxed，登记标志涉及链操作时由锁保护。

### 5.2 `PeriodicManager` 数据结构

```cpp
class PeriodicManager {
public:
    static PeriodicManager &Instance() noexcept;
    Result Start(uint32_t timeoutMs) noexcept;
    void Stop() noexcept;
    void Register(UrmaSocket &socket) noexcept;

private:
    void Run() noexcept;
    UrmaSocket *Scan(UrmaSocket *&active) noexcept;

    uint32_t timeout_ms_{0};
    std::mutex list_mutex_;
    std::thread worker_;
    UrmaSocket *pending_head_{nullptr};
    bool accepting_{false};
};
```

`pending_head_` 和 `accepting_` 由 `list_mutex_` 保护，活跃链表头由监测线程局部持有。每次登记持一份 `IncreaseRef()`，节点在两条链间移交时沿用该引用。最终摘除才在锁外调用 `DecreaseRef()`。`Start` 和 `Stop` 由 backend 串行调用，`Register` 可与 `Stop` 并发。

### 5.3 内部接口

| 接口或职责 | 行为 |
| --- | --- |
| `UrmaSocket::PostTrackedData` | post 前调用 `AddTxAckInflight()`，driver 在锁外执行，失败原子回滚。 |
| `UrmaSocket::OnDataAck` | 现有 ACK handler 在首次有效 ACK 的成功路径调用，更新 ACK 时间并递减在途计数。 |
| `UrmaSocket::TryMarkTxAckBroken` | 在已有 `connect_state_lock_` 下将 `SOCK_STAT_ESTABLISHED` 转为 `SOCK_STAT_BROKEN`，返回这次调用是否完成状态推进。 |
| `UrmaSocket::RecordBrokenConn` | 解锁后为 `SOCK_CREATE_TYPE_CONNECT` 连接登记旧连接号。 |
| `UrmaFcTxCredit::IsolateTxCredit` | 判死分支在解锁后调用：先给 socket 打隔离标记（账面为空也打，写者可能已过 `EPIPE` 检查），再摘掉等待登记（先摘后还，这笔归还触发的唤醒不会落到死登记的队头上），最后取走在途发送信用还回信用池。只影响发送信用流控，不改断链行为。 |
| `PeriodicManager::Register` | 依次获取 `list_mutex_`、`timer_spin_lock_`，复核接收状态、连接、计数和登记标志，通过后持引用并挂入待接入链。 |
| `PeriodicManager::Scan` | 遍历合并后的活跃链，原地摘除失效或超时节点，锁外报告本轮确认的超时并归还引用。返回尾节点供下轮拼接。 |
| `UnlinkTimer` | 更新链指针并清除 `tx_timer_added_`。空闲摘链、超时摘链和停止清扫共用。 |
| `UrmaBackend` 生命周期入口 | 仅完整初始化时启动监测，正常退出及失败回滚时停止。 |

新增逻辑保留在 URMA 内部。`PeriodicManager` 调用 `UrmaSocket` 的状态与坏链记录入口，`UrmaSocket` 使用现有 backend 的坏链记录。断链入口沿用软件超时判据，硬件 CQE 的 `TryBreakConnection()`、路径冷却和 link switch 配置继续服务原有错误路径。

### 5.4 锁顺序、引用与唤醒

- 发送线程在锁外准备 buffer 和 WR。计数非零时通过 CAS 加一，首次从零变为一时持锁清除上一轮时间再发布计数。URMA post 和失败回滚在锁外执行。`WriteVOnce()` 返回正字节数且仍有在途数据时，在锁外更新时间一次。功能关闭时直接走原有 post。
- 新一轮在收到发送收尾时间前跳过超时判断。对已登记连接，扫描把仍在 post 调用中的 batch 计入在途。ACK 在 post 返回前到达时同样完成一次递减。
- 发送线程在 `WriteVOnce()` 收尾时锁外更新时间并读取登记标志。若 ACK 已清零，`Register` 复核后跳过。若旧登记尚未摘除且已重新活跃，则复用旧登记。
- 监测线程持列表锁，把待接入链接到上轮活跃链尾，释放列表锁后只扫一轮，然后休眠。`accepting_` 由列表锁保护。`Stop()` 关闭登记入口，worker 下一轮取走剩余登记后摘链并释放引用。停止等待最多包含当前扫描及一个休眠周期，另计调度时间。
- 普通扫描读取原子快照。遇到摘链候选时持 `timer_spin_lock_` 复核，超时通过 `connect_state_lock_` 做条件状态更新。应用 `close()` 已写入 `SOCK_STAT_CLOSE` 时，扫描只摘链。
- 日志、坏链登记和引用释放在 socket 锁外执行。监测通过持引用的对象关联连接身份。发送缓冲区继续由有效 ACK、本地 CQE 或既有关闭路径归还。

发送记账、ACK 记账和周期扫描统一使用 `ubsocket_get_timeNs()`。aarch64 启用 `ENABLE_CPU_MONOTONIC` 时沿用该函数的整数 MHz 换算。状态同步沿用 `SpinLock`、ACK 校验和引用计数。`Register()` 的复核用于处理解锁后 ACK 清零、close 或停止接收登记等状态变化。

### 5.5 逐消息超时扩展

连接级聚合字段无法识别某条旧 batch 卡住而其他 ACK 持续返回的情形。逐消息模型为每个在途 batch 增加 `seq`、`post_time` 和链表链接。成功 post 后按提交顺序入链，ACK 沿用现有 slot 身份校验并直接摘除对应节点，支持乱序确认。扫描以最老未确认节点的 `post_time` 判超时，记录数受单连接最大在途量约束。活跃连接登记、线程启停和 ACK 接入点可复用。

## 6. 横切设计

### 6.1 幂等性与并发约束

| 场景 | 保证 |
| --- | --- |
| 重复 ACK、过期 ACK、slot 复用 | 沿用现有 slot 状态和序号校验。只有首次有效 ACK 减计数并推进超时期限。 |
| 快 ACK 早于 post 调用返回 | post 前已增加计数。ACK 可先更新时间并递减，成功 post 返回时直接收尾。 |
| 清零摘除与发送并发 | 扫描和发送在同一 socket 锁下复核状态。先摘除就重新登记，先发送则保留旧登记。 |
| ACK 与判超时并发 | 扫描复核原子快照后提交断链。状态转入 `BROKEN` 后，已有 batch 的有效 ACK 仍按现有流程完成。 |
| `close()` 或错误 CQE 与超时并发 | 仅成功将 `SOCK_STAT_ESTABLISHED` 转为 `SOCK_STAT_BROKEN` 的超时分支记录坏链。已有 `CLOSE` 或 `BROKEN` 时释放监测引用。 |
| 登记与停止并发 | `accepting_` 和待接入链在同一管理器锁下更新。停止接收登记后，新申请直接返回。 |

### 6.2 超时、重试及故障恢复

| 场景 | 行为 |
| --- | --- |
| post 失败或资源不足 | 按现有逻辑返回错误或已成功写入的字节数，失败 post 在返回前回滚计数。 |
| ACK 无进展到期 | 连接进入 `BROKEN` 后摘链并记一次日志，bRPC 下次写入收到 `EPIPE` 后走关闭流程。 |
| 超时后有效 ACK 到达 | 仍按现有逻辑扣减计数并归还该 batch 的发送资源，连接保持终态。 |
| `CLOSE` 发送失败或未送达 | 沿用现有 `close()` 的失败收尾，重连握手可通过旧连接号协助对端清理。 |
| KeepAlive 关闭 | `UrmaResourceReaper` 仍扫描延迟关闭队列。 |
| 线程启动失败 | 已启用功能时沿用 backend 初始化失败回滚，并记录原因。 |

回收边界沿用现有关闭流程。协议 ACK 到期触发状态推进和坏链登记，`UnlinkTimer()` 只摘除计时节点。`ReleaseOnAck()` 继续处理已完成的单个发送槽位，剩余资源由关闭路径批量回收。

### 6.3 资源预估

| 资源 | 消耗 |
| --- | --- |
| 线程 | 启用时每进程一个，固定周期扫描；活跃链为空时跳过节点遍历。 |
| 内存 | 每连接固定状态，无每个链表节点的堆分配。登记仅持一份引用。在 aarch64 上以 `sizeof` 实测状态结构大小。 |
| 热路径 | 计数非零时，受监测 batch 在 post 前使用 CAS 加一。新一轮初始化、挂链和摘链使用计时锁。失败回滚、有效 ACK 和写入收尾使用原子操作。 |
| 扫描 | 单轮 `O(A + D)`，`A` 为仍活跃的登记数，`D` 为本轮待摘除的登记数。 |

## 7. 部署

| 文件或模块 | 变更 |
| --- | --- |
| `core/urma/urma_socket.*` | Socket 状态、数据 post 和 ACK 记账，增加超时状态推进及坏链记录入口。 |
| `core/urma/urma_periodic_manager.*` | 单线程监测、登记链、周期检查、超时摘链和引用回收。 |
| `core/urma/tx_rx/urma_data_tx_ops.cpp`、`urma_data_tx_plan_executor.cpp` | 接入预期收到协议 ACK 的数据 post 路径。 |
| `core/urma/urma_setting.*`、`urma_backend.*` | 配置解析、完整初始化、失败回滚和停止。 |
| `ubsocket.cpp` 的 backend 生命周期调用处 | 在关闭清扫及资源释放前停止监测。 |

随 UBSocket 进程部署。`PeriodicManager` 只在 URMA 完整初始化且启用 ACK 超时时启动。延迟关闭扫描沿用 `UrmaResourceReaper`。bRPC 继续使用已有的写入和关闭接口。

## 8. 使用指南

### 8.1 超时配置

```bash
export UBS_TX_ACK_TIMEOUT_MS=3000
```

Socket ACK 检测默认启用，阈值为 `1000 ms`。在启动 URMA 进程前设置正值可以覆盖阈值，设置为 `0` 可以关闭该进程的 ACK 超时断链。扫描周期按 `timeout_ms / 4` 计算，限制在 `1–1000 ms`，默认休眠间隔为 `250 ms`。发现时间还受扫描耗时和调度延迟影响。

生产阈值应计入正常的 peer 处理、流控排队及调度延迟。使用协议 ACK 的 inline 还需计入对端应用正常的读取间隔。

## 9. 可观测性

### 9.1 结构化日志

每次成功推进超时断链输出一条告警。连接身份沿用 `LogInfo()`，另输出 `inflight`、`last_tx_ns`、`last_ack_ns`、`ack_wait_ms` 和 `timeout_ms`。首次有效 ACK 前 `last_ack_ns` 为 `0`。锁内采集快照，锁外输出。

### 9.2 验证数据

集成验证按同一 `conn_id` 核对超时告警、bRPC 关闭、延迟摘队和剩余资源回收。使用现有性能工具核对扫描延迟和通信性能。

## 10. 升级、兼容与验证

### 10.1 兼容性及回滚

| 场景 | 行为 |
| --- | --- |
| Client 与 server 混合版本 | 沿用 `POST_WRITE`、`WRITE_IN_BAND_ACK`、`CLOSE` 和已有建链字段，两端可独立升级。 |
| Shared inline CQE 能力协商 | 启用时只使用本地 SEND CQE 释放。禁用时按远端协议 ACK 记账。 |
| 纯 TCP、TCP fallback | 沿用原有 I/O、epoll 和 errno 语义。 |
| 关闭与回滚 | 将环境变量设为 `0` 后重启对应进程，或直接回退库版本。 |

### 10.2 测试与验收

| 层级 | 验收场景 |
| --- | --- |
| 时间与计数 | 验证发送收尾、有效 ACK 推进、到期边界、ACK 清零和下一轮。一次真超时只推进一次 `BROKEN`，到期前清零只摘链。 |
| 发送路径 | `send`、`writev`、拆包后部分成功、零长度写、流控 `EAGAIN`。控制 ACK 在 post 返回前后分别到达，并验证失败回滚及下一轮 `0 → 1` 时清理旧计时。 |
| 传输和去重 | Legacy ring、provider、Large / Compose、inline ACK、本地 SEND CQE、重复和乱序 ACK、slot 复用。 |
| 并发与生命周期 | 覆盖 ACK、close 与超时竞争，旧节点摘链前后重新发送，晚到 ACK 仍只释放一次，超时摘链后不再登记。停止监测只清理引用。验证禁用保活时线程仍扫描到期条目。 |
| bRPC 集成 | 模拟协议 ACK 停滞，验证下次写返回 `EPIPE`、bRPC 关闭旧 fd、对端 `CLOSE` 行为、重连和延迟回收。覆盖 `CLOSE` 提交失败及 pending-close 引用晚释放，分别检查 shared 页、dedicated `BlockRef` 和 TX credit。 |
| 发送信用流控 | 判死后在途信用回池、等待登记摘除，死连接的写者得 `EPIPE` 且不再扣信用，晚到 ACK 不虚增信用。 |
| 性能与兼容 | 使用 UBSocket `ctest` 验证 URMA、原生 TCP 和 fallback。对比功能关开时的小包吞吐及 P99，分别测量大量空闲连接与高活跃连接数下的扫描成本。 |

并发测试使用 mockcpp 和同步点构造交错，延迟队列测试通过控制关闭时间验证基线的扫描和回收。单用例在 1 秒内完成。接入超时断链后验证 bRPC 关闭及传输资源回收。沿用现有单测文件及 CMake 接入方式。

### 10.3 实现规模估算

| 模块 | 预计新增及修改行数 |
| --- | --- |
| `UrmaSocket` 状态、post 前预增和失败回滚、ACK 记账 | 90–125 行 |
| Legacy / shared post 和 ACK handler 接入 | 25–50 行 |
| `PeriodicManager` 活跃链、定时扫描和退出 | 85–120 行 |
| 配置、backend 启停和告警 | 25–45 行 |
| 生产代码小计 | 225–340 行 |
| 单元测试及构建接入 | 110–175 行 |

上表为连接级 ACK 无进展检测的原有估算。断链逻辑集中在扫描分支、socket 状态与坏链记录入口。逐消息超时另行估算。

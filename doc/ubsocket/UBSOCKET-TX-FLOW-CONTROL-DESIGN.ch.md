# UBSocket 发端流控设计文档

## 1. 概述

发端流控限制一个 UBSocket 进程里“已下发、对端尚未确认”的大消息字节数。URMA 传送大消息时不复制数据：发送端只下发描述符（`PRE_WRITE`），数据留在本端的内存页里，由接收端用 RDMA READ 拉取，拉取完成后回协议 ACK。从下发描述符到收到 ACK，这部分字节一直占着本端的内存页；接收端每次拉取多少只受它自己的接收信用约束，发送端对在途的总量没有约束。

发端流控在发送端补上这个约束。它是纯本端机制，不改协议，两端可以各自升级。机制由四部分组成。

- 进程级信用池：所有连接的在途大消息字节合计不超过 `UBS_FC_TX_CREDIT_BYTES`，默认 16 MiB。
- 单连接上限：一条连接的在途字节不超过 `UBS_FC_TX_CREDIT_PER_CONN_BYTES`，默认 8 MiB，可以配置。一条连接占不满整个信用池。
- 等待与唤醒：放不下的一批数据整批挂起，连接按先到先得排进等待队列；信用归还时从队头起唤醒，被唤醒的写者重新进入 `writev`。
- 异常归还：连接错误完成或 ACK 超时判死时，归还这条连接的全部在途信用并隔离这条连接，其余连接的发送不受影响。

`UBS_FLOW_CONTROL` 为 `tx_fc`（默认）或 `tx_rx_fc` 时启用，只有大消息批（`TxBatchType::LARGE`）计费。

全文使用的名字如下。

| 名字 | 含义 | 单位 | 默认值 |
| --- | --- | --- | --- |
| `UBS_FC_TX_CREDIT_BYTES` | 信用池总额：本进程所有连接的在途大消息字节之和的上限 | 字节 | 16777216（16 MiB） |
| `UBS_FC_TX_CREDIT_PER_CONN_BYTES` | 单连接上限：一条连接的在途字节上限，0 表示不限制 | 字节 | 8388608（8 MiB） |
| `UBS_FC_TX_CREDIT_SHARD_CHUNK` | 借出块：写线程一次从信用池借出的字节数，0 表示关闭分片 | 字节 | 524288（512 KiB） |
| 归还折返阈值 | 归还行里攒到多少字节才回信用池，目前是固定值 | 字节 | 65536（64 KiB） |
| `used_bytes_` | 信用池里已被取走的字节数 | 字节 | 0 |
| `inflightCredit` | 连接在途账：一条连接已从信用池取走、尚未归还的字节数 | 字节 | 0 |
| 计费字节（`charge`） | 一批数据要从信用池取走的字节数，等于这一批大消息的字节数 | 字节 | 由批决定 |
| 停车（park） | 写者拿不到信用，把连接登记进等待队列并返回 `EAGAIN` | — | — |
| 唤醒（wake） | 归还侧通知等待中的连接重新可写 | — | — |
| `wantBytes` | 停车需求：登记时记下的计费字节，唤醒时按它判断放不放得下 | 字节 | 0 |
| `parkTime` | 一份登记第一次停车的时间，决定它在队列里的资历 | 纳秒 | 0 |
| `parkEpoch` | 每次停车发出的编号，写者用它认领自己的登记，0 表示未登记 | 个 | 0 |
| `heldParkTime` | 写者手里持有的停车时间；连接被隔离后是固定值 `kTxCreditIsolated` | 纳秒 | 0 |
| `min_want_` | 等待队列里最小停车需求的下界 | 字节 | 没有等待者时为最大值 |
| `UBS_TX_ACK_TIMEOUT_MS` | ACK 无进展多长时间判死，沿用 ACK 超时检测的配置 | 毫秒 | 1000 |

## 2. 动机与目标

### 2.1 动机

1. 在途字节没有上界。一个进程同时向多条连接下发大消息时，每条连接的对端各自按自己的接收信用拉取，发送端的在途字节随连接数成倍增长，只能由发送端自己限制。
2. 一条连接可以占满信用池。没有单连接上限时，一条连接上的大量数据可以取走全部信用，同一进程的其他连接全部被拒，直到它的 ACK 陆续回来。
3. 对端不回 ACK 时信用不回来。对端进程崩溃、连接出错或停止读取之后，这条连接的在途字节不会再有对应的 ACK。这笔信用如果不归还，就会一直被占着，其他连接被拒的时间取决于这条连接什么时候关闭。
4. 多条连接同时等待时要有确定的恢复顺序。每次归还的都是有限的一批字节，先给谁必须有规则，否则后到的连接可以反复排在先到的连接前面。
5. 热路径要少访问全局数据。如果每次准入取信用、每次 ACK 归还都修改同一个计数，多线程发送时这些操作会在同一个缓存行上互相等待。

### 2.2 目标

- 限制进程内所有连接在途的大消息字节总量。
- 限制单条连接的在途字节，上限可以配置；一条连接到达上限后，其余连接仍能取到信用。
- 只对大消息批计费，小包的发送路径不变。
- 被拒的连接按先到先得恢复，队头优先。
- 连接出错或判死时归还它的在途信用，之后的写入不能再从这条连接取走信用。
- 准入和归还的热路径尽量只访问线程自己的数据。
- 机制可以关闭，关闭后数据面没有额外操作。

### 2.3 范围约束

首版只约束 `TxBatchType::LARGE` 批。`TxBatchType::INLINE` 批的数据在发送环里，在途数量受发送环深度约束。`TxBatchType::COMPOSE` 批当前不计费，它携带的内存页段不在信用池的约束之内。信用池约束的是“已下发未确认”的字节，不限制应用已经申请的内存，也不限制应用一次交给 `writev` 的数据量。

ACK 无进展的判定、连接断开和延迟回收见 [UBSOCKET-SOCKET-ACK-TIMEOUT-DESIGN.ch.md](UBSOCKET-SOCKET-ACK-TIMEOUT-DESIGN.ch.md)，本文只描述判死之后发端流控这一侧的处理。接收侧的信用池（`UrmaFcRxCreditLimiter`）是另一个机制，不在本文范围内。尚未实现的部分见 §5.6。

## 3. 架构

### 3.1 系统架构

```mermaid
flowchart TB
    subgraph SG1["发端（sender）进程"]
        W["写线程<br/>bRPC"]
        AD["信用闸门<br/>FcAcquireTxCreditBytes"]
        LIM["UrmaFcTxCreditLimiter<br/>信用池与等待队列"]
        SB["发送环<br/>PRE_WRITE<br/>描述符"]
        CR["UrmaFcTxCredit<br/>连接在途账"]
        H["UrmaSocket<br/>HandlePostWrite"]
        ERR["错误完成与判死<br/>归还出口"]
        W2["写线程<br/>重新进入 writev"]
    end
    subgraph SG2["收端（receiver）进程"]
        RD["RDMA READ<br/>拉取数据"]
        ACK["POST_WRITE<br/>协议 ACK"]
    end
    W -->|① writev，逐批过闸门| AD
    AD -->|② 取信用| LIM
    AD -->|③ 放行| SB
    SB -->|④ 下发描述符| RD
    RD -->|⑤ 拉取数据| ACK
    ACK -->|⑥ 回协议 ACK| H
    H -->|⑦ 归还| CR
    CR -->|⑧ 回池并唤醒| LIM
    ERR -->|⑨ 归还在途| CR
    LIM -->|⑩ 通知可写| W2
```

**步骤**

1. ① bRPC 的写线程调用 `writev`，进入 `UrmaTxOps::WriteVOnce`。发送计划把数据切成若干批，每一批先过信用闸门。
2. ② 闸门向进程级的限流器取这一批的信用，规则见 §4.3。
3. ③④ 取到信用的批放行，下发 `PRE_WRITE` 描述符，数据留在本端内存页里。
4. ⑤⑥ 收端用 RDMA READ 拉取这一批的数据，拉完后发 `POST_WRITE` 作为协议 ACK。
5. ⑦⑧ 本端 CQE poller 收到 ACK，`UrmaSocket::HandlePostWrite` 把这一批的字节经连接在途账归还给限流器，限流器回池并唤醒等待的连接，见 §4.4。
6. ⑨ 连接出错或 ACK 超时判死时，由错误处理路径归还在途信用，见 §4.8。
7. ⑩ 被唤醒的连接重新变为可写，bRPC 写线程重新进入 `writev`。

### 3.2 架构层级

| 层级 | 职责 |
| --- | --- |
| `UrmaFcTxCreditLimiter`（`fc/urma_fc_tx_credit_limiter.h/.cpp`） | 进程级信用池、等待队列、唤醒匹配，以及两侧分片的策略：何时借出、何时折返、何时排空。 |
| `UrmaFcTxCredit`（`fc/urma_fc_tx_credit.h/.cpp`） | 一条连接的在途字节、写者手里的停车时间、等待登记，以及归还和隔离的入口。 |
| 准入（`fc/urma_fc_tx_credit_admission.h/.cpp`） | 写路径的规则：一批数据计多少字节、快路径与慢路径的顺序、退款、可写提示。 |
| `FcByteShardRegistry`（`fc/urma_fc_tx_credit_shard.h`） | 每线程一行的字节余额登记：行的分配、加法、扣减、整行取出和汇总清零。 |
| `UrmaFcTxCreditStats`（`fc/urma_fc_tx_credit_stats.h`） | 发端流控的全部计数器。 |
| 公共定义（`fc/urma_fc_common.h`） | 限流器的启停开关、等待登记节点 `UrmaTxCreditWaiter`、单连接上限的判定 `TxCreditFitsShare`。 |
| `UrmaFcEventAdapter`（`fc/urma_fc_event_adapter.h/.cpp`） | 启动时初始化限流器，提供唤醒 socket 的通知钩子和 poller 的超时回调。 |
| `DataTxPlanExecutor`、`UrmaTxOps`（`tx_rx/`） | 计费的接入点：逐批取信用、提交失败时退款；被拒时返回 `EAGAIN`；回答可写提示。 |
| `UrmaSocket`、`UrmaBackend`、`PeriodicManager` | ACK 归还、关闭时摘登记；错误完成时归还在途信用；ACK 超时判死时隔离。 |

信用池、连接份额、分片和统计这四个模块只依赖标准库和公共头，不认识 socket。它们与 socket 层的衔接集中在两处：准入模块接收 `UrmaSocket` 参数，`UrmaFcEventAdapter` 安装通知钩子。限流器是进程级的单例（`LeakySingleton`），每个 `UrmaSocket` 内嵌一份 `UrmaFcTxCredit`。

## 4. 行为设计

### 4.1 信用在哪里

信用池里的字节在任意时刻位于下面四个位置之一。

| 位置 | 进入条件 | 离开条件 |
| --- | --- | --- |
| 信用池的余量 | 初始，或者被归还 | 被准入取走，或者被写线程借出一块 |
| 借出行（`acquireShards_` 里写线程自己的那一行） | 分片开启，写线程的行余额不够，并且没有连接在等待 | 本线程之后的准入从这里扣减；余额在折返和排空时回到信用池 |
| 连接在途账（`UrmaFcTxCredit` 的 `inflightCredit`） | 准入通过：信用池或者借出行已经扣减，在途账加上同样的字节数 | ACK 归还、提交失败退款、连接出错或者判死时整账归还 |
| 归还行（`releaseShards_` 里 CQE 线程自己的那一行） | 分片开启，CQE 线程归还 ACK 对应的字节 | 余额达到折返阈值时整行回到信用池，或者被排空 |

这四个位置满足一条记账关系：信用池的已用字节数等于全部连接在途账之和，再加上两侧分片各行余额之和。分片关闭时后一项为零，信用池的已用字节数就等于各连接在途账之和。§5.5 的各条不变式都建立在这条关系上。

### 4.2 计费口径

`UrmaTxOps::WriteVOnce` 把一次 `writev` 的数据按类型切成若干批（`TxPlan`），`DataTxPlanExecutor::Execute` 逐批下发。三种批的处理如下。

| 批类型 | 协议消息 | 数据在哪里 | 计费字节 | ACK 是否归还 |
| --- | --- | --- | --- | --- |
| `TxBatchType::INLINE` | `WRITE_IN_BAND` | 复制进发送环 | 0 | 否 |
| `TxBatchType::LARGE` | `PRE_WRITE` | 留在本端内存页，由对端读取 | 这一批的全部字节 | 是 |
| `TxBatchType::COMPOSE` | `PRE_WRITE_COMPOSE` | 小段复制进发送环，大段留在内存页 | 0 | 否 |

计费只有一处口径：`FcCalcTxCreditBytes` 对 `TxBatchType::LARGE` 返回这一批的字节数，对其余类型返回 0。归还按协议消息区分：`HandlePostWrite` 只对 `POST_WRITE` 归还，`POST_WRITE_COMPOSE` 的 ACK 不归还；连接拆除时只累计 `PRE_WRITE` 槽位上 `block_ref` 的长度。

以 bRPC 的 10 MB 请求为例。数据按 64 KiB 切成 161 个内存块。一条连接上只有一条消息在发送时，bRPC 每次 `writev` 交出凑满 1 MiB 的整块，默认是 17 个块、1,113,568 字节；一条 10 MB 的消息因此分成 10 批，前 9 批各 1,113,568 字节，最后一批 8 个块。同一条连接上排了多条消息时，一次 `writev` 会带更多的块，发送计划再按 `UBS_WRITE_LARGE_THRESHOLD`（默认 64）把一批限制在 65 个块以内。每一批单独计费，ACK 回来一批就归还一批。

参考 [批类型](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_plan.h#L27)、[FcCalcTxCreditBytes](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.h#L31)、[逐批计费](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_plan_executor.cpp#L76)、[按 ACK 类型决定是否归还](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L1075)、[拆除时只累计 PRE_WRITE](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L936)。

### 4.3 准入

每一个计费字节不为 0 的批，在下发之前调用一次 `FcAcquireTxCreditBytes`。返回值等于计费字节表示取到信用，返回 0 表示这一批要等待。

快路径按固定的顺序做四步。

1. 入口检查：读连接的 `heldParkTime`。它等于 `kTxCreditIsolated`，说明连接已经被判死隔离，直接拒绝，不做登记。
2. 份额预判：`UrmaFcTxCredit::FitsTxCredit` 只读地判断这一批放进之后是否超过单连接上限。超过就进入慢路径，不去访问信用池。
3. 取信用：`UrmaFcTxCreditLimiter::AcquireCredit` 从信用池（或者借出行）整批取走计费字节，取不到就是 0。
4. 记在途账：`UrmaFcTxCredit::TryReserveTxCredit` 把同样的字节数加到连接的在途账上。单连接上限不够，或者连接在这期间被判死隔离，预占失败，第 3 步取到的字节原样退回信用池。

“先取信用池、后记在途账”保证连接在途账里的每个字节都是信用池已经扣过的字节，错误路径把在途账整账取出还回信用池时不会多还。“先预判、后取信用池”是为了让已经到达单连接上限的连接不产生信用池的往返：否则它每写一次都要取走再退回，退回还会触发一次持锁的唤醒匹配。

```mermaid
sequenceDiagram
    participant W as 发端（sender）<br/>写线程
    participant A as 发端（sender）<br/>FcAcquireTxCreditBytes
    participant C as 发端（sender）<br/>UrmaFcTxCredit
    participant L as 发端（sender）<br/>UrmaFcTxCreditLimiter
    W->>A: ① FcAcquireTxCreditBytes<br/>(socket, charge)
    A->>C: ② HeldParkTime()
    C-->>A: ② 返回手里的停车时间
    alt 连接已被隔离
        A-->>W: ③ 返回 0，不做登记
    else 连接正常
        A->>C: ④ FitsTxCredit<br/>(charge, perConnBytes)
        C-->>A: ④ 返回份额放不放得下
        A->>L: ⑤ AcquireCredit(charge)
        L-->>A: ⑤ 返回 granted
        A->>C: ⑥ TryReserveTxCredit<br/>(charge, perConnBytes)
        C-->>A: ⑥ 返回预占结果
        opt 预占失败
            A->>L: ⑦ ReleaseCredit(granted)
        end
    end
    Note over W,L: 没有取到信用时进入慢路径
    A->>L: ⑧ ParkSocket<br/>带上停车需求与单连接上限
    L-->>A: ⑧ 返回 parkEpoch 与 parkTime
    A->>C: ⑨ CompareExchangeHeldParkTime<br/>(heldParkTime, parkTime)
    C-->>A: ⑨ 返回是否发布成功
    alt 发布失败
        A->>L: ⑩ UnparkSocketIfEpoch<br/>(waiter, parkEpoch)
        A-->>W: ⑪ 返回 0
    else 发布成功
        A->>L: ⑫ ShardReclaimAll()
        A->>A: ⑬ 重新走一遍快路径
        opt 仍然没有取到
            A-->>W: ⑭ 返回 0，登记保留
        end
    end
    opt 取到信用
        A->>L: ⑮ 摘掉这次的登记
        A->>C: ⑯ CompareExchangeHeldParkTime<br/>(heldParkTime, 0)
        C-->>A: ⑯ 返回是否清除成功
        alt 清除失败
            A->>C: ⑰ ReturnTxCredit<br/>(granted, false)
            A-->>W: ⑱ 返回 0
        else 清除成功
            A-->>W: ⑲ 返回 granted
        end
    end
```

**步骤**

1. ① 写线程对一批数据调用 `FcAcquireTxCreditBytes`。
2. ② 读取连接的 `heldParkTime`，判断连接是否已被隔离。
3. ③ 已隔离的连接直接得到 0，不登记。
4. ④ 份额预判 `FitsTxCredit`，只读，不改任何账。
5. ⑤ 向信用池取这一批的字节，结果记为 `granted`，取不到时为 0。
6. ⑥ 预占连接份额 `TryReserveTxCredit`，把字节记到连接在途账上。
7. ⑦ 预占失败时，把第 ⑤ 步取到的字节退回信用池。
8. ⑧ 慢路径先调用 `ParkSocket` 登记，带上这一批的需求和单连接上限。
9. ⑨ 用比较交换把登记的 `parkTime` 发布到连接上。
10. ⑩⑪ 发布失败，说明这期间别的写者发布过，或者连接刚被隔离：摘掉这次刚做的登记，返回 0。
11. ⑫⑬ 发布成功后先排空两侧分片，让信用池的视图完整，再重新走一遍快路径。
12. ⑭ 仍然取不到就返回 0，登记和停车时间都保留，等下一次归还时被唤醒。
13. ⑮⑯ 取到信用后摘掉登记，再用比较交换把停车时间清零。
14. ⑰⑱ 清除失败，说明连接在中间被判死隔离：这次取到的字节退回，返回 0。
15. ⑲ 其余情况返回 `granted`，这一批放行。

一批被拒之后，`DataTxPlanExecutor::Execute` 按已提交的情况收尾。

| 情况 | 行为 |
| --- | --- |
| 计划的第一批就被拒 | 什么都没有提交。`WriteVOnce` 清掉可写标记，返回 `-1`，`errno` 置为 `EAGAIN` |
| 前面的批已经提交，后面的一批被拒 | 停止处理剩下的批，返回已提交的字节数，由上层按顺序重试剩余部分 |
| 已取到信用，但提交失败（发送环不足或者 post 失败） | `FcRefundTxCreditBytes` 退还这一批的字节，按前两种情况返回 |
| 快路径取到信用，但连接手里还持有停车时间 | 清除停车时间；之前停车留下的登记已经没有用，一并摘掉 |

以默认配置和 §4.2 的 bRPC 负载为例，一批是 1,113,568 字节。

| 场景 | 结果 |
| --- | --- |
| 一条连接在途 6 批，再写一批 | 累计 7,794,976 字节，不超过 8 MiB，放行 |
| 一条连接在途 7 批，再写一批 | 累计 8,908,544 字节，超过 8 MiB，份额预判不放行，这条连接停车 |
| 两条连接各在途 7 批，第三条连接写一批 | 信用池已用 15,589,952 字节，剩 1,187,264 字节，第三条连接的 1,113,568 字节放行 |
| 接着第四条连接写一批 | 信用池只剩 73,696 字节，第四条连接以 1,113,568 字节的需求停车。之后任意一条连接的 ACK 回来一批，余量 1,187,264 字节不小于这个需求，第四条连接被唤醒 |

参考 [FcAcquireTxCreditBytes](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.cpp#L67)、[快路径 AcquireGatedCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.cpp#L37)、[慢路径 FcAcquireTxCreditBytesSlow](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.cpp#L87)、[TxCreditFitsShare](../../src/ubsocket/csrc/core/urma/fc/urma_fc_common.h#L69)、[TryReserveTxCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit.cpp#L30)、[提交失败退款](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_plan_executor.cpp#L100)、[EAGAIN 与短写](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_ops.cpp#L144)。

### 4.4 归还与唤醒

```mermaid
sequenceDiagram
    participant P as 收端（receiver）<br/>协议 ACK
    participant S as 发端（sender）<br/>CQE poller 线程<br/>UrmaSocket
    participant C as 发端（sender）<br/>UrmaFcTxCredit
    participant L as 发端（sender）<br/>UrmaFcTxCreditLimiter
    participant W as 发端（sender）<br/>等待的写线程
    P->>S: ① POST_WRITE<br/>进入 HandlePostWrite
    S->>S: ② 校验槽位<br/>累加 block_ref 长度
    S->>C: ③ ReturnAckedTxCredit<br/>(releasedBytes, true)
    C->>C: ④ 用在途账认领<br/>DecreaseTxInflight
    C->>L: ⑤ ReleaseCreditEx<br/>(releasedBytes)
    L->>L: ⑥ 归还行累加<br/>达到阈值才回池
    L->>L: ⑦ ReleaseCredit<br/>信用池扣减
    L->>L: ⑧ 没有等待者<br/>或者余量不足则结束
    L->>L: ⑨ 持锁按队序<br/>匹配等待登记
    L->>S: ⑩ TxNotifyHook<br/>核对 (fd, sockGeneration)
    S->>S: ⑪ NotifyWritable<br/>置可写位并写 eventfd
    S-->>W: ⑫ epoll 报告可写
    W->>W: ⑬ 重新进入 writev
```

**步骤**

1. ① 收端拉完一批数据后发 `POST_WRITE`，本端 CQE poller 线程进入 `UrmaSocket::HandlePostWrite`。
2. ② 校验槽位，累加这一批 `block_ref` 的长度，得到要归还的字节数。
3. ③④ `ReturnAckedTxCredit` 先从连接在途账里认领这些字节，认领到多少，之后归还多少。
4. ⑤⑥ 认领到的字节经归还分片累加到本线程的行里，达到折返阈值才回池；分片关闭时直接回池。
5. ⑦⑧ 信用池扣减之后先做早退判断：没有连接在等待，或者扣减后没有余量，这一轮就结束。
6. ⑨ 余量不小于最小停车需求的下界时，持 `mutex_` 按队序匹配等待登记，记下要通知的连接。
7. ⑩⑪ 出锁后逐个通知。`UrmaFcEventAdapter::TxNotifyHook` 核对 `(fd, sockGeneration)`，调用 `UrmaSocket::NotifyWritable`，后者置可写位并写 eventfd。
8. ⑫⑬ epoll 报告可写，等待中的写线程重新进入 `writev`，再次经过准入。

归还信用有四个入口，区别在于从哪里归还、走不走归还分片。

| 入口 | 时机 | 认领与路径 |
| --- | --- | --- |
| `UrmaFcTxCredit::ReturnAckedTxCredit` | ACK 到达；连接拆除时 `ReleasePendingTxMsgs` 汇总仍在途的批 | 先用在途账认领。ACK 路径经归还分片回池，拆除路径直接回池 |
| `FcRefundTxCreditBytes` | 一批取到信用之后提交失败 | 认领之后直接回池 |
| `UrmaFcTxCredit::ReleaseInFlightTxCredit` | 发送侧错误完成，`TryBreakConnection` | 把在途账一次取空，直接回池；重复调用时取到 0 |
| `UrmaFcTxCredit::IsolateTxCredit` | ACK 超时判死 | 先打隔离标记、摘登记，再把在途账一次取空回池（§4.8） |

`ReleaseCredit` 在信用池扣减之后依次做三步早退判断，全部通过才进入唤醒匹配。没有连接在等待（`waiting_` 为 0）时结束；扣减之后信用池没有余量时结束；余量小于 `min_want_` 时，连最小停车需求的下界都满足不了，`gateSkipCount` 加一后结束。最后一步让信用池饱和时的多数 ACK 不用拿锁。拿到 `mutex_` 之后重新读一次信用池的已用字节数，因为扣减之后、拿到锁之前，余量可能又被取走。

唤醒匹配由 `TakeMatchingWaitersLocked` 完成，规则如下。

| 规则 | 行为 |
| --- | --- |
| 队头优先 | 从队头起逐个检查排队中的登记，需求放得下就唤醒，并从可用量里扣掉它的需求。第一个放不下的登记处结束本轮，排在它后面的登记这一轮都不唤醒 |
| 已唤醒的登记跳过 | 已经唤醒、写者还没有应答的登记不重复唤醒 |
| 被单连接上限挡住的登记跳过 | 在途账加上需求超过单连接上限的登记，信用池里有多少字节都放行不了。跳过它，不扣可用量，继续检查后面的登记。它自己的 ACK 释放份额之后，由那一轮归还唤醒 |
| 超大批 | 需求超过信用池总额的登记，只在池子为空、并且这一轮还没有唤醒别人时被唤醒，唤醒后独占整个信用池 |
| 唤醒不预留字节 | 被唤醒的登记只是标成已唤醒，字节不预留。写者重新准入时，这些字节可能已经被别的写者取走（§4.5） |
| 通知在锁外 | 匹配在 `mutex_` 内完成，只记下要通知的 `(fd, sockGeneration)`；通知在出锁后进行，出锁后不再访问登记 |
| 通知失败不重试 | 通知钩子返回失败，说明连接已经关闭或者 fd 已经被复用。登记保持已唤醒的状态，`wakeDroppedCount` 加一 |

`min_want_` 只降不升：有超大批停过车之后，它被记为 0 且不再抬高，此后每次归还都会进入持锁匹配，直到限流器重新初始化或者停用。目标部署里没有超过信用池总额的单批，这个边界可以接受。

参考 [HandlePostWrite](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L1069)、[ReleaseHeadBlockRefs](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L839)、[ReturnTxCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit.cpp#L91)、[ReleaseCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L176)、[TakeMatchingWaitersLocked](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L505)、[TxNotifyHook](../../src/ubsocket/csrc/core/urma/fc/urma_fc_event_adapter.cpp#L140)。

### 4.5 等待登记与公平性

每个 socket 内嵌一份等待登记 `UrmaTxCreditWaiter`，一条连接同一时刻至多一份登记。登记的全部字段只在限流器的 `mutex_` 内修改。

| 登记状态 | 进入条件 | 后续行为 |
| --- | --- | --- |
| 未登记 | 初始；被摘除之后 | 下一次停车排到队尾，取新的 `parkTime` |
| 排队等待 | `ParkSocket` 登记之后 | 每次归还按队序参与匹配；仍在排队时再次停车，只刷新需求，队位和 `parkTime` 不变 |
| 已唤醒，写者未应答 | 匹配成功，通知已经发出 | 后续的归还跳过它。写者取到信用时摘除；写者再次停车时按手里的 `parkTime` 回到原队位 |
| 已摘除 | 放行、关闭、隔离、限流器停用 | `parkEpoch` 清零，节点留在 socket 里 |

`ParkSocket` 按登记当前的状态分三种情形处理。

| 情形 | 判定 | 处理 |
| --- | --- | --- |
| 新登记 | 还没有登记；或者已被唤醒，但写者手里的 `parkTime` 与这份登记不符 | 摘掉旧登记，取当前时间作为 `parkTime`，排到队尾 |
| 抢输归位 | 已被唤醒，写者手里的 `parkTime` 与这份登记相符 | 原地改回排队等待，队位和 `parkTime` 不变，`wakeLostRaceCount` 加一 |
| 原地刷新 | 仍在排队时再次停车 | 刷新停车需求，换一个新的 `parkEpoch`，队位不变，`repeatParkCount` 加一 |

每次停车都发出一个新的 `parkEpoch`，写者凭它摘除自己的登记：`UnparkSocketIfEpoch` 发现编号已经变了就什么都不做，过期的摘除不会摘掉新的登记。

公平性由下面几条性质保证。

1. 先到先得。新登记排到队尾，唤醒从队头开始，一条连接等待的时间越长，位置越靠前。
2. 队位保持。被唤醒的写者去取信用时，字节可能已经被别的写者取走。它带着手里的 `parkTime` 再次停车，登记回到原来的位置，不会被后来者超过。写者用比较交换把 `parkTime` 发布到连接上，同一连接上其他写者发布的值不会被覆盖。
3. 队头阻塞。队头的登记放不下时，后面的登记这一轮也不唤醒。超大批排在队头时要等信用池排空，其间后面的小需求也在等待。
4. 唤醒不预留字节。没有停过车的写者不经过等待队列，直接准入，可以在被唤醒的写者到达之前取走刚归还的字节。被唤醒的写者靠性质 2 保住队位。
5. 一条连接一份登记。bRPC 下每条连接同一时刻只有一个写者；实现按可能有多个写者处理，所以有 `parkEpoch` 和比较交换这两层保护。

参考 [ParkSocket](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L403)、[UnparkSocketIfEpoch](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L472)、[UrmaTxCreditWaiter](../../src/ubsocket/csrc/core/urma/fc/urma_fc_common.h#L84)。

### 4.6 分片

信用池的已用字节数是一个全局计数。分片开启时，写线程和 CQE 线程先在各自线程私有的行里加减，达到条件才访问信用池，多数操作因此落在互不干扰的缓存行上。两侧分片的行由同一个模板 `FcByteShardRegistry` 管理：线程第一次使用时分到一行，行号只增不减，也不复用；行数用完之后，多出来的线程直接走信用池。

```mermaid
flowchart LR
    subgraph SGW["写线程"]
        WA["acquireShards_<br/>本线程的借出行"]
    end
    subgraph SGP["进程级"]
        POOL["used_bytes_<br/>信用池"]
        CONN["inflightCredit<br/>连接在途账"]
    end
    subgraph SGC["CQE 线程"]
        RA["releaseShards_<br/>本线程的归还行"]
    end
    POOL -->|① 借出| WA
    WA -->|② 扣减| CONN
    WA -->|③ 折返或排空| POOL
    CONN -->|④ 归还| RA
    RA -->|⑤ 折返或排空| POOL
```

**步骤**

1. ① 写线程的借出行余额不够、并且没有连接在等待时，向信用池一次借出至少一个借出块。
2. ② 本线程之后的准入从借出行里扣减，扣下的字节记到连接在途账上，不访问信用池。
3. ③ 行里余额不够、需要直接向信用池取的时候，先把本行剩余的余额折回信用池。
4. ④ ACK 归还时，CQE 线程把字节累加到自己的归还行，不访问信用池。
5. ⑤ 归还行的余额达到折返阈值时整行回池，并做一次唤醒匹配。

| 分片 | 行数 | 访问信用池的时机 |
| --- | --- | --- |
| 借出分片（`acquireShards_`） | 64 | 行里余额够时不访问。余额不够、没有连接在等待：一次借出 `acquireShardChunkBytes_` 与本批需求的较大者。余额不够、有连接在等待，或者借出失败：把本行余额折返信用池，排空全部归还行，再直接向信用池取 |
| 归还分片（`releaseShards_`） | 32 | 每次归还只在行里累加。余额达到折返阈值时整行取出回池 |

两侧分片的余额在回池之前，信用池看不到这些字节，所以需要排空。排空有两个时机。

- 写线程停车之后、复查之前，`ShardReclaimAll` 排空借出行和归还行。这是被拒的写者能看到完整信用池的时刻。
- POLLER 模式下接收侧流控同时开启时，poller 每次等待最多 200 毫秒。等待超时触发的 `PollerWaitTimeoutTick` 发现限流器里有连接在等待，就调用 `ShardReclaimAll`，把低于阈值的归还余额收回信用池。

只开发送侧流控时 poller 没有这个超时回调：等待上限在启动时确定，那时还没有连接在等待。这种部署里，低于阈值的归还余额靠写线程的复查和之后的 ACK 回池。每次 ACK 处理完都会通知 socket 可写，等待中的写线程被唤醒后重新进入慢路径，停车之后的复查随之排空两侧分片。

`UBS_FC_TX_CREDIT_SHARD_CHUNK` 置 0 时分片全部关闭：借出分片不参与，归还折返阈值同时置 0，归还直接回池，不访问任何一行。关闭态没有分片的任何内存和原子操作，可以作为性能对比的基线。

参考 [AcquireCredit 的分片路径](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L116)、[ReleaseCreditEx](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L289)、[ShardReclaimAll](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L270)、[FcByteShardRegistry](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_shard.h#L41)、[分片开关的联动](../../src/ubsocket/csrc/core/urma/fc/urma_fc_event_adapter.cpp#L79)、[PollerWaitTimeoutTick](../../src/ubsocket/csrc/core/urma/fc/urma_fc_event_adapter.cpp#L181)。

### 4.7 被拒的写者与可写提示

一批数据被信用拒绝时，如果它前面的批都没有提交，`UrmaTxOps::WriteVOnce` 清掉这条连接的可写标记，返回 `-1` 并把 `errno` 置为 `EAGAIN`。bRPC 的写线程收到 `EAGAIN` 后会自行重试，间隔不超过 50 毫秒；匹配的唤醒通常先到（§4.4），写线程被提前唤醒。

可写提示 `UrmaTxOps::Writable` 在发送缓冲不足或者提交失败之后被调用：`ClearWritableIfBlocked` 先清掉可写标记，再问一次 `Writable`，结果为真才重新置位。它要同时满足三个条件才返回真。

1. 信用池有余量，并且这条连接的份额还能再取，由 `FcTxCreditWritable` 判断。
2. 发送缓冲提供者报告可写，或者发送环里有空闲的块。
3. socket 的发送缓冲存在。

被信用拒绝的路径不经过 `Writable` 重新补可写标记。可写提示是近似值，它可能把“可写”报给一条仍然会被拒的连接，水平触发的 epoll 会因此反复被唤醒。

唤醒沿下面的链路到达写线程：`TxNotifyHook` 核对 `(fd, sockGeneration)` 之后调用 `UrmaSocket::NotifyWritable`；后者置 EPOLLOUT 的可达位并写 eventfd。应用还没有关注 EPOLLOUT 时，这次通知记在 `writable_ready_` 里，等应用开始关注时补发。

参考 [EAGAIN 分支](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_ops.cpp#L149)、[Writable](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_ops.cpp#L178)、[FcTxCreditWritable](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.cpp#L150)、[ClearWritableIfBlocked](../../src/ubsocket/csrc/core/urma/tx_rx/urma_data_tx_ops.h#L172)、[NotifyWritable](../../src/ubsocket/csrc/core/ubsocket_socket.h#L398)、[DoNotifyWritable](../../src/ubsocket/csrc/core/urma/urma_socket.h#L606)。

### 4.8 连接不再确认时

对端不再回 ACK 有五种情形。本端看到的现象各不相同，发端流控的处理如下。

| 情形 | 本端看到什么 | 发端流控的处理 |
| --- | --- | --- |
| 对端进程崩溃或者链路断开，本端收到错误完成 | `UrmaBackend::HandleErrorCqe` 收到发送侧的失败完成 | 数据请求（`CTRL_DATA_REQUEST`）类型的失败完成先调用 `ReleaseInFlightTxCredit` 归还在途信用。随后按完成状态调用 `TryBreakConnection`，连接置为 `SOCK_STAT_BROKEN`，再归还一次补齐剩余 |
| 发送完成带回错误状态，例如重试超时、远端中止 | 同上，按状态决定是否换路径 | 同上 |
| ACK 来得太晚，超过 `UBS_TX_ACK_TIMEOUT_MS` | `PeriodicManager::Scan` 判定 ACK 无进展超时 | 连接置为 `SOCK_STAT_BROKEN` 之后调用 `IsolateTxCredit`：打隔离标记、摘掉等待登记、归还在途信用 |
| 判死之后 ACK 才到 | 连接已经是 `SOCK_STAT_BROKEN` | ACK 按原有的完成路径释放发送资源。归还信用时在途账已经被取空，认领到 0，信用池不会多还 |
| 对端有序关闭 | 收到 `CLOSE`，之后本端关闭连接 | 对端关闭之前已经读完并确认了在途的数据。本地关闭时 `UnInitialize` 摘掉登记，并由 `ReleasePendingTxMsgs` 归还仍在途的批 |

错误完成里取不到 fd 时（`user_ctx` 为 0），`HandleErrorCqe` 只记录一条告警，不断链也不归还。这类连接由 ACK 超时判死兜底。

```mermaid
sequenceDiagram
    participant M as 发端（sender）<br/>PeriodicManager
    participant S as 发端（sender）<br/>UrmaSocket
    participant C as 发端（sender）<br/>UrmaFcTxCredit
    participant L as 发端（sender）<br/>UrmaFcTxCreditLimiter
    participant W as 发端（sender）<br/>写线程
    M->>S: ① TryMarkTxAckBroken()
    M->>C: ② IsolateTxCredit()
    C->>C: ③ 写入隔离标记<br/>kTxCreditIsolated
    C->>L: ④ UnparkSocket(waiter)
    C->>C: ⑤ 取走在途账
    C->>L: ⑥ ReleaseCredit<br/>(在途字节)
    L->>L: ⑦ 按队序<br/>唤醒其他连接
    W->>S: ⑧ 下一次 writev
    S-->>W: ⑨ EPIPE
```

**步骤**

1. ① `PeriodicManager` 确认 ACK 无进展超时，把连接置为 `SOCK_STAT_BROKEN`。
2. ② 判死之后调用 `IsolateTxCredit`，下面的三步依次进行。
3. ③ 先打隔离标记：`heldParkTime` 写成 `kTxCreditIsolated`。在途账为空时也打，因为写者可能已经通过 `WriteVOnce` 的 `EPIPE` 检查、还没有进入信用闸门；有了标记，它的预占 `TryReserveTxCredit` 会被拒绝。
4. ④ 再摘掉这条连接的等待登记。后面的归还会触发唤醒，先摘登记，这次唤醒就不会落到这条连接上。
5. ⑤⑥ 最后把在途账一次取空，直接还给信用池。
6. ⑦ 归还时信用池里有了余量，其他连接的等待登记按队序被唤醒。
7. ⑧⑨ 这条连接之后的写入在 `WriteVOnce` 得到 `EPIPE`。

参考 [HandleErrorCqe](../../src/ubsocket/csrc/core/urma/urma_backend.cpp#L1081)、[失败完成的归还](../../src/ubsocket/csrc/core/urma/urma_backend.cpp#L1187)、[TryBreakConnection](../../src/ubsocket/csrc/core/urma/urma_backend.cpp#L1018)、[PeriodicManager::Scan](../../src/ubsocket/csrc/core/urma/urma_periodic_manager.cpp#L121)、[IsolateTxCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit.cpp#L77)。

### 4.9 关闭与卸载

- 本地关闭：`OnLocalClose` 和 `UnInitialize` 都先调用 `UnregisterWaiter` 摘掉这条连接的登记，两次调用是幂等的。节点内嵌在 socket 里，必须在 socket 的内存被回收之前离开等待队列。
- 连接拆除：`UnInitialize` 接着调用 `ReleasePendingTxMsgs`，遍历发送环里仍在途的槽位，把 `PRE_WRITE` 槽位的 `block_ref` 长度汇总后归还。共享连接缓冲的连接由提供者在关闭回调里按同样的规则归还。
- 进程卸载：`UrmaFcEventAdapter::UnInit` 调用 `Deactivate`。它先关闭限流器的闸，之后的归还和摘登记在入口直接返回；再把两侧分片的余额折回信用池；最后清空等待队列。通知钩子保持安装，不再被调用。

参考 [OnLocalClose](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L350)、[UnInitialize](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L271)、[ReleasePendingTxMsgs](../../src/ubsocket/csrc/core/urma/urma_socket.cpp#L903)、[Deactivate](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.cpp#L59)。

## 5. 接口与数据结构设计

### 5.1 `UrmaFcTxCreditLimiter` 数据结构

进程级的限流器，一个进程一份。

```cpp
class UrmaFcTxCreditLimiter
    : public FcLimiter
    , public LeakySingleton<UrmaFcTxCreditLimiter> {
public:
    using NotifyFn = std::function<int(int fd, uint64_t sockGeneration)>;
    static UrmaFcTxCreditLimiter &Instance() noexcept;
    void Init(bool enabled, uint64_t limitBytes, NotifyFn notify);
    uint64_t AcquireCredit(uint64_t wantBytes) noexcept;
    uint64_t ReleaseCredit(uint64_t bytes) noexcept;
    bool CanAcquire(uint64_t wantBytes = 1) const noexcept;
    uint64_t ParkSocket(UrmaTxCreditWaiter &waiter, int fd, uint64_t sockGeneration, uint64_t wantBytes,
                        uint64_t heldParkTime = 0, uint64_t *parkTimeOut = nullptr,
                        const std::atomic<int32_t> *inflightCredit = nullptr, uint64_t perConnBytes = 0) noexcept;
    void UnparkSocketIfEpoch(UrmaTxCreditWaiter &waiter, uint64_t epoch) noexcept;
    void UnparkSocket(UrmaTxCreditWaiter &waiter) noexcept;
    void ReleaseCreditEx(uint64_t bytes) noexcept;
    void ShardReclaimAll() noexcept;
    void Deactivate() noexcept;
    /* ……分片设置、统计开关、计数读取接口省略…… */

private:
    static constexpr uint32_t kMaxAcquireShards = 64;
    static constexpr uint32_t kMaxReleaseShards = 32;
    FcByteShardRegistry<kMaxAcquireShards, FcShardKind::ACQUIRE> acquireShards_;
    FcByteShardRegistry<kMaxReleaseShards, FcShardKind::RELEASE> releaseShards_;
    uint64_t limit_bytes_{0};
    alignas(64) std::atomic<uint64_t> used_bytes_{0};
    alignas(64) std::atomic<uint32_t> waiting_{0};
    NotifyFn notify_{};
    alignas(64) mutable std::mutex mutex_;
    UrmaTxCreditWaiter *head_{nullptr};
    UrmaTxCreditWaiter *tail_{nullptr};
    uint32_t queued_{0};
    uint64_t next_park_epoch_{0};
    std::atomic<uint64_t> min_want_{UINT64_MAX};
    UrmaFcTxCreditStats stats_;
    bool statEnabled_{false};
    uint64_t acquireShardChunkBytes_{0};
    uint64_t releaseFoldThresholdBytes_{0};
};
```

| 字段 | 更新规则 |
| --- | --- |
| `limit_bytes_` | 信用池总额。`Init` 写入一次，之后只读 |
| `used_bytes_` | 信用池的已用字节数，单独占一个缓存行。取走和归还都是 seq_cst 的比较交换，一批要么全部取到，要么不取 |
| `waiting_` | 排队中的登记数，单独占一个缓存行。每次队列变化之后用 seq_cst 发布，归还侧读它决定要不要匹配 |
| `mutex_` | 保护等待队列和登记的全部字段。通知在锁外进行，出锁之后不再访问登记 |
| `head_`、`tail_`、`queued_` | 严格先到先得的双向链表和排队计数。节点内嵌在 socket 里，挂链和摘链都是常数时间，不分配内存 |
| `next_park_epoch_` | 停车编号的计数器，只增不减，跳过 0 |
| `min_want_` | 最小停车需求的下界，只降不升。超大批停车时记为 0 |
| `acquireShards_` | 借出分片，64 行 |
| `releaseShards_` | 归还分片，32 行 |
| `stats_` | 全部计数器，见 §9.2 |
| `statEnabled_` | 统计开关，来自 `UBS_FC_STAT_ENABLE` |
| `acquireShardChunkBytes_` | 借出块大小，0 表示分片关闭 |
| `releaseFoldThresholdBytes_` | 归还折返阈值，0 表示归还直接回池 |
| `notify_` | 通知钩子，`Init` 时安装，之后不变 |
| `enabled_`、`active_` | 来自基类 `FcLimiter`。`enabled_` 在启动时写入，之后只读；`active_` 是运行期唯一的闸，`Deactivate` 第一个关闭它 |

### 5.2 `UrmaFcTxCredit` 与等待登记

`UrmaFcTxCredit` 内嵌在每个 `UrmaSocket` 里，每个 socket 通过 `FcTxCredit()` 取得它。

```cpp
struct UrmaTxCreditWaiter {
    uint64_t parkEpoch{0};
    uint64_t wantBytes{0};
    uint64_t parkTime{0};
    uint64_t sockGeneration{0};
    int32_t fd{-1};
    bool queued{false};
    const std::atomic<int32_t> *inflightCredit{nullptr};
    uint64_t perConnBytes{0};
    UrmaTxCreditWaiter *prev{nullptr};
    UrmaTxCreditWaiter *next{nullptr};
};

struct UrmaFcTxCredit {
    std::atomic<int32_t> inflightCredit{0};
    std::atomic<uint64_t> heldParkTime{0};
    UrmaTxCreditWaiter waiter;
    /* ……归还、预占、隔离等成员函数省略…… */
};
```

| `UrmaFcTxCredit` 字段 | 更新规则 |
| --- | --- |
| `inflightCredit` | 连接在途账。准入通过时加上取到的字节，归还时先从这里认领。错误路径和隔离用交换操作一次取空，重复调用取到 0 |
| `heldParkTime` | 写者手里持有的停车时间，0 表示没有。写者只通过比较交换修改它：发布自己的 `parkTime`，或者把它清零。判死时被写成 `kTxCreditIsolated`，之后不再清除 |
| `waiter` | 等待登记，只有限流器在 `mutex_` 内修改。socket 关闭或者销毁之前必须摘除 |

| `UrmaTxCreditWaiter` 字段 | 含义 |
| --- | --- |
| `parkEpoch` | 这次登记的编号，0 表示未登记 |
| `wantBytes` | 停车需求，也就是这一批的计费字节 |
| `parkTime` | 这份登记第一次停车的时间，纳秒 |
| `sockGeneration`、`fd` | 通知钩子用来找到并核对 socket；`fd` 不用于在队列里查找登记 |
| `queued` | 为真表示排队等待，为假表示已唤醒而写者尚未应答 |
| `inflightCredit` | 指向所在 socket 的在途账，匹配时读它判断单连接上限 |
| `perConnBytes` | 停车时的单连接上限 |
| `prev`、`next` | 队列链接，登记期间有效 |

参考 [UrmaFcTxCreditLimiter](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_limiter.h#L59)、[UrmaFcTxCredit](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit.h#L27)、[UrmaTxCreditWaiter](../../src/ubsocket/csrc/core/urma/fc/urma_fc_common.h#L84)、[TxCreditFitsShare](../../src/ubsocket/csrc/core/urma/fc/urma_fc_common.h#L69)。

### 5.3 内部接口

| 接口 | 行为 |
| --- | --- |
| `FcCalcTxCreditBytes` | 返回一批的计费字节，只有 `TxBatchType::LARGE` 非零。内联，每一批都经过 |
| `FcAcquireTxCreditBytes` | 准入入口，快路径加慢路径。返回取到的字节数，取不到返回 0 |
| `FcAcquireTxCreditBytesSlow` | 慢路径：停车、发布停车时间、排空分片、复查、摘登记。单独可见，用例可以直接驱动停车和发布失败两种情形 |
| `FcRefundTxCreditBytes` | 提交失败时退还这一批 |
| `FcTxCreditWritable` | 可写提示：信用池有余量，并且这条连接的份额还能再取 |
| `UrmaFcTxCredit::FitsTxCredit` | 份额预判，只读 |
| `UrmaFcTxCredit::TryReserveTxCredit` | 预占连接份额。被隔离的连接一律拒绝 |
| `UrmaFcTxCredit::ReturnTxCredit` | 先认领再归还，同一个字节不会归还两次 |
| `UrmaFcTxCredit::ReturnAckedTxCredit` | ACK 路径的入口。流控关闭时直接返回 |
| `UrmaFcTxCredit::ReleaseInFlightTxCredit` | 错误路径：在途账一次取空并回池，重复调用没有副作用 |
| `UrmaFcTxCredit::IsolateTxCredit` | 判死：打隔离标记、摘登记、归还在途账 |
| `UrmaFcTxCredit::UnregisterWaiter` | 摘掉这条连接的登记。流控关闭时直接返回 |
| `UrmaFcTxCreditLimiter::ParkSocket` | 登记停车，返回新的 `parkEpoch`，出参 `parkTimeOut` 带回登记的停车时间 |
| `UrmaFcTxCreditLimiter::UnparkSocketIfEpoch` | 编号相符时摘除登记，并结算这次停车的时长 |
| `UrmaFcTxCreditLimiter::UnparkSocket` | 不论编号和状态摘除登记，用于关闭路径和已经没有用的登记 |
| `UrmaFcTxCreditLimiter::ReleaseCreditEx` | ACK 侧的归还：经归还分片，达到阈值才回池 |
| `UrmaFcTxCreditLimiter::ShardReclaimAll` | 排空借出行和归还行，回池并唤醒 |
| `UrmaFcEventAdapter::TxNotifyHook` | 通知钩子：核对 `(fd, sockGeneration)` 之后调用 `NotifyWritable` |

### 5.4 锁顺序与内存序

- 限流器只用一把锁 `mutex_`，只保护等待队列和登记。信用池和在途账不用锁，靠比较交换。匹配在锁内完成，通知在出锁之后进行。出锁之后不再访问登记，因为节点所在的 socket 此时可能已经被回收。
- 信用池的 `used_bytes_` 和等待数 `waiting_` 的读写都是 seq_cst，这是写者和归还者之间的一对约定。写者先发布“有连接在等待”，再排空分片并复查信用池；归还者先扣减信用池，再看有没有连接在等待。两件事至少有一件被对方看到：归还者看到等待者就去匹配，或者写者的复查看到刚归还的字节。少了这一对 seq_cst，可能出现写者已经停车、归还者却认为没有人在等，写者一直等不到唤醒。
- `min_want_` 用 relaxed 访问，在 `waiting_` 之前发布。归还者可能读到偏大的旧值而跳过这一次唤醒，唤醒被推迟到下一次归还，或者由写者停车后的复查补上，不会丢失。
- `inflightCredit` 的比较交换是 relaxed 的。记账的正确性来自“先认领再归还”的顺序，不依赖它与其他变量的先后关系。份额预判读它也是 relaxed 的，只作为提示，预占时的比较交换才是依据。
- `heldParkTime` 的比较交换是 relaxed 的。它只用来比较值是否相同，判死写入的隔离标记和写者发布的停车时间不会互相覆盖。
- 分片行是线程私有的缓存行，用 relaxed 访问。整行取出（`Exchange`）的返回值是依据：并发的折返和排空同时发生时，谁取到余额谁归还，字节不会重复回池。

### 5.5 记账不变式

1. 连接在途账里的每个字节都是信用池扣过的字节。准入先取信用池，后记在途账；信用池没有给，就不记在途账。
2. 归还先认领。`ReturnTxCredit` 先用在途账认领，认领到多少归还多少。错误路径或者隔离已经取走在途账之后，迟到的 ACK 认领到 0。
3. 信用池的已用字节数等于各连接在途账之和，再加上两侧分片各行余额之和（§4.1）。
4. 计费只发生在准入。唤醒不预留字节，被唤醒的写者重新准入，所以不会有字节被计两次。
5. 一条连接同一时刻至多一份登记。登记的摘除只有四个出口：放行、关闭、隔离、限流器停用。
6. 隔离标记一旦打上就不再清除。连接此时已经是 `SOCK_STAT_BROKEN`，之后的写入只会得到 `EPIPE` 或者被准入拒绝。

### 5.6 扩展，未实现

- 超额预支余量。信用池总额之外再留一份公共的应急额度，平时不使用，只在信用池被同一条连接占满、并且这条连接一段时间没有任何 ACK 时，才允许其他连接申请。
- 按端口发送。当前按连接限制在途字节，同一个端口上的多条连接各自有一份上限；按端口合计的限制尚未实现。
- 归还折返阈值的配置项。目前是固定值 64 KiB，只在分片开启时生效。
- `TxBatchType::COMPOSE` 批的计费。目前只有 `TxBatchType::LARGE` 批计费。

## 6. 横切设计

### 6.1 幂等性与并发约束

| 场景 | 保证 |
| --- | --- |
| 迟到的 ACK 与错误归还并发 | 错误归还先把在途账取空，迟到的 ACK 认领到 0，信用池不会多还。顺序反过来时，ACK 只归还自己认领到的部分，错误归还取走剩余部分 |
| 两个线程同时归还同一批 | 认领用比较交换完成，每个字节只被一个线程认领 |
| 判死落在写者的入口检查之后 | 预占 `TryReserveTxCredit` 拒绝已隔离的连接，写者把刚取到的信用池字节原样退回 |
| 写者取到信用之后、发布停车时间之前被判死 | 比较交换失败。写者只归还自己这一次取到的字节，隔离已经取走的在途账不受影响 |
| 被唤醒的写者没有取到刚归还的字节 | 带着手里的 `parkTime` 再次停车，登记回到原来的队位，不排到队尾 |
| 唤醒通知时连接已经关闭，或者 fd 已经被复用 | 不重试。登记保持已唤醒的状态，被后续的归还跳过，直到写者再次停车或者连接关闭 |
| fd 被复用 | 通知钩子核对 `(fd, sockGeneration)`；摘登记时核对 `parkEpoch`，过期的摘除不会摘掉新的登记 |
| 连接销毁时仍有登记 | `OnLocalClose` 和 `UnInitialize` 都先摘登记。限流器出锁之后不再访问登记 |
| 折返与排空同时发生 | 整行取出（`Exchange`）的返回值是依据，谁取到余额谁归还，字节不会重复回池 |
| 限流器停用与归还并发 | `Deactivate` 先关闭闸，之后的归还在入口直接返回。停用时把两侧分片的余额折回信用池 |

### 6.2 超时、重试及故障恢复

| 场景 | 行为 |
| --- | --- |
| 一批取到信用之后提交失败 | `FcRefundTxCreditBytes` 退还这一批。前面的批已经提交时按短写返回字节数，由上层重试剩余部分 |
| 对端不发 ACK，本端收到错误完成 | `HandleErrorCqe` 归还在途信用，`TryBreakConnection` 把连接置为 `SOCK_STAT_BROKEN`，之后的写入返回 `EPIPE` |
| 错误完成里取不到 fd | 不归还也不断链，只记录一条告警。这类连接由 ACK 超时判死兜底 |
| ACK 无进展超过 `UBS_TX_ACK_TIMEOUT_MS` | `PeriodicManager::Scan` 判死并调用 `IsolateTxCredit`。一次超时只判死一次 |
| 写者通过 `EPIPE` 检查之后连接被判死 | 预占被拒绝，写者把刚取到的字节退回信用池，得到 0 |
| 错误完成的状态不在断链名单里 | 连接保持不断。发送侧数据请求的在途信用已经归还，之后的 ACK 认领到 0，不会重复归还 |
| 唤醒没有到达写者 | 通知失败不重试。bRPC 写线程收到 `EAGAIN` 后自行重试，间隔不超过 50 毫秒，重试时重新停车并复查信用池 |
| 分片余额低于阈值，之后没有新的 ACK | 写线程停车后的复查排空两侧分片。POLLER 模式下接收侧流控同时开启时，poller 的超时回调也会排空 |
| 超大批排在队头 | 等信用池排空才放行，其间后面的登记都不唤醒。停过一次超大批之后，归还侧按最小停车需求早退的优化不再生效 |
| `UBS_FC_TX_CREDIT_BYTES` 为 0 | 限流器不启用。准入直接放行，归还和摘登记在入口直接返回，数据面没有发端流控的操作 |

### 6.3 资源预估

| 资源 | 消耗 |
| --- | --- |
| 内存（每连接） | `UrmaFcTxCredit` 88 字节，其中等待登记 `UrmaTxCreditWaiter` 72 字节。登记内嵌在 socket 里，停车不分配堆内存 |
| 内存（每进程） | 借出行 64 行、归还行 32 行，每行按 64 字节对齐，合计 6 KiB；统计结构 128 字节 |
| 内存（每线程） | 两个线程本地的行号，共 8 字节 |
| 准入热路径 | 分片关闭时，访问一次信用池的比较交换和一次在途账的比较交换。分片开启且借出行余额够时，不访问信用池 |
| 归成热路径 | 分片关闭时，访问一次信用池的比较交换，再读一次等待数，没有连接在等待就返回。分片开启时只在归还行上累加，达到阈值才访问信用池 |
| 唤醒 | 有连接在等待并且余量不小于最小停车需求时，持 `mutex_` 从队头遍历到第一个放不下的登记。通知在锁外 |
| 线程 | 不新增线程。ACK 无进展的判定复用 `PeriodicManager` |

## 7. 部署

| 文件或模块 | 职责 |
| --- | --- |
| `core/urma/fc/urma_fc_tx_credit_limiter.h/.cpp` | 进程级信用池、等待队列、唤醒匹配和分片策略 |
| `core/urma/fc/urma_fc_tx_credit.h/.cpp` | 连接的在途账、停车时间、等待登记，归还与隔离 |
| `core/urma/fc/urma_fc_tx_credit_admission.h/.cpp` | 写路径的准入规则和可写提示 |
| `core/urma/fc/urma_fc_tx_credit_shard.h`、`urma_fc_tx_credit_stats.h` | 分片登记模板与计数器 |
| `core/urma/fc/urma_fc_common.h`、`urma_fc_event_adapter.h/.cpp` | 公共定义、限流器初始化、通知钩子、poller 超时回调 |
| `core/urma/tx_rx/urma_data_tx_plan_executor.cpp`、`urma_data_tx_ops.h/.cpp` | 计费接入、退款、`EAGAIN` 与可写提示 |
| `core/urma/urma_socket.h/.cpp`、`urma_backend.cpp`、`urma_periodic_manager.cpp` | ACK 归还、关闭时摘登记、错误完成归还、判死隔离 |
| `core/urma/urma_setting.h/.cpp` | 三个字节数配置的解析与范围校验 |
| `profiling/ubsocket_prof.h`、`profiling/statistics/stat_format.cpp` | 性能打点与 KPI 导出 |

随 UBSocket 进程部署，没有额外的依赖。发端流控只在本端生效，对端不需要任何配置。

## 8. 使用指南

### 8.1 配置

```bash
export UBS_FLOW_CONTROL=tx_fc
export UBS_FC_TX_CREDIT_BYTES=16777216
export UBS_FC_TX_CREDIT_PER_CONN_BYTES=8388608
export UBS_FC_TX_CREDIT_SHARD_CHUNK=524288
export UBS_FC_STAT_ENABLE=0
```

上面是默认值的写法。做分片的性能对比时把 `UBS_FC_TX_CREDIT_SHARD_CHUNK` 设为 0，排障时把 `UBS_FC_STAT_ENABLE` 设为 1。

| 环境变量 | 取值范围 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `UBS_FLOW_CONTROL` | `none`、`rx_fc`、`tx_fc`、`tx_rx_fc` | `tx_fc` | `tx_fc` 和 `tx_rx_fc` 启用发端流控 |
| `UBS_FC_TX_CREDIT_BYTES` | 0 到 1073741824，单位字节 | 16777216 | 信用池总额，0 表示不限制 |
| `UBS_FC_TX_CREDIT_PER_CONN_BYTES` | 0 到 1073741824，单位字节 | 8388608 | 单连接上限，0 表示不限制单连接 |
| `UBS_FC_TX_CREDIT_SHARD_CHUNK` | 0 到 1073741824，单位字节 | 524288 | 借出块大小，0 表示关闭分片 |
| `UBS_FC_STAT_ENABLE` | 0 或者 1 | 0 | 为 1 时维护并导出流控的 KPI |

三个字节数配置都按整数字节解析，取值超出范围或者无法解析时按默认值生效。它们在进程启动时读取一次，之后不再变化。

默认值的来历如下。

- 单连接上限 8 MiB。上限决定一条连接上可以有多少批数据不等确认同时下发，按“一批的字节数 × 期望同时在途的批数”来定。按 §4.2 的 bRPC 负载，一批是 1,113,568 字节，8 MiB 允许 7 批同时在途（7,794,976 字节）。上限小于一条消息时，这条消息后面的批要等它自己前面各批的 ACK 才能续发：10 MB 的消息分 10 批，第 8 批起就要等待。
- 信用池总额 16 MiB。取单连接上限的两倍，一条连接占满自己的上限之后，信用池里还有同样多的一份留给其他连接。需要更多连接同时满速发送时，按“单连接上限 × 连接数”调大。
- 借出块 512 KiB。为 4 KB 到 100 KB 的混合负载而定，一次借出够 5 到 128 次准入使用。一批大于借出块时，按这一批的实际大小借出。
- 归还折返阈值 64 KiB。固定值，与一个内存块的大小相当，目前没有独立的配置项。

### 8.2 定标示例

| 负载 | 建议 |
| --- | --- |
| bRPC 大消息，一条消息 10 MB | 默认值可以直接使用，一条消息的第 8 批起需要等它自己的 ACK。希望一条消息不等确认连续下发时，把单连接上限调到不小于一条消息的大小，例如 12582912（12 MiB） |
| 多条连接同时满速发送 | 信用池总额不小于“单连接上限 × 需要同时满速发送的连接数” |
| 分片的性能对比 | 基线臂设置 `UBS_FC_TX_CREDIT_SHARD_CHUNK=0`，对比臂使用默认值 524288 |

参考 [配置解析](../../src/ubsocket/csrc/core/urma/urma_setting.cpp#L417)、[取值范围](../../src/ubsocket/csrc/core/urma/urma_setting.cpp#L271)、[限流器初始化](../../src/ubsocket/csrc/core/urma/fc/urma_fc_event_adapter.cpp#L76)。

## 9. 可观测性

### 9.1 结构化日志

| 日志 | 级别 | 时机 |
| --- | --- | --- |
| `tx credit flow control enabled, in-flight PRE_WRITE payload limit ... KB` | INFO | 启动时启用发端流控，输出一次 |
| `tx credit shard enabled, chunk ... bytes`，或者 `tx credit shard disabled (chunk=0)` | INFO | 启动时输出一次，标明分片是否开启 |
| `tx credit flow control skipped: UBS_FC_TX_CREDIT_BYTES=0 (unlimited)` | WARN | 流控模式要求启用发端流控，但信用池总额为 0 |
| `tx flow control trigger: fd=... want=... waiters=...` | INFO | 一个写者停车时。同一处日志 10 分钟最多输出一条 |
| `tx credit held: peer stopped acking` | INFO | 已隔离的连接再次写入被拒时。同一处日志 1 分钟最多输出一条 |
| `URMA data ACK timed out (...)` | WARN | ACK 超时判死时由 ACK 超时检测输出，判死之后随即隔离并归还信用 |

### 9.2 指标

`UBS_FC_STAT_ENABLE=1` 时，周期性统计输出的 `flowControl` 段带下面这些字段。开关关闭时它们全部为 0。

| 字段 | 含义 |
| --- | --- |
| `ubsStatFcTxParkedWaiters` | 当前排队等待的登记数 |
| `ubsStatFcTxOldestWaitNs` | 队头的登记已经等待了多久，单位纳秒 |
| `ubsStatFcTxDenyCount` | 信用池拒绝取信用的次数 |
| `ubsStatFcTxParkCount` | 停车的次数 |
| `ubsStatFcTxRepeatParkCount` | 仍在排队时再次停车的次数 |
| `ubsStatFcTxWakeCount` | 通知成功的唤醒次数 |
| `ubsStatFcTxWakeLostRaceCount` | 被唤醒之后没有取到字节、回到原队位的次数 |
| `ubsStatFcTxWakeDroppedCount` | 通知失败的唤醒次数 |
| `ubsStatFcTxGateSkipCount` | 余量小于最小停车需求、没有进入匹配的归还次数 |
| `ubsStatFcTxMatchMissCount` | 进入了匹配、但没有唤醒任何连接的归还次数 |
| `ubsStatFcTxMaxParkDurationNs`、`ubsStatFcTxTotalParkDurationNs` | 停车时长的最大值与累计值，单位纳秒。只统计由唤醒或者写者自己摘登记而结束的停车 |
| `ubsStatFcTxOversizeGrantCount` | 超大批在空的信用池里整批放行的次数 |
| `ubsStatFcTxBorrowCount` | 写线程向信用池借出的次数 |
| `ubsStatFcTxFoldBackCount` | 借出行余额折回信用池的次数 |
| `ubsStatFcTxReclaimCount` | `ShardReclaimAll` 排空借出行的次数 |
| `ubsStatFcTxReleaseFoldCount` | 归还行整行回池的次数 |

### 9.3 性能打点

| 打点 | 含义 |
| --- | --- |
| `URMA_TX_FC_CHARGE` | 一次准入的总耗时 |
| `URMA_TX_FC_CHARGE_INFLIGHT` | 其中预占连接份额的耗时 |
| `URMA_TX_FC_DENY` | 被拒路径的耗时，包括停车、排空分片和重试 |
| `URMA_TX_FC_ACK` | ACK 归还信用的总耗时 |
| `URMA_TX_FC_ACK_INFLIGHT` | 其中用在途账认领的耗时 |

参考 [触发日志](../../src/ubsocket/csrc/core/urma/fc/urma_fc_tx_credit_admission.cpp#L110)、[启用日志](../../src/ubsocket/csrc/core/urma/fc/urma_fc_event_adapter.cpp#L91)、[KPI 导出](../../src/ubsocket/csrc/profiling/statistics/stat_format.cpp#L250)、[性能打点](../../src/ubsocket/csrc/profiling/ubsocket_prof.h#L106)。

## 10. 升级、兼容与验证

### 10.1 兼容性及回滚

| 场景 | 行为 |
| --- | --- |
| 两端的版本不同 | 发端流控是纯本端机制，不改协议消息，两端可以各自升级 |
| 与接收侧流控的关系 | `tx_fc` 只启用发端流控，`tx_rx_fc` 同时启用接收侧的信用池 |
| poller 忙等（busy polling） | 不影响发端流控。发端流控由写线程驱动，经 socket 的可写事件唤醒 |
| 关闭 | 启动进程前设置 `UBS_FC_TX_CREDIT_BYTES=0`，或者 `UBS_FLOW_CONTROL=none`。也可以直接回退库版本 |

### 10.2 测试与验收

| 层级 | 验收场景 |
| --- | --- |
| 计费口径 | 只有大消息批计费；只含小包的发送计划不取信用；`COMPOSE` 批的 ACK 不归还信用 |
| 单连接上限 | 一条连接到达上限之后，其余连接仍能取到信用；份额已满的连接不访问信用池；超过上限的单批只在连接在途为空时放行 |
| 停车与唤醒 | 首批被拒时返回 `EAGAIN` 并清除可写标记；ACK 归还后按到达顺序唤醒；被单连接上限挡住的队头不占用唤醒；通知失败不重试；抢输的登记回到原队位 |
| 归还出口 | 提交失败时退款；连接拆除时归还在途的批；错误完成归还在途信用，重复调用不重复归还；ACK 超时判死之后归还并隔离；已隔离的连接被拒并且不登记；发布停车时间失败时只归还这一次取到的字节 |
| 等待登记的寿命 | 连接在排队、已唤醒、通知进行中三个时刻被销毁，队列里不留登记；登记按 socket 区分，不按 fd 区分；过期的摘除不摘掉新的登记 |
| 超大批 | 只在信用池为空时整批放行；超大批的登记只在信用池为空并且没有唤醒别人时被唤醒；超大批排在队头时挡住后面的登记 |
| 分片 | 借出块摊薄对信用池的访问；归还行低于阈值时累积、达到阈值时回池；折返阈值为 0 时归还直接回池；停用时折回分片的余额 |
| 可写提示 | 发送缓冲可写而信用池不足时报告不可写；发送缓冲可写而连接份额已满时报告不可写 |
| 统计 | 开关关闭时导出的字段全部为 0；打开时记录重复停车和停车时长 |
| 并发 | 多个线程同时停车、归还、关闭连接之后，队列里不留登记，计数归零 |

这些场景分布在三个用例程序里：`urma_fc_tx_credit_test` 覆盖连接份额与归还（21 条），`urma_fc_tx_credit_limiter_test` 覆盖信用池、等待队列与分片（50 条），`urma_data_tx_test` 走真实的写路径（59 条，其中发端流控 23 条）。连接销毁、错误完成和判死另由 `urma_socket_test`、`urma_backend_test`、`urma_periodic_manager_test` 覆盖。

性能对比以 `UBS_FC_TX_CREDIT_SHARD_CHUNK=0` 为基线臂，对比臂使用默认值，其余配置相同。

### 10.3 实现规模

| 模块 | 行数（含注释） |
| --- | --- |
| `urma_fc_tx_credit_limiter.h/.cpp` | 913 |
| `urma_fc_tx_credit.h/.cpp` | 261 |
| `urma_fc_tx_credit_admission.h/.cpp` | 224 |
| `urma_fc_tx_credit_shard.h` | 145 |
| `urma_fc_tx_credit_stats.h` | 76 |
| 用例 `urma_fc_tx_credit_test.cpp` | 458 |
| 用例 `urma_fc_tx_credit_limiter_test.cpp` | 1287 |

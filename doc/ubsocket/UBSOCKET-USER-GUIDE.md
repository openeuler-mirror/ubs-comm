# UBSocket使用手册

## 1 概述

### 1.1 简介

UBSocket通信加速库，支持拦截TCP应用中的POSIX Socket API，将TCP通信转换为UB高性能通信，从而实现通信加速。使用UBSocket，传统TCP应用或TCP通信库可以少修改甚至不修改源码，快速使能UB通信。UBSocket的通信加速能力已经在[bRPC](https://brpc.apache.org/zh/docs/overview/)上验证，并获得性能提升，未来将继续拓展更多场景。

### 1.2 工作原理

UBSocket通信加速库，支持拦截TCP应用中的POSIX Socket API，将TCP通信转换为UB高性能通信，从而实现通信加速。

### 1.3 代码模型

| 目录               | 代码说明                         |
| ------------------ | -------------------------------- |
| ubsocket           | ubsocket代码主目录。             |
| ubsocket/3rdparty  | ubsocket依赖的三方库目录。       |
| ubsocket/brpc      | ubsocket与bRPC适配相关代码目录。 |
| ubsocket/cli       | ubsocket运维相关代码目录。       |
| ubsocket/example   | ubsocket编程样例目录。           |
| ubsocket/unit_test | ubsocket单元测试目录。           |


## 2 配套说明

### 2.1 软件版本配套说明

| 软件名称       | 软件版本                                      |
| :------------- | -------------------------------------------- |
| OS             | 含UB OS Component的OS（OpenEuler-24.03-sp3） |
| GCC            | 14.3.1/13.2.0                                |
| libboundscheck | 1.1.16                                       |
| boringssl      | c00d7ca810e3780bd0c8ee4eea28f4f2ea4bcdc      |

### 2.2 硬件版本配套说明

| 硬件名称 | 硬件规格                           |
| -------- | ---------------------------------- |
| 服务器   | TaiShan 950 SuperPod（鲲鹏超节点） |
| 处理器   | 鲲鹏950                            |


## 3 API和环境变量说明

### 3.1 API说明

UBSocket通过`LD_PRELOAD=libubsocket.so`，以「未版本化符号别名」的方式透明劫持下列 22 个 POSIX Socket / epoll 接口。对外接口签名与原生 glibc 完全一致，业务无需修改源码，使能 URMA 时即可获得透明通信加速。

被劫持的接口按功能分为三类。下表给出每个接口对 flag / 参数的支持情况：**未在「支持」列列出的 flag 一律不支持**（透传内核、静默忽略或返回 `-1/EINVAL`，具体见「不支持」列）。

#### 3.1.1 Socket 生命周期与管理

| 接口 | 支持的 flag / 参数 | 不支持的 flag（行为） |
|------|------|------|
| `socket` | `domain=AF_SMC` 触发 URMA 数据面（内部改写为 `AF_INET`）；`type`/`protocol` 原样透传内核，含 `SOCK_STREAM`、`SOCK_NONBLOCK`、`SOCK_CLOEXEC` | 其它 `domain` 透传 libc 建原生 TCP socket，不进数据面 |
| `connect` | 无 flag；非阻塞 fd + `full_async` 模式走异步建链；透传 `EINPROGRESS`/`EALREADY`/`EISCONN` | — |
| `listen` | `backlog` 透传内核；URMA socket 自动开启 `TCP_UB_SOCKET_HANDSHAKE`（失败回退普通 TCP） | — |
| `accept` | 无 flag | — |
| `accept4` | `SOCK_NONBLOCK`（补 `O_NONBLOCK`）、`SOCK_CLOEXEC`（补 `FD_CLOEXEC`） | 其它 flag 静默忽略（不校验、不报错） |
| `close` | 无 flag | — |
| `shutdown` | `SHUT_RD` / `SHUT_WR` / `SHUT_RDWR` | 其它 `how` 返回 -1 |
| `getsockopt` | `SOL_SOCKET`+`SO_LINGER`、`SOL_SOCKET`+`SO_ERROR`（URMA 影子回读）；`SOL_UB`+`UBS_OPT_PROTOCOL` 查询当前协议（`TCP`/`URMA`/`SHM`） | `level < SOL_UB` 的其它选项透传内核 |
| `setsockopt` | `IPPROTO_TCP`+`TCP_NODELAY`/`TCP_KEEPIDLE`/`TCP_KEEPINTVL`/`TCP_KEEPCNT`（dup3 后影子应答 0）；`SOL_SOCKET`+`SO_LINGER`（URMA 影子） | 其它选项透传内核（dup3 后内核回 `ENOTSOCK`） |
| `getsockname` | URMA 从建链快照返回；未 dup3 时回退内核 | 非托管 fd 默认 `EBADF`（`UBS_DIRECT_IO_ENABLE=1` 才透传 libc） |
| `getpeername` | 同上 | 同上 |

#### 3.1.2 数据面收发

| 接口 | 支持的 flag | 不支持的 flag（行为） |
|------|------|------|
| `readv` | 无 flag | — |
| `writev` | 无 flag | — |
| `send` | `MSG_DONTWAIT`、`MSG_NOSIGNAL` | 其它 flag（`MSG_OOB`/`MSG_MORE`/`MSG_EOR` 等）→ -1/`EINVAL` |
| `recv` | `MSG_DONTWAIT`、`MSG_WAITALL`、`MSG_NOSIGNAL` | 其它 flag（`MSG_PEEK`/`MSG_OOB`/`MSG_TRUNC` 等）→ -1/`EINVAL` |
| `sendmsg` | 仅用 `msg->msg_iov`/`msg_iovlen`（等价 `writev`）；`MSG_NOSIGNAL` 语义天然满足（URMA 不产生 `SIGPIPE`） | `flags`、`msg_name`、`msg_control`、`msg_flags` 全部忽略（`MSG_DONTWAIT` 不生效） |
| `recvmsg` | 仅用 `msg->msg_iov`/`msg_iovlen`（等价 `readv`） | `flags`、`msg_name` 忽略；URMA 无辅助数据，读后 `msg_controllen`/`msg_flags` 清 0；`MSG_PEEK` 等不生效 |

#### 3.1.3 事件通知

| 接口 | 支持的 flag / 参数 | 不支持的 flag（行为） |
|------|------|------|
| `epoll_create` | `size` 被内核忽略（Linux ≥ 2.6.8） | — |
| `epoll_create1` | `EPOLL_CLOEXEC` | 其它 flag → -1/`EINVAL` |
| `epoll_ctl` | `op`=`EPOLL_CTL_ADD`/`MOD`/`DEL`；`event.events` 关注位 `EPOLLIN`/`EPOLLOUT`/`EPOLLRDHUP`/`EPOLLHUP`，触发模式 `EPOLLET`/`EPOLLONESHOT` | 未知 `op` → -1/`EINVAL`；`fd==epfd` → -1/`EINVAL`；`EPOLLPRI`/`EPOLLWAKEUP` 未特殊处理 |
| `epoll_wait` | `maxevents ≥ 1`；`events=nullptr` 模拟内核语义（无就绪返回 0，有就绪返回 -1/`EFAULT`） | `maxevents ≤ 0` → -1/`EINVAL` |
| `epoll_pwait` | `sigmask` 非空时经 `pthread_sigmask` 临时替换信号屏蔽字 | — |

完整签名如下：

```c
/* Socket 生命周期与管理 */
int socket(int domain, int type, int protocol);
int connect(int fd, const struct sockaddr *address, socklen_t address_len);
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *address, socklen_t *address_len);
int accept4(int fd, struct sockaddr *address, socklen_t *address_len, int flags);
int close(int fd);
int shutdown(int fd, int how);
int getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen);
int setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen);
int getsockname(int fd, struct sockaddr *name, socklen_t *namelen);
int getpeername(int fd, struct sockaddr *name, socklen_t *namelen);

/* 数据面收发 */
ssize_t readv(int fd, const struct iovec *iov, int iovcnt);
ssize_t writev(int fd, const struct iovec *iov, int iovcnt);
ssize_t send(int fd, const void *buf, size_t len, int flags);
ssize_t recv(int fd, void *buf, size_t len, int flags);
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags);
ssize_t recvmsg(int fd, struct msghdr *msg, int flags);

/* 事件通知 */
int epoll_create(int size);
int epoll_create1(int flags);
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);
int epoll_pwait(int epfd, struct epoll_event *events, int maxevents, int timeout, const sigset_t *sigmask);
```

> 说明：
>
> - 以上 22 个被劫持接口均采用「原生语义透传」守卫：当 `UBS_ALLOWED_PROTOCOL` 未使能 URMA（默认纯 TCP 透传）、库尚未初始化、或 fd 不在 UBSocket 托管范围（普通原生 fd）时，一律透传 libc，保证纯 TCP 原生 socket 语义不变，不误报 `EBADF`。
> - 以下 POSIX 接口当前仅以内部 `ubsocket_*` 封装实现、**未加符号别名，不会被 `LD_PRELOAD` 劫持**（应用调用时仍走 glibc，不进入 UBSocket 数据面）：`bind` / `read` / `write` / `sendto` / `recvfrom` / `sendfile` / `sendfile64` / `fcntl` / `fcntl64` / `ioctl`。

### 3.2 环境变量说明

在启动`UBSocket`时，支持通过环境变量进行配置，各环境变量的含义如下。

标注“开发调试项”的环境变量仅供开发、调试阶段定位问题或调优使用，默认值为现网推荐值，非必要不建议在现网修改。

| 名称                                   | 含义                                              | 取值范围                                                                                                                                                                    | 默认值               | 必填                                |
|:-------------------------------------|:------------------------------------------------|:------------------------------------------------------------------------------------------------------------------------------------------------------------------------|:------------------| ----------------------------------- |
| UBS_ALLOWED_PROTOCOL                 | 零侵入数据面协议开关：`tcp`=纯 TCP 透传，`ub_rm_rtp`/`ub_rc_rtp`=启用 URMA 数据面；多个取值可用竖线并列、大小写不敏感；未设置时默认纯 TCP 透传（零开销），仅当解析出 `ub_rm_rtp`/`ub_rc_rtp` 时才启用 URMA | tcp\|ub_rm_rtp\|ub_rc_rtp                                                                                                                             | tcp                | 否                                  |
| UBS_BUF_INIT_SIZE_MB                 | URMA IO buffer 池初始化大小（MB）；不限 QPS 场景需适当调大 | [1, 65535]                                                                                                                                                             | 64                | 否                                  |
| UBS_BUF_DIRECT_INIT_SIZE_MB          | URMA 缓冲 buffer 初始化大小（MB）；默认值由共享 buf 开关 `UBS_CONN_SHARED_BUF_ENABLE` 决定                     | [1, 65535]；共享 Jetty 且 `UBS_CONN_SHARED_BUF_ENABLE=1` 时可能被改写                                                                                                 | 64                | 否                                  |
| UBS_BUF_POOL_SPACE_SIZE              | URMA buffer 池总空间（GB）；不限 QPS 场景需适当调大     | [2, 32]                                                                                                                                                                | 3                 | 否                                  |
| UBS_BUF_SHRINK_ENABLE                | 是否启用 URMA buffer 池收缩。开发调试项。                           | 0 关闭，1 开启                                                                                                                                                           | 1                 | 否                                  |
| UBS_CONN_SHARED_BUF_ENABLE       | 是否跨连接共享 connects 收发缓冲                        | 0 关闭，1 开启；与共享 Jetty 同时开启时可能改写 `UBS_BUF_DIRECT_INIT_SIZE_MB`，此时 direct 池关闭异步扩容（见下方说明）                                                                                              | 1                 | 否                                  |
| UBS_STAT_EXPORT_ENABLE | 是否开启后台周期 stat 采集和落盘 | true, false | false | 否 |
| UBS_STAT_INTERVAL                  | 后台每轮 stat 采集和落盘完成后的等待时间（秒）                                 | [1, 300]                                                                                                                                                                | 120               | 否                                  |
| UBS_STAT_FILE_PATH             | stat JSON 和 TXT 共用的落盘目录，路径长度为 1～512 字节                    | [1, 512]                                                                                                                                                                | /tmp/ubsocket/log | 否                                  |
| UBS_PROF_ENABLE | 是否打开 profiling 打点功能 | true, false | false | 否 |
| UBS_PROF_MODE | profiling 打点模式：fast=高性能 7 字段；ext=含百分位统计 11 字段 | fast, ext | fast | 否 |
| UBS_PROF_DUMP_INTERVAL_MIN | profiling 打点数据 dump 周期（分钟） | [1, 5] | 1 | 否 |
| UBS_PROF_DUMP_FILE_PATH | profiling 打点数据输出路径，长度 1～512 字节 | [1, 512] | /tmp/ubsocket/profiling | 否 |
| UBS_CONNECTS_MODE | 建链模式（server/client 共用一档）：sync=两侧同步建链；half_async=server 半异步线程池（client 不支持半异步，回退同步）；full_async=server 全异步 reactor + client 全异步 connect | sync\|half_async\|full_async | full_async | 否 |
| UBS_CONNECTS_POLL_THREAD_NUM | 统一建链线程数，半异步线程池与全异步建链分发器共用 | [1, 4294967295] | 1 | 否 |
| UBS_TX_PLAN_MODE | 发送计划（tx plan builder）选择策略：threshold=阈值分批（小包内联、大包走 PRE_WRITE）；merge=按 mini block 合并后走大IO；compose=单条消息混合内联小IO与 PageBuffer 大IO；auto=按 iov 尺寸分布自动选择。固定值模式下不再按分布调整。开发调试项。 | threshold\|merge\|compose\|auto | auto | 否 |
| UBS_WRITE_LARGE_THRESHOLD | 在一次writev发送时，不是将所有的大包iov一起发送，而是分批发送。该值控制每批的大包数量。 | [0, 1024] | 64 | 否 |
| UBS_WRITE_SMALL_THRESHOLD | 在一次writev发送时，最多合并到同一批（INLINE 小包）的小 IO iov 个数；再加入一个就会超过该值，则当前 iov 起新的一批。开发调试项。 | [1, 32] | 16 | 否 |
| UBS_COMPOSE_MAX_SEND_BUF_UNITS | Compose 单条 PRE_WRITE_COMPOSE 消息占用 send_buf 的上限（1 unit = 128B），超出则拆成多条消息。开发调试项。 | [1, 511] | 8 | 否 |
| UBS_COMPOSE_MAX_LARGE_64K_UNITS | Compose 单条消息携带的大IO数据量上限，单位 64KB（如 16 表示 1MB），超出则拆成多条消息。开发调试项。 | [4, 64] | 16 | 否 |
| UBS_RX_MAX_IN_FLIGHT | 接收端在途(已到达接收端但未被接收端 readv处理)的数据包窗口大小，超过该窗口的在途数据包会被直接丢弃。在数据量和并发量比较大的场景，该值需要适当调大。 | [1, 32767] | 1024 | 否 |
| UBS_FLOW_CONTROL | 流控模式。rx_fc 为接收侧大消息流控：进程内所有连接在途的 RDMA READ WR 共享同一信用池，避免高并发大消息瞬间打爆发送端内存与完成队列；多 poller 线程（多 device/context）下信用跨线程归还时会定向唤醒对应 poller，无需额外配置。none 为关闭。tx_fc 为发送侧流控（默认开启；`UBS_FC_TX_CREDIT_BYTES` 默认 8MiB 即生效，置 0 关闭），适用于只做数据源的进程，接收侧信用池保持关闭。tx_rx_fc 为收发双向流控：同时开启 rx_fc 与发送侧流控。busy_poll 模式下 poller 不阻塞等待、无法被唤醒，rx_fc 会自动关闭并打印告警；发送侧流控由写线程驱动、经 socket 的 EPOLLOUT 唤醒，不受 busy_poll 影响。开发调试项。 | none\|rx_fc\|tx_fc\|tx_rx_fc | tx_fc | 否 |
| UBS_FC_RX_CREDIT_READ_WRS | 接收侧大消息流控的进程级信用额度（WR 条数维度），即所有连接同时在途的 RDMA READ WR 总数上限。超过上限的 READ 链会暂存并按批提交，由 CQE 归还信用后继续；授予量低于进程级最小批（额度/16，且不超过字节窗口能容纳的 WR 数）时视为碎片，信用归还并继续等待更大的批。平均包长小于 8KB 时由本维度先限流（字节窗口折算出的条数超过发送队列深度），大于 8KB 时由 `UBS_FC_RX_CREDIT_BYTES` 先限流。开发调试项。 | [64, 8192] | 2048 | 否 |
| UBS_FC_RX_CREDIT_BYTES | 接收侧大消息流控的内存维度额度，即所有连接同时在途的 RDMA READ SGE 字节总数上限，与 `UBS_FC_RX_CREDIT_READ_WRS` 共同约束同一信用池：WR 条数守护发送队列/完成队列占用，字节数守护接收侧 block 工作集，两者任一先到即限流。超过上限的 READ 链会暂存并按批提交，由 CQE 归还信用后继续；被唤醒的等待者会先消费为其预留的信用，避免被其他线程抢走后立即重新挂起。仅在 `UBS_FLOW_CONTROL=rx_fc` 或 `tx_rx_fc` 时生效。开发调试项。 | [1048576, 1073741824]（1MiB~1GiB） | 8388608（8MiB） | 否 |
| UBS_FC_TX_CREDIT_BYTES | 发送侧大消息流控的进程级信用额度（字节），即本进程所有连接同时在途（已下发但未收到回执）的大消息 PRE_WRITE / PRE_WRITE_COMPOSE 描述符所承诺的对端 RDMA READ payload 字节总数上限，是与接收侧 `UBS_FC_RX_CREDIT_BYTES` 对应的发送侧额度。准入按批全或无：单批字节需求放不下时整批拒绝并挂起，由 socket 的 EPOLLOUT 唤醒后重试；若单条消息大于整个窗口且池为空，则整条放行（超窗透传），此后恢复按上限限制。仅在 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 时生效，0 表示不限制（关闭）；默认 8MiB（8388608）。开发调试项。 | [0, 1073741824]（0~1GiB） | 8388608 | 否 |
| UBS_FC_TX_CREDIT_SHARD_CHUNK | 借出式分片 chunk（字节）。>0 时写线程向池整段借出该额度到线程本地原子账户，批准入走账户扣减（零全局 CAS 竞争），仅在 `UBS_FC_TX_CREDIT_BYTES`>0 且 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 时生效；0 表示禁用分片（准入走全局池）。默认 512KB（524288），适配 4KB~100KB 混合负载。开发调试项。 | [0, 1073741824]（0~1GiB） | 524288 | 否 |
| UBS_FC_TX_CREDIT_IDLE_TIMEOUT_MS | 发送侧信用空闲回收超时（毫秒）。当 `AcquireCredit` 拒绝（进程级字节池被在途 charge 钉死）且某 socket 的在途字节已超过此超时未收到任何 ACK 时，扫描线程会原子清零该 socket 的在途账本并将对应字节归还进程池，使健康连接恢复发送。per-socket ledger 保证后续迟到 ACK 不会重复归还。正常路径零开销，仅在 deny 路径触发。适用于对端 SIGKILL 等静默死亡场景（无 error CQE、ACK 永不到达）的停摆自愈。0 表示禁用。仅在 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 且 `UBS_FC_TX_CREDIT_BYTES`>0 时生效。 | [0, 60000]（0~60s） | 20 | 否 |
| UBS_FC_STAT_ENABLE | 是否开启流控 slot-park KPI 计数（周期 stat dump 中的 flowControl 块）。关闭时 park/resume/wake 记账不执行，数据面零开销。 | 0, 1 | 0 | 否 |
| UBS_INLINE_DATA_THRESHOLD | 大小包派发预算（字节，含 24B 消息头）：单笔 writev 总量 ≤ (值−24) 走 inline（WRITE_IN_BAND），否则走大包路径。仅本端策略，无需两端一致。`UBS_CONN_SHARED_BUF_ENABLE=1` 时不得超过 `UBS_CONN_SHARED_BUF_PAGE_SIZE`（超限启动期 page size）。 | [256, 8192] | 6144 | 否 |
| UBS_JFS_ERR_TIMEOUT | JFS 发送超时时间，创建 JFS 时作为 `jfs_cfg.err_timeout` 传入。开发调试项。 | [0, 31] | 9 | 否 |
| UBS_TX_MERGE_MAX_IOVCNT | merge 模式下 writev 的 iov 个数下限：iov 个数小于该值则跳过 merge，回退 threshold 原始流程。开发调试项。 | [1, 65536] | 8 | 否 |
| UBS_CONN_SHARED_BUF_PAGE_COUNT | 每个 data jetty 的 conn-buf 页个数（send+recv 合计，收发共享同一页池）；每个 ctx 含 jetties_per_ctx 个 data jetty。开发调试项。 | [1, 32768] | 16384 | 否 |
| UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT | conn-buf 池中用于接收（RX）的百分比，其余作为发送（SEND）配额。开发调试项。 | [50, 95] | 75 | 否 |
| UBS_CONN_SHARED_BUF_PAGE_SIZE | shared conn-buf 收发页大小（字节），仅支持 1024/2048/4096。开发调试项。 | {1024, 2048, 4096} | 2048 | 否 |
| UBS_POLL_BATCH_SIZE | 聚合 poller 单轮 drain 时一次拉取的 CQE 数上限。开发调试项。 | [16, 256] | 32 | 否 |
| UBS_PORT_COOLDOWN_SEC | 故障 port 口冷却时间（秒）。开发调试项。 | [1, 300] | 60 | 否 |
| UBS_PRE_ALLOC_SYSTEM_FD_NUM | fd 表预扩容目标：`ubsocket_init` 一开始把进程 fd 表撑到能容纳该 fd 号，避免建链途中多线程扩容等待 RCU 宽限期；默认 100000 对应 131072 档；0=关闭。开发调试项。 | [0, 1048576] | 100000 | 否 |
| UBS_DEV_NAME | UB 设备名称。指定后按 `UBS_DEV_EID_INDEX` 精确选卡，为空自动选卡（默认 bonding 设备）。调试裸设备时先通过 `urma_admin show` 查询再填写。 | 非空设备名或空 | 空 | 否 |
| UBS_DEV_EID_INDEX | EID 序号选择，与 `UBS_DEV_NAME` 配套使用。 | [0, 256] | 0 | 否 |
| UBS_LINK_PRIORITY | link/jetty 优先级（SL），经 CreateJfsJfrJetty 传入 jetty 创建。-1 表示不设置，建链时换算为 UINT8_MAX 交由底层默认。brpc 场景下 gflag `ubsocket_link_priority` 默认值 4 覆盖。 | [-1, 15] | -1 | 否 |
| UBS_EPOLL_MODE | poller 线程模型：poller=独立 poller 线程；epoll=集成到 epoll。 | poller, epoll | poller | 否 |
| UBS_POLLER_COUNT | 每个 context 创建的 poller 数，仅 POLLER 模式生效。 | [1, 16] | 1 | 否 |
| UBS_POLLER_CQ_DEPTH | CQ 队列深度，上限受设备 `max_jfc_depth` 限制。 | [4096, 4294967295] | 16384 | 否 |
| UBS_CONNECTS_BUF_DEFAULT_KB | 收发缓冲环默认大小（KB），经握手报文上报。必须为 2 的幂，非 2 的幂向下取整（如 200→128）。brpc 场景下 gflag `ubsocket_connects_buf_default_kb` 默认值 128 覆盖。 | [4, 256] | 64 | 否 |
| UBS_DIRECT_IO_ENABLE | 非 ubsocket 托管的 fd（sock 表查不到）在 accept/listen/connect/readv/writev/send 等入口直接透传 libc，避免误报 EBADF（rpc_dump 等自建 fd 的工具场景）。 | false, true | false | 否 |
| UBS_JETTY_POOL_MODE | Jetty 工作模式：shared=共享 Jetty；dedicated=独占 Jetty。 | shared, dedicated | shared | 否 |
| UBS_JETTY_POOL_SHARED_TX_COUNT | 仅共享 Jetty 时生效，Jetty 池中用于发送的 Jetty 数量。 | [1, 1024] | 128 | 否 |
| UBS_JETTY_POOL_SHARED_RX_COUNT | 仅共享 Jetty 时生效，Jetty 池中用于接收的 Jetty 数量。 | [4, 64] | 4 | 否 |
| UBS_CTRL_CHANNEL_MODE | 仅共享 Jetty 时生效，控制消息通道模式：isolated=每个 ctx 预留一个发送 Jetty 专用于控制面 WRITE_IMM，与数据通道分离；shared=控制与数据消息共用通道。 | isolated, shared | isolated | 否 |




> 说明：
>
> - 环境变量仅在通过`LD_PRELOAD`方式使用`UBSocket`时生效；`bRPC`与`UBSocket`集成在一起的场景下，`bRPC`在启动时通过gflags重新设置了全部环境变量的值，故此时各配置的值以gflags的值为准。
> - `UBSocket`默认使用bonding设备，不需要用户配置设备信息。普通udma设备通常在调试时使用，需通过`urma_admin show`查看设备情况后，配置`UBS_DEV_NAME`与`UBS_DEV_EID_INDEX`。
> - 裸设备相关配置项的范围和限制：`UBS_DEV_NAME`须为本机已存在的udma裸设备名；`UBS_DEV_EID_INDEX`取值范围为[0, 256]，且不能超出该设备通过`urma_admin show`查询到的实际EID个数。
> - 裸设备（普通udma设备）的配置依赖于实际组网连线：`UBS_DEV_NAME`、`UBS_DEV_EID_INDEX`等配置项的取值并非任意，必须与本机和对端设备的实际物理连线情况一致。配置前需通过`urma_admin show`确认各设备的名称、EID及端口连接状态（端口须为`up`），并确保通信两端所配置的设备/EID之间物理链路可达；若配置的设备与实际连线不匹配，将导致建链失败或降级为TCP。组网连线调整后，相关配置需同步更新。
> - 不限 QPS 场景下，`UBS_BUF_INIT_SIZE_MB` 与 `UBS_BUF_POOL_SPACE_SIZE` 需按负载适当调大，避免内存池不足。
> - direct 池异步扩容由单双边与共享 buf 开关共同决定：`UBS_CONN_SHARED_BUF_ENABLE=1` 且 `UBS_JETTY_POOL_MODE=shared`（双边共享 conn-buf）时，arena 在启动时一次性划走 direct 池全部块，之后不再有 per-connection 的 direct 申请，因此 direct 池关闭异步（阈值触发）扩容，不会因为“块被申请光”而扩容；只有某次 direct 申请确实无法满足时才同步扩容。`UBS_CONN_SHARED_BUF_ENABLE=0` 或 `UBS_JETTY_POOL_MODE=dedicated`（单边独享 conn-buf）时，每条连接从 direct 池申请收发环，direct 池保持异步扩容。mini 池的异步扩容不受影响。

参考如下命令进行环境变量配置即可。

```shell
$ export [-fnp][变量名称]=[变量设置值]
```



## 4 构建和运行

UBSocket支持两种构建方式：

- 随bRPC一起通过bazel构建

  随bRPC一起直接编译出可执行文件，如echo\_c++\_client/echo\_c++\_server等。

- 单独通过cmake构建

  编译出libubsocket.so等动态库文件。

> 说明：
>
> ​    对于复杂应用，bazel可以高效的跟踪依赖变化情况及进行增量编译，在实际使用场景中更推荐使用bazel构建。

本章节仅介绍如何通过cmake的方式独立构建，如需使用bazel进行端到端编译，请参考[《brcp_ub编译指导》](https://atomgit.com/fanzhaonan/brpc/blob/develop/docs/cn/bazel_brpc.md)。

### 4.1 软件获取

-   UBSocket软件获取：

    UBSocket在openEuler开源社区获取源码：[UBSocket代码仓](https://atomgit.com/openeuler/ubs-comm/tree/master)

-   UBSocket配套软件获取：

    ```shell
    # 安装openssl
    $ yum install -y openssl
    
    # 安装libboundcheck
    $ yum install -y libboundcheck
    
    # 安装cmake
    $ yum install cmake
    # 通过cmake --version确认是否安装正确
    $ cmake --version
    ```

![](figures/zh-cn_image_0000002522588138.png)

### 4.2 版本号检查

-   **使用git clone方式下载源码：**

1. 在ubs-comm代码主目录下执行如下命令

```
$ git clone https://atomgit.com/openeuler/ubs-comm.git
$ cd ubs-comm && git branch
```

![](figures/zh-cn_image_0000002522430142.png)

2. 确认代码分支及commit-id是否正确。

-   **直接下载源码压缩包：**

1. 执行如下命令检查md5值（ubs-comm-master.zip为UBSocket源码压缩包）

```
$ md5sum ubs-comm-master.zip
```

2. 预期显示

```
$ 9c414246b70a3d61a6da314a2bd7c996 *ubs-comm-master.zip
```

3. 确认本地软件包md5值与网站下载到的一致

### 4.3 编程指导

环境变量UBSOCKET\_UB\_FORCE的取值，决定了上层业务如何使用UBSocket。

- UBSOCKET\_UB\_FORCE取值为true

  UBSocket会强制拦截应用中使用到的所有POSIX socket接口，因此业务应用直接对接socket接口编程或者对接基于socket的通信库编程即可。

- UBSOCKET\_UB\_FORCE取值为false

  UBSocket仅拦截特定类型的socket接口（AF_SMC类型），此时需要业务应用手动指定是否开启UB加速。

  ```c++
  #include <sys/socket.h>
  #include <netinet/in.h>
  
  // domain == AF_INET创建tcp类型的socket，不开启UB加速
  int sock = socket(AF_INET, SOCK_STREAM, 0);
  
  // domain == AF_SMC表示开启UB加速
  int sock = socket(AF_SMC, SOCK_STREAM, 0);
  ```

### 4.4 编译构建

`UBSocket`归属于在`UBS Comm`项目，使用了该项目的部分公共能力，进行源码编译前，请先下载[UBS Comm源码](https://atomgit.com/openeuler/ubs-comm)源码，并切换到目标分支或tag。

```shell
# 编译ubsocket
cd ubs-comm/src/ubsocket
mkdir build && cd build
cmake ..
make -j32
```

完成`UBSocket`的编译后，可以得到`build/csrc/libubsocket.so`目标编译产物。

> 说明：
>
> 默认情况下，ubsocket 会构建 `socket`, `accept`, `connect` 等 posix socket API 的覆盖，如果你的应用程序已使用 `ubsocket_socket`, `ubsocket_accept` 这些带有 `ubsocket_` 前缀的 API，那么可以使用 `-DUBSOCKET_ENABLE_INTERCEPT=OFF` 来关闭 `socket`, `accept` 和 `connect` 等 posix socket API 的生成以减少影响面。

### 4.5 用例执行

参考4.4节中cmake构建方式，以echo\_c++\_server和echo\_c++\_client为例，通过如下命令启动开启UB加速能力：

```shell
$ export LD_PRELOAD=libubsocket.so
$ ./echo_c++_srever  # 或者./echo_c++_client
```

启动完成以后，执行成功的截图如下所示。

![](figures/zh-cn_image_0000002553686889.png)



## 5 日志

### 5.1 日志目录

UBSocket提供了两种日志输出方式。

-   如果使用brpc编译，则会装载brpc的LOG_AT或LOG_AT1打印函数，函数会影响格式头部的实现效果。
-   如果不使用brpc编译，则会使用一个默认的打印函数，输出格式为参考brpc的所实现。

### 5.2 日志格式

-   UBSocket日志格式，装载brpc的LOG_AT时，如下：

```
日志等级 时间戳 线程ID 文件名:代码行号] [UBSOCKET 函数名] 日志信息
```
-   UBSocket日志格式，装载brpc的LOG_AT1时，如下：

```
日志等级 时间戳 进程ID 线程ID 文件名:代码行号] [UBSOCKET 函数名] 日志信息
```
-   UBSocket日志格式，不进行brpc编译或brpc侧未使用ubsocket_set_logger钩子时，如下：

```
日志等级 时间戳 进程ID:线程ID 文件名:代码行号] [UBSOCKET 函数名] 日志信息
```

>说明： 
>-   glog日志等级参数对应brpc侧参数【minloglevel】，取值为数字：0=INFO 1=WARNING 2=ERROR。输入>=3时认为大于所有等级，会进行日志关闭。输入<0视为异常。
>-   blog日志等级参数对应brpc侧参数【minloglevel】，取值为数字：0=INFO 1=NOTICE 2=WARNING 3=ERROR。输入>=4时认为大于所有等级，会进行日志关闭。输入<0视为异常。
>-   不用brpc，日志等级参数默认取INFO。如果使用brpc编译，可通过【ubsocket_set_log_level】钩子在brpc侧定义等级。传参可取值为数字：0=DEBUG 1=INFO 2=NOTICE 3=WARNING 4=ERROR。输入>=5时认为大于所有等级，会进行日志关闭。输入<0用回默认1=INFO等级。
>-   函数名：上报该日志的函数名
>-   代码行号：上报该日志的代码行号
>-   日志信息：该行记录对应的日志信息，包括异常信息说明等

## 6 运维指标采集

### 6.1 目的

本章节内容用于指导运维人员通过容器内部署日志采集组件agent，如Filebeat，采集UB socket软件定时输出的流量数据，确保数据可正常对接客户自有运维系统，实现流量数据的监控、分析与告警闭环

### 6.2 前置条件

在采集性能数据前，需要确保如下条件已经满足，避免数据采集异常

-   容器环境已正常部署，且容器可正常启动、运行
-   容器内已部署日志采集agnet，如filebeat等，日志采集组件可正常启动，且具备目标数据文件的读取权限
-   容器内已安装UB socket软件，且软件配置正常，可定时输出流量数据至指定文件

### 6.3 容器环境变量设置

容器内的 agent 可以读取 UBSocket 定期导出的流量指标。需要调整落盘间隔或目录时，可在启动业务进程前配置以下环境变量。

**表 6-1**  环境变量说明

<table><thead align="left"><tr id="row1717452618514"><th class="cellrowborder" valign="top" width="23.11768823117688%" id="mcps1.2.6.1.1"><p id="p93616105514"><a name="p93616105514"></a><a name="p93616105514"></a>环境变量名</p>
</th>
<th class="cellrowborder" valign="top" width="7.519248075192481%" id="mcps1.2.6.1.2"><p id="p1620544413615"><a name="p1620544413615"></a><a name="p1620544413615"></a>参数取值</p>
</th>
<th class="cellrowborder" valign="top" width="14.44855514448555%" id="mcps1.2.6.1.3"><p id="p73613107517"><a name="p73613107517"></a><a name="p73613107517"></a>默认值</p>
</th>
<th class="cellrowborder" valign="top" width="25.72742725727427%" id="mcps1.2.6.1.4"><p id="p03611810959"><a name="p03611810959"></a><a name="p03611810959"></a>说明</p>
</th>
<th class="cellrowborder" valign="top" width="29.187081291870815%" id="mcps1.2.6.1.5"><p id="p336120100518"><a name="p336120100518"></a><a name="p336120100518"></a>配置要求</p>
</th>
</tr>
</thead>
<tbody><tr id="row191745262519"><td class="cellrowborder" valign="top" width="23.11768823117688%" headers="mcps1.2.6.1.1 "><p id="p2036215101151"><a name="p2036215101151"></a><a name="p2036215101151"></a>UBS_STAT_INTERVAL</p>
</td>
<td class="cellrowborder" valign="top" width="7.519248075192481%" headers="mcps1.2.6.1.2 "><p id="p4205044664"><a name="p4205044664"></a><a name="p4205044664"></a>[1,300]</p>
</td>
<td class="cellrowborder" valign="top" width="14.44855514448555%" headers="mcps1.2.6.1.3 "><p id="p183620101355"><a name="p183620101355"></a><a name="p183620101355"></a>120s</p>
</td>
<td class="cellrowborder" valign="top" width="25.72742725727427%" headers="mcps1.2.6.1.4 "><p id="p1636216106512"><a name="p1636216106512"></a><a name="p1636216106512"></a>后台每轮 stat 采集和落盘完成后的等待时间</p>
</td>
<td class="cellrowborder" valign="top" width="29.187081291870815%" headers="mcps1.2.6.1.5 "><p id="p17362810455"><a name="p17362810455"></a><a name="p17362810455"></a>默认 120 秒，可根据监控需求调整</p>
</td>
</tr>
<tr id="row41751726458"><td class="cellrowborder" valign="top" width="23.11768823117688%" headers="mcps1.2.6.1.1 "><p id="p836211101557"><a name="p836211101557"></a><a name="p836211101557"></a>UBS_STAT_FILE_PATH</p>
</td>
<td class="cellrowborder" valign="top" width="7.519248075192481%" headers="mcps1.2.6.1.2 "><p id="p18205644861"><a name="p18205644861"></a><a name="p18205644861"></a>路径非空，长度不超过 512 字节</p>
</td>
<td class="cellrowborder" valign="top" width="14.44855514448555%" headers="mcps1.2.6.1.3 "><p id="p23625101553"><a name="p23625101553"></a><a name="p23625101553"></a>/tmp/ubsocket/log</p>
</td>
<td class="cellrowborder" valign="top" width="25.72742725727427%" headers="mcps1.2.6.1.4 "><p id="p036214101255"><a name="p036214101255"></a><a name="p036214101255"></a>UB socket流量指标文件的输出根路径</p>
</td>
<td class="cellrowborder" valign="top" width="29.187081291870815%" headers="mcps1.2.6.1.5 "><p id="p1136241012510"><a name="p1136241012510"></a><a name="p1136241012510"></a>业务进程需要读写权限，采集 agent 需要读取权限</p>
</td>
</tr>
</tbody>
</table>

使用 URMA 后端时，UBSocket 初始化后即可查询统计。后台落盘默认关闭，启动业务进程前设置 `UBS_STAT_EXPORT_ENABLE=true` 即可开启。

### 6.4 文件内容说明

开启后台落盘后，每轮采集分别追加 KPI JSON 和 TXT。

-   文件输出路径：默认路径为/tmp/ubsocket/log/，支持通过环境变量指定路径
-   同目录的业务进程共用 `ubsocket_kpi.json` 和 `ubsocket_stats.txt`，按内容中的 PID 区分记录。
-   新建活动文件的权限为 `0640`，实际权限受进程 umask 影响。
-   文件转储：活动文件超过 20 MiB 后自动归档并压缩，每类保留最新 3 份历史。归档命名和 TXT 快照参见 [stat 使用指导](UBSTAT-STAT-USER-GUIDE.ch.md)。
-   KPI 文件每轮追加一行 JSON。以下两行分别是完整记录。

    ```jsonl
    {"timeStamp":"2026-02-05 14:00:00","pid":"12345","trafficRecords":{"totalConnections":58,"activeConnections":32,"reTxCount":0,"sendPackets":1245,"receivePackets":987,"sendBytes":156892,"receiveBytes":102456,"errorPackets":0,"lostPackets":0}}
    {"timeStamp":"2026-02-05 14:00:10","pid":"12345","trafficRecords":{"totalConnections":61,"activeConnections":35,"reTxCount":0,"sendPackets":1321,"receivePackets":1053,"sendBytes":168945,"receiveBytes":110238,"errorPackets":0,"lostPackets":0}}
    ```

**表 6-2**  json格式字段说明

<table><thead align="left"><tr id="row61858237390"><th class="cellrowborder" valign="top" width="25%" id="mcps1.2.5.1.1"><p id="p4185223183913"><a name="p4185223183913"></a><a name="p4185223183913"></a>数据字段</p>
</th>
<th class="cellrowborder" valign="top" width="25%" id="mcps1.2.5.1.2"><p id="p7965354194420"><a name="p7965354194420"></a><a name="p7965354194420"></a>中文名称</p>
</th>
<th class="cellrowborder" valign="top" width="12.15%" id="mcps1.2.5.1.3"><p id="p15185123153914"><a name="p15185123153914"></a><a name="p15185123153914"></a>单位</p>
</th>
<th class="cellrowborder" valign="top" width="37.85%" id="mcps1.2.5.1.4"><p id="p1185112310391"><a name="p1185112310391"></a><a name="p1185112310391"></a>指标说明</p>
</th>
</tr>
</thead>
<tbody><tr id="row973393711314"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p1856831218147"><a name="p1856831218147"></a><a name="p1856831218147"></a>timeStamp</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p146151912146"><a name="p146151912146"></a><a name="p146151912146"></a>数据采集时间</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p392982461414"><a name="p392982461414"></a><a name="p392982461414"></a>时间戳（yyyy-MM-dd HH:mm:ss）</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p638616325147"><a name="p638616325147"></a><a name="p638616325147"></a>记录UB socket本次采集流量数据的具体时间，用于运维系统追溯数据时序、关联同期指标</p>
</td>
</tr>
<tr><td class="cellrowborder"><p>pid</p></td>
<td class="cellrowborder"><p>业务进程 PID</p></td>
<td class="cellrowborder"><p>—</p></td>
<td class="cellrowborder"><p>本条记录所属业务进程的 PID，以 JSON 字符串表示。</p></td>
</tr>
<tr id="row518512315399"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p1615765913141"><a name="p1615765913141"></a><a name="p1615765913141"></a>totalConnections</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p14185523143915"><a name="p14185523143915"></a><a name="p14185523143915"></a>UB socket总连接数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p191855238399"><a name="p191855238399"></a><a name="p191855238399"></a>个</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p218502373916"><a name="p218502373916"></a><a name="p218502373916"></a>UB 建链成功后已登记且尚未析构的连接对象数</p>
</td>
</tr>
<tr id="row91864232394"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p14157159171411"><a name="p14157159171411"></a><a name="p14157159171411"></a>activeConnections</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p1418611237393"><a name="p1418611237393"></a><a name="p1418611237393"></a>UB socket主动打开连接数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p11862236399"><a name="p11862236399"></a><a name="p11862236399"></a>个</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p191861523183919"><a name="p191861523183919"></a><a name="p191861523183919"></a>上述对象中由本端主动发起的连接数</p>
</td>
</tr>
<tr><td class="cellrowborder"><p>reTxCount</p></td>
<td class="cellrowborder"><p>重传计数</p></td>
<td class="cellrowborder"><p>次</p></td>
<td class="cellrowborder"><p>底层重传计数的缓存值。</p></td>
</tr>
<tr id="row181864237392"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p815775916144"><a name="p815775916144"></a><a name="p815775916144"></a>sendPackets</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p141861023183914"><a name="p141861023183914"></a><a name="p141861023183914"></a>UB socket发送包数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p1184515551977"><a name="p1184515551977"></a><a name="p1184515551977"></a>包</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p01865233399"><a name="p01865233399"></a><a name="p01865233399"></a>进程生命周期内累计成功提交的逻辑包数，包含已关闭连接的流量</p>
</td>
</tr>
<tr id="row974012507424"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p615765911146"><a name="p615765911146"></a><a name="p615765911146"></a>receivePackets</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p35021059194217"><a name="p35021059194217"></a><a name="p35021059194217"></a>UB socket接收包数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p16858195517710"><a name="p16858195517710"></a><a name="p16858195517710"></a>包</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p398214173477"><a name="p398214173477"></a><a name="p398214173477"></a>进程生命周期内累计首次接收就绪的逻辑包数，包含已关闭连接的流量</p>
</td>
</tr>
<tr id="row69135610427"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p1115725981412"><a name="p1115725981412"></a><a name="p1115725981412"></a>sendBytes</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p0910567423"><a name="p0910567423"></a><a name="p0910567423"></a>UB socket发送字节数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p1395569421"><a name="p1395569421"></a><a name="p1395569421"></a>字节</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p48143256479"><a name="p48143256479"></a><a name="p48143256479"></a>进程生命周期内累计成功提交的业务字节数，包含已关闭连接的流量</p>
</td>
</tr>
<tr id="row6375653104213"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p215785916148"><a name="p215785916148"></a><a name="p215785916148"></a>receiveBytes</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p18516162164415"><a name="p18516162164415"></a><a name="p18516162164415"></a>UB socket接收字节数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p212710451719"><a name="p212710451719"></a><a name="p212710451719"></a>字节</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p1581432534718"><a name="p1581432534718"></a><a name="p1581432534718"></a>进程生命周期内累计交付给应用的业务字节数，包含已关闭连接的流量</p>
</td>
</tr>
<tr id="row1423119440"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p615795918147"><a name="p615795918147"></a><a name="p615795918147"></a>errorPackets</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p108312418441"><a name="p108312418441"></a><a name="p108312418441"></a>UB socket传输错误包数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p283317399457"><a name="p283317399457"></a><a name="p283317399457"></a>包</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p20221184414"><a name="p20221184414"></a><a name="p20221184414"></a>固定为 0 的兼容占位，不表示已确认没有错误</p>
</td>
</tr>
<tr id="row1423119440"><td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.1 "><p id="p615795918147"><a name="p615795918147"></a><a name="p615795918147"></a>lostPackets</p>
</td>
<td class="cellrowborder" valign="top" width="25%" headers="mcps1.2.5.1.2 "><p id="p108312418441"><a name="p108312418441"></a><a name="p108312418441"></a>UB socket传输丢失包数</p>
</td>
<td class="cellrowborder" valign="top" width="12.15%" headers="mcps1.2.5.1.3 "><p id="p283317399457"><a name="p283317399457"></a><a name="p283317399457"></a>包</p>
</td>
<td class="cellrowborder" valign="top" width="37.85%" headers="mcps1.2.5.1.4 "><p id="p20221184414"><a name="p20221184414"></a><a name="p20221184414"></a>固定为 0 的兼容占位，不表示已确认没有丢包</p>
</td>
</tr>
</tbody>
</table>

### 6.5 数据采集配置说明

-   数据采集：由客户在容器内部署agent，读取文件并解析最新的数据
-   数据处理：
    -   每次读取最新的数据，并按照json格式进行解析获取相关kpi指标
    -   同一输出目录中的多个进程共用 `ubsocket_kpi.json`。按记录中的 `pid` 区分来源，再汇总所需的进程指标。

## 7 错误码含义和处理建议

UBSocket接口返回值含义与原生Socket接口保持一致，返回-1表示失败。如果失败的话，通过errno表示错误类型。UBSocket返回的errno与LINUX原生errno也保持一致，UBSocket重载了如下9个POSIX socket接口，部分接口中会存在UB异常导致的报错，该类错误也通过errno返回，使用方需要格外关注，错误码整体含义和处理建议如下：

**表 7-1** 

<table><thead align="left"><tr id="row9901059132618"><th class="cellrowborder" valign="top" width="10.69%" id="mcps1.2.6.1.1"><p id="p1590145912262"><a name="p1590145912262"></a><a name="p1590145912262"></a>接口</p>
</th>
<th class="cellrowborder" valign="top" width="13.530000000000001%" id="mcps1.2.6.1.2"><p id="p8706122724910"><a name="p8706122724910"></a><a name="p8706122724910"></a>是否涉及UB异常报错</p>
</th>
<th class="cellrowborder" valign="top" width="10.95%" id="mcps1.2.6.1.3"><p id="p164229138270"><a name="p164229138270"></a><a name="p164229138270"></a>errno</p>
</th>
<th class="cellrowborder" valign="top" width="35.14%" id="mcps1.2.6.1.4"><p id="p79014593265"><a name="p79014593265"></a><a name="p79014593265"></a>含义</p>
</th>
<th class="cellrowborder" valign="top" width="29.69%" id="mcps1.2.6.1.5"><p id="p209011459192620"><a name="p209011459192620"></a><a name="p209011459192620"></a>处理建议</p>
</th>
</tr>
</thead>
<tbody><tr id="row1490175911268"><td class="cellrowborder" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p1390115591265"><a name="p1390115591265"></a><a name="p1390115591265"></a>socket</p>
</td>
<td class="cellrowborder" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p070616275498"><a name="p070616275498"></a><a name="p070616275498"></a>否</p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p17901359202615"><a name="p17901359202615"></a><a name="p17901359202615"></a>同系统API错误码</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p17901105915269"><a name="p17901105915269"></a><a name="p17901105915269"></a>本接口内部不涉及UB相关接口调用，出现异常后为系统API调用出错，errno含义同系统API错误</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p5901125962610"><a name="p5901125962610"></a><a name="p5901125962610"></a>对照原生系统API报错处理建议进行排查，比如：返回<span>EMFILE</span>表示当前进程打开的文件描述符达到上限</p>
</td>
</tr>
<tr id="row179016592267"><td class="cellrowborder" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p15901115932617"><a name="p15901115932617"></a><a name="p15901115932617"></a>close</p>
</td>
<td class="cellrowborder" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p111823111718"><a name="p111823111718"></a><a name="p111823111718"></a>否</p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p6182411116"><a name="p6182411116"></a><a name="p6182411116"></a>同系统API错误码</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p201821611416"><a name="p201821611416"></a><a name="p201821611416"></a>本接口内部不涉及UB相关接口调用，出现异常后为系统API调用出错，errno含义同系统API错误</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p131825111319"><a name="p131825111319"></a><a name="p131825111319"></a>对照原生系统API报错处理建议进行排查，比如：返回EBADF表示fd无效</p>
</td>
</tr>
<tr id="row179013595268"><td class="cellrowborder" rowspan="3" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p10901185914262"><a name="p10901185914262"></a><a name="p10901185914262"></a>connect</p>
<p id="p07981061585"><a name="p07981061585"></a><a name="p07981061585"></a></p>
<p id="p1851944518176"><a name="p1851944518176"></a><a name="p1851944518176"></a></p>
</td>
<td class="cellrowborder" rowspan="3" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p87061427164916"><a name="p87061427164916"></a><a name="p87061427164916"></a>是</p>
<p id="p37988618819"><a name="p37988618819"></a><a name="p37988618819"></a></p>
<p id="p105191245111716"><a name="p105191245111716"></a><a name="p105191245111716"></a></p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p1590155952611"><a name="p1590155952611"></a><a name="p1590155952611"></a>ETIMEOUT</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p2901185972614"><a name="p2901185972614"></a><a name="p2901185972614"></a>通过TCP连接交换UB信息超时，结合UBSocket错误日志有类似"Failed to send...", "Failed to exchange"等相关错误信息进行佐证</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p39021593267"><a name="p39021593267"></a><a name="p39021593267"></a>检查TCP/IP发包是否正常</p>
</td>
</tr>
<tr id="row1179876788"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p16798166489"><a name="p16798166489"></a><a name="p16798166489"></a>EIO</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p179896686"><a name="p179896686"></a><a name="p179896686"></a>1. 创建UB资源失败，结合UBSocket错误日志"Failed to create..."错误信息进行佐证</p>
<p id="p9113111111145"><a name="p9113111111145"></a><a name="p9113111111145"></a>2. UB建连失败，结合UBSocket错误日志中UB建链失败相关错误信息进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p5178129141515"><a name="p5178129141515"></a><a name="p5178129141515"></a>1. 查看UB设备状态是否正常（执行urma_admin show查看UB设备是否存在，EID是否存在）</p>
<p id="p0159151818165"><a name="p0159151818165"></a><a name="p0159151818165"></a>2. 执行urma_ping检查UB链路是否正常</p>
</td>
</tr>
<tr id="row451904518179"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p151914512170"><a name="p151914512170"></a><a name="p151914512170"></a>ENOMEM</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p155191145191716"><a name="p155191145191716"></a><a name="p155191145191716"></a>下发UB接收缓存buffer失败，一般是无可用内存了，结合UBSocket错误日志"Failed to fill rx buffer..."进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p16519124516174"><a name="p16519124516174"></a><a name="p16519124516174"></a>1. 检查内存是否充足</p>
</td>
</tr>
<tr id="row790218596261"><td class="cellrowborder" rowspan="3" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p1190214595260"><a name="p1190214595260"></a><a name="p1190214595260"></a>accept</p>
<p id="p14211112116209"><a name="p14211112116209"></a><a name="p14211112116209"></a></p>
<p id="p983814234209"><a name="p983814234209"></a><a name="p983814234209"></a></p>
</td>
<td class="cellrowborder" rowspan="3" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p20706172724911"><a name="p20706172724911"></a><a name="p20706172724911"></a>是</p>
<p id="p121172115208"><a name="p121172115208"></a><a name="p121172115208"></a></p>
<p id="p283872315206"><a name="p283872315206"></a><a name="p283872315206"></a></p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p13902175911263"><a name="p13902175911263"></a><a name="p13902175911263"></a>ETIMEDOUT</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p5319152814202"><a name="p5319152814202"></a><a name="p5319152814202"></a>通过TCP连接交换UB信息超时，结合UBSocket错误日志有类似"Failed to send...", "Failed to exchange"等相关错误信息进行佐证</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p1841123214203"><a name="p1841123214203"></a><a name="p1841123214203"></a>检查TCP/IP发包是否正常</p>
</td>
</tr>
<tr id="row32117216203"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p532216112213"><a name="p532216112213"></a><a name="p532216112213"></a>EIO</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p143221211192114"><a name="p143221211192114"></a><a name="p143221211192114"></a>1. 创建UB资源失败，结合UBSocket错误日志"Failed to create..."错误信息进行佐证</p>
<p id="p1232251112113"><a name="p1232251112113"></a><a name="p1232251112113"></a>2. UB建连失败，结合UBSocket错误日志中UB建链失败相关错误信息进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p132215114214"><a name="p132215114214"></a><a name="p132215114214"></a>1. 查看UB设备状态是否正常（执行urma_admin show查看UB设备是否存在，EID是否存在）</p>
<p id="p53221411102117"><a name="p53221411102117"></a><a name="p53221411102117"></a>2. 执行urma_ping检查UB链路是否正常</p>
</td>
</tr>
<tr id="row148371023182018"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p1132291119211"><a name="p1132291119211"></a><a name="p1132291119211"></a>ENOMEM</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p1832201172113"><a name="p1832201172113"></a><a name="p1832201172113"></a>下发UB接收缓存buffer失败，一般是无可用内存了，结合UBSocket错误日志"Failed to fill rx buffer..."进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p732271162113"><a name="p732271162113"></a><a name="p732271162113"></a>1. 检查内存是否充足</p>
</td>
</tr>
<tr id="row1490285992610"><td class="cellrowborder" rowspan="4" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p159021159182614"><a name="p159021159182614"></a><a name="p159021159182614"></a>readv</p>
<p id="p6310105712337"><a name="p6310105712337"></a><a name="p6310105712337"></a></p>
<p id="p17174123345"><a name="p17174123345"></a><a name="p17174123345"></a></p>
<p id="p141091230133913"><a name="p141091230133913"></a><a name="p141091230133913"></a></p>
</td>
<td class="cellrowborder" rowspan="4" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p197061427194916"><a name="p197061427194916"></a><a name="p197061427194916"></a>是</p>
<p id="p12310857163310"><a name="p12310857163310"></a><a name="p12310857163310"></a></p>
<p id="p181753214348"><a name="p181753214348"></a><a name="p181753214348"></a></p>
<p id="p0109103043912"><a name="p0109103043912"></a><a name="p0109103043912"></a></p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p12691640103310"><a name="p12691640103310"></a><a name="p12691640103310"></a>EINVAL</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p162695405335"><a name="p162695405335"></a><a name="p162695405335"></a>发送数据包的长度为0或者地址异常</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p426954016339"><a name="p426954016339"></a><a name="p426954016339"></a>检查接收数据的参数是否异常</p>
</td>
</tr>
<tr id="row173101757113314"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p331013573335"><a name="p331013573335"></a><a name="p331013573335"></a>EIO</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p5310155733318"><a name="p5310155733318"></a><a name="p5310155733318"></a>1. URMA发包，poll完成事件失败</p>
<p id="p6210192593519"><a name="p6210192593519"></a><a name="p6210192593519"></a>2. 重新向接收队列缓存下发接收buffer失败</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p203102572330"><a name="p203102572330"></a><a name="p203102572330"></a>1. 连接故障，需要重新建连</p>
<p id="p1948135813377"><a name="p1948135813377"></a><a name="p1948135813377"></a>2. 检查内存是否充足</p>
</td>
</tr>
<tr id="row111748293413"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p217517213345"><a name="p217517213345"></a><a name="p217517213345"></a>EINTR</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p17175112173415"><a name="p17175112173415"></a><a name="p17175112173415"></a>读取数据时有其他事件上报导致中断（操作系统正常行为）</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p81754223410"><a name="p81754223410"></a><a name="p81754223410"></a>进行重试</p>
</td>
</tr>
<tr id="row1110973015394"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p18109113016393"><a name="p18109113016393"></a><a name="p18109113016393"></a>EAGAIN</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p19109830173920"><a name="p19109830173920"></a><a name="p19109830173920"></a>暂无可读数据</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p1110963019391"><a name="p1110963019391"></a><a name="p1110963019391"></a>等待后续可读事件到达</p>
</td>
</tr>
<tr id="row41414215305"><td class="cellrowborder" rowspan="4" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p414162114307"><a name="p414162114307"></a><a name="p414162114307"></a>writev</p>
<p id="p1460832872315"><a name="p1460832872315"></a><a name="p1460832872315"></a></p>
<p id="p567917304239"><a name="p567917304239"></a><a name="p567917304239"></a></p>
<p id="p173928143117"><a name="p173928143117"></a><a name="p173928143117"></a></p>
</td>
<td class="cellrowborder" rowspan="4" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p7706122784919"><a name="p7706122784919"></a><a name="p7706122784919"></a>是</p>
<p id="p106081228152311"><a name="p106081228152311"></a><a name="p106081228152311"></a></p>
<p id="p0679123020238"><a name="p0679123020238"></a><a name="p0679123020238"></a></p>
<p id="p131828163110"><a name="p131828163110"></a><a name="p131828163110"></a></p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p1014221103010"><a name="p1014221103010"></a><a name="p1014221103010"></a>EINVAL</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p1914221153011"><a name="p1914221153011"></a><a name="p1914221153011"></a>发送数据包的长度为0或者地址异常</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p1414162114301"><a name="p1414162114301"></a><a name="p1414162114301"></a>检查发送数据的参数是否异常</p>
</td>
</tr>
<tr id="row9608132892312"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p960820282230"><a name="p960820282230"></a><a name="p960820282230"></a>EPIPE</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p1760872832314"><a name="p1760872832314"></a><a name="p1760872832314"></a>连接已经关闭</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p260818280232"><a name="p260818280232"></a><a name="p260818280232"></a>UB连接已经关闭，需要重新建连</p>
</td>
</tr>
<tr id="row10679730102310"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p867915306235"><a name="p867915306235"></a><a name="p867915306235"></a>EIO</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p7679330142313"><a name="p7679330142313"></a><a name="p7679330142313"></a>处理UB发送时间失败，结合UBSocket错误日志"handle tx epollin epoll event error..."进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p17679193010237"><a name="p17679193010237"></a><a name="p17679193010237"></a>建议重试进行发送</p>
</td>
</tr>
<tr id="row133162814319"><td class="cellrowborder" valign="top" headers="mcps1.2.6.1.1 "><p id="p14322810318"><a name="p14322810318"></a><a name="p14322810318"></a>EAGAIN</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.2 "><p id="p83328113113"><a name="p83328113113"></a><a name="p83328113113"></a>UB发送队列满，结合UBSocket错误日志"post send error.."进行佐证</p>
</td>
<td class="cellrowborder" valign="top" headers="mcps1.2.6.1.3 "><p id="p163162810311"><a name="p163162810311"></a><a name="p163162810311"></a>建议重试进行发送</p>
</td>
</tr>
<tr id="row7842193233019"><td class="cellrowborder" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p07963513218"><a name="p07963513218"></a><a name="p07963513218"></a>epoll_create</p>
</td>
<td class="cellrowborder" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p11706227124912"><a name="p11706227124912"></a><a name="p11706227124912"></a>否</p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p149994114314"><a name="p149994114314"></a><a name="p149994114314"></a>同系统API错误码</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p1199912111317"><a name="p1199912111317"></a><a name="p1199912111317"></a>本接口内部不涉及UB相关接口调用，出现异常后为系统API调用出错，errno含义同系统API错误</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p209991912315"><a name="p209991912315"></a><a name="p209991912315"></a>对照原生系统API报错处理建议进行排查，比如：返回<span>EMFILE</span>表示当前进程打开的文件描述符达到上限</p>
</td>
</tr>
<tr id="row1479191112318"><td class="cellrowborder" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p16785318193211"><a name="p16785318193211"></a><a name="p16785318193211"></a>epoll_ctl</p>
</td>
<td class="cellrowborder" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p1706152734918"><a name="p1706152734918"></a><a name="p1706152734918"></a>否</p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p100132137"><a name="p100132137"></a><a name="p100132137"></a>同系统API错误码</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p2042534"><a name="p2042534"></a><a name="p2042534"></a>本接口内部不涉及UB相关接口调用，出现异常后为系统API调用出错，errno含义同系统API错误</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p14019219316"><a name="p14019219316"></a><a name="p14019219316"></a>对照原生系统API报错处理建议进行排查，比如：返回EACCESS表示权限不足</p>
</td>
</tr>
<tr id="row208741138314"><td class="cellrowborder" valign="top" width="10.69%" headers="mcps1.2.6.1.1 "><p id="p190712336323"><a name="p190712336323"></a><a name="p190712336323"></a>epoll_wait</p>
</td>
<td class="cellrowborder" valign="top" width="13.530000000000001%" headers="mcps1.2.6.1.2 "><p id="p27061527114919"><a name="p27061527114919"></a><a name="p27061527114919"></a>否</p>
</td>
<td class="cellrowborder" valign="top" width="10.95%" headers="mcps1.2.6.1.3 "><p id="p112074512317"><a name="p112074512317"></a><a name="p112074512317"></a>同系统API错误码</p>
</td>
<td class="cellrowborder" valign="top" width="35.14%" headers="mcps1.2.6.1.4 "><p id="p18207454310"><a name="p18207454310"></a><a name="p18207454310"></a>本接口内部不涉及UB相关接口调用，出现异常后为系统API调用出错，errno含义同系统API错误</p>
</td>
<td class="cellrowborder" valign="top" width="29.69%" headers="mcps1.2.6.1.5 "><p id="p82071057316"><a name="p82071057316"></a><a name="p82071057316"></a>对照原生系统API报错处理建议进行排查，比如：返回EINTR表示epoll_wait阻塞时收到了中断信号，通常需要重试</p>
</td>
</tr>
</tbody>
</table>

## 8 常见问题排查指导

### 8.1 内存不足问题如何处理

使用ub通信时，udma设备会直接访问内存。故ub使用的内存，需要提前注册。

为了更好的管理和使用内存，部分业界通信框架（如bRPC）自己实现了内存池功能。`UBSocket`也实现了内存池，提升内存管理和使用效率，同时能够更便捷对接现有的通信框架。

在`UBSocket`使用过程中，如果出现类似`fetch from global failed`的内存池分配失败打印，则发生了内存耗尽。建议通过如下两个方向排查和解决：

- 确认应用的通信线程数是否合理

  为提升性能，`UBSocket`做了`thread local cache`，每个通信线程最大可能拥有20M缓存。如果线程数量过多，则会占用较多内存。另外线程数通常不应该超过可用的 CPU 核数，因超过CPU核数的线程无法并行执行。

  如在bRPC中，可参考[worker线程数](https://github.com/apache/brpc/blob/release-1.5/docs/cn/server.md#worker%E7%BA%BF%E7%A8%8B%E6%95%B0)配置其内部线程的数量（server端使用`ServerOptions.num_threads`参数配置，client段使用`-bthread_concurrency`选项配置），避免无效线程占用资源。

- 确认内存池大小配置是否合理

  内存池初始化大小由`UBS_BUF_INIT_SIZE_MB`（默认 64MB）、池总空间由`UBS_BUF_POOL_SPACE_SIZE`（默认 3GB）配置，不限 QPS 场景需按负载适当调大，避免内存池不足。

### 8.2 通信超时卡死问题如何排查

当使用UBSocket通信时，如果出现以下日志，表明通信可能出现了超时或卡死：

- bRPC client端日志出现 `[E1008]Reached timeout=...ms` 等超时报错，表示请求发送后长时间未收到响应。超时时间取决于bRPC启动时配置的`rpc_timeout_ms`参数值，例如配置`rpc_timeout_ms=400000`时，超时时间为400秒：
  ```
  E20260604 23:28:06.174492 3438444 client.cpp:206] RPC call failed: [E1008]Reached timeout=400000ms @xxx.xx.xx.xx:30010
  ```
- UBSocket内部日志出现 `[UBSOCKET Poll] epoll_wait() failed ... Interrupted system call` 等epoll中断报错：
  ```
  E20260604 23:23:09.380592 3438441 statistics.h:321] [UBSOCKET Poll] epoll_wait() failed in statistics poll, epfd: 21, maxevents: 32, timeout: -1, error: 4, errmsg: Interrupted system call
  ```

此类问题的常见根因是UB硬件端口状态异常（`link_status`变为`down`），导致UB通信链路不可用，而UBSocket上层无法及时感知硬件状态变化，从而出现通信卡死现象。

#### 排查步骤

**步骤1：检查UB硬件端口状态**

在通信卡死的节点上执行`ubctl ls`命令，查看UB端口状态：

```shell
ubctl ls
```

正常状态下，2节点双平面环境应有4个UB端口，其中2个端口负责2个通信平面，`link_status`为`up`。示例输出如下：

```
ubctl_id: 0
	chip_id: 1
	die_id: 1
	port_count: 4
		port_id: 0x4
		port_type: ub
		link_status: up
		port_id: 0x5
		port_type: ub
		link_status: up
		port_id: 0x6
		port_type: ub
		link_status: down
		port_id: 0x7
		port_type: ub
		link_status: down
ubctl_id: 1
	chip_id: 0
	die_id: 1
	port_count: 4
		port_id: 0x4
		port_type: ub
		link_status: up
		port_id: 0x5
		port_type: ub
		link_status: up
		port_id: 0x6
		port_type: ub
		link_status: down
		port_id: 0x7
		port_type: ub
		link_status: down

total ubctl count: 2
```

上述示例中，2个ubctl设备各有4个端口，其中`port_id: 0x4`和`0x5`的`link_status`为`up`（正常工作），`0x6`和`0x7`为`down`（未使用的冗余端口）。4个`up`端口负责2个平面的正常通信工作，这是正确状态。

> 说明：不同环境的端口数量和可用端口可能不同，请以实际环境中正常工作时`ubctl ls`的输出为基准进行对比判断。关键观察点是：正常工作时应有的`up`端口是否出现了`down`状态。

**步骤2：端口状态异常时排查环境恢复**

如果`ubctl ls`输出中，原本应为`up`的端口出现了`down`状态，说明UB硬件链路异常。此类问题涉及底层硬件和环境配置，**建议排查硬件连线或尝试重启服务器**，尝试使端口状态恢复正常。

**步骤3：确认端口恢复正常后重启服务**

在所有UB端口恢复到正常`link_status: up`状态后，重启UBSocket的client和server端服务即可恢复通信。

一般使用`ub_performance`工具进行通信测试，具体启动方式参考本文第4章[构建和运行](#4-构建和运行)。退出时使用`Ctrl+C`直接停止进程，然后重新启动client和server即可。

## 9 Cli工具编译方法及使用说明

UBSocket Cli工具支持两种构建方式：

- 单独通过cmake构建

  编译出ubstat二进制文件。

- 通过bazel构建

  通过bazel编译出ubstat二进制文件。

### 9.1 CMake编译

CMake编译的前置动作与本文第四章[ 4-构建和运行 ](#4-构建和运行)相同，只需要在编译ubsocket的时候加上编译选项`-DUBSOCKET_BUILD_CLI=ON`。

```shell
# 编译ubsocket和cli工具
cd ubs-comm/src/ubsocket
mkdir build && cd build
cmake .. -DUBSOCKET_BUILD_CLI=ON
make -j32
```

### 9.2 Bazel编译

Bazel编译的前置动作请参考[《brcp_ub编译指导》](https://atomgit.com/fanzhaonan/brpc/blob/develop/docs/cn/bazel_brpc.md)。Bazel配置完成后可直接编译Cli工具。

```shell
# 编译cli工具
cd ubs-comm/
bazel build //src:ubstat
```

如果搭载在brpc之上，也可以用brpc进行ubs-comm的bazel编译。
```shell
# 编译cli工具
cd brpc/
bazel build @ubsocket//src:ubstat -c dbg --fission=no --strip=never
```

### 9.3 Cli工具使用说明

#### 9.3.1 基础使用格式

本工具用于查询指定进程的网络相关信息，以下为完整使用说明：

```
./ubstat <command> [options]
```

#### 9.3.2 核心命令说明

| 命令 | 功能说明 |
| --- | --- |
| `stat` | 查询指定进程的 URMA 全局指标和已登记连接的明细 |
| `delay` | 查看或操作指定进程的 trace 打点时延 |

#### 9.3.3 全局通用选项（所有命令适用）

| 选项格式 | 必选 / 可选 | 说明 |
| --- | --- | --- |
| `-p, --pid <pid>` | 必选 | 指定要查询的进程 ID。 |
| `-h, --help` | 可选 | 显示帮助信息。 |

#### 9.3.4 命令专属选项

| 命令 | 选项 | 必选 / 可选 | 说明 |
| --- | --- | --- | --- |
| `stat` | `-w, --watch` | 可选 | 每轮查询结束后等待 1 秒再刷新。 |
| `delay` | `-t, --type <op_type>` | 必选 | 取值为 `query`（查询时延）、`enable`（启用打点）或 `reset`（重置）。 |

#### 9.3.5 `stat` 命令输出字段说明

URMA `stat` 的进程级指标、连接明细和完整输出示例参见 [stat 使用指导](UBSTAT-STAT-USER-GUIDE.ch.md)。

#### 9.3.6 实操示例

```bash
# 查询进程 1234 的统计信息
./ubstat stat -p 1234

# 持续刷新进程 1234 的统计信息
./ubstat stat -p 1234 -w

# 查询进程 1234 的 trace 打点时延
./ubstat delay -p 1234 -t query

# 启用进程 1234 的 trace 打点
./ubstat delay -p 1234 -t enable
```

## 10 流量优先级配置说明

UBSOCKET支持通过配置流量优先级，来配置URMA流量SL（服务等级）。

SL（Service Level）是服务等级标签，用于区分不同的流量类型，VL（Virtual Lane）是链路上的虚拟通道，SL通过映射关系决定数据包走哪条VL（带宽），目标是通过不同的SL实现不同业务的流量隔离。

SL-VL映射关系由LCNE配置，当前是一一映射，而优先级-SL映射关系由URMA维护一个映射表，用户可以查询映射表查看优先级-SL映射关系。

### 10.1 SL映射表

#### 10.1.1 查询

`urma_admin show --whole`
`urma_admin show --whole -d <dev>`

#### 10.1.2 修改

`urma_admin dev set <dev> sl --priority <priority> --sl <sl>`

#### 10.1.3 SL映射表示意图
| | | | | | | | | | | | | | | | | |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| priority | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 |
| sl | 9 | 9 | 9 | 9 | 9 | 9 | 9 | 7 | 8 | 9 | 9 | 9 | 9 | 9 | 9 | 9 |
| tp_type | RTP | RTP | RTP | RTP | RTP | RTP | RTP | CTP | CTP | RTP | RTP | RTP | RTP | RTP | RTP | RTP |


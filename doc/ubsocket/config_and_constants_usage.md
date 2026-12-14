## 1. 配置项 (Settings)

### 1.1 UrmaSetting — URMA 模块配置类

定义: `urma/urma_setting.h`，默认值与环境变量加载: `urma/urma_setting.cpp`，`UrmaSetting::Init()` 启动时加载。

说明列标注“开发调试项”的配置仅供开发、调试阶段定位问题或调优使用，默认值为现网推荐值，非必要不建议在现网修改。

| 配置项目或变量名 | 类型 | 默认值 | 取值范围 | 说明 | 是否对外 | 环境变量名 | brpc变量名 | 处理 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `UBS_DEV_NAME` | std::string | "" | 非空(必填) | UB 设备名称；指定后按 EID_INDEX 精确选卡，为空自动选卡 | 是 | `UBS_DEV_NAME` | `ubsocket_ub_dev`(默认空=不覆盖env) | — |
| `UBS_DEV_EID_INDEX` | uint32_t | 0 | 0-256 | EID 序号选择 | 是 | `UBS_DEV_EID_INDEX` | `ubsocket_ub_eid_idx` | — |
| `UBS_LINK_PRIORITY` | int8_t | -1 | -1~15（-1=不设置，建链换算为 UINT8_MAX 交由底层默认） | link/jetty 优先级（SL），经 CreateJfsJfrJetty 传入 jetty 创建；brpc 场景下 gflag 默认值 4 覆盖库默认值 | 是 | `UBS_LINK_PRIORITY` | `ubsocket_link_priority` | — |
| `UBS_EPOLL_MODE` | EpollHandleMode | POLLER | POLLER/EPOLL (poller=独立poller线程, epoll=集成到epoll) | poller 线程模型 | 是 | `UBS_EPOLL_MODE` | `ubsocket_epoll_handle_mode` | — |
| `UBS_POLLER_COUNT` | uint16_t | 1 | 1-16 | 每 context 创建 poller 数，仅 POLLER 模式生效（≤16 为消费层硬约束） | 是 | `UBS_POLLER_COUNT` | `ubsocket_ub_poller_count` | — |
| `UBS_POLLER_CQ_DEPTH` | uint32_t | 16384 | ≥4096 | CQ 队列深度（上限受设备 max_jfc_depth） | 是 | `UBS_POLLER_CQ_DEPTH` | `ubsocket_ub_poller_cq_depth` | — |
| `UBS_POLL_BATCH_SIZE` | uint16_t | 32 | 16-256 | 聚合 poller 单轮 drain 时一次拉取的 CQE 数上限（`UrmaSharedJfcAggPollerWithThread::DrainCqes`），开发调试项 | 是 | `UBS_POLL_BATCH_SIZE` | — | — |
| `UBS_JFS_ERR_TIMEOUT` | uint8_t | 9 | 0-31 | JFS 发送超时时间，创建 JFS 时作为 `jfs_cfg.err_timeout` 传入，开发调试项 | 是 | `UBS_JFS_ERR_TIMEOUT` | `ubsocket_jfs_err_timeout` | — |
| `UBS_BUF_POOL_SPACE_SIZE` | uint32_t | 3 (GB) | [2, 32] | URMA buffer 池总空间（GB）；不限 QPS 场景需适当调大 | 是 | `UBS_BUF_POOL_SPACE_SIZE` | `ubsocket_ub_buf_pool_space_size` | — |
| `UBS_BUF_INIT_SIZE_MB` | uint16_t | 64 (MB) | [1, 65535] | URMA IO buffer 池初始化大小（MB）；不限 QPS 场景需适当调大 | 是 | `UBS_BUF_INIT_SIZE_MB` | `ubsocket_ub_buf_init_size_mb` | — |
| `UBS_BUF_DIRECT_INIT_SIZE_MB` | uint32_t | 64 (MB) | [1, 65535] | URMA 缓冲 buffer 初始化大小（MB）；共享 Jetty 且 `UBS_CONN_SHARED_BUF_ENABLE=1` 时可能被改写 | 是 | `UBS_BUF_DIRECT_INIT_SIZE_MB` | `ubsocket_ub_buf_direct_init_size_mb` | — |
| `UBS_BUF_SHRINK_ENABLE` | bool | 1 | 0 / 1 | 是否启用 URMA buffer 池收缩，开发调试项 | 是 | `UBS_BUF_SHRINK_ENABLE` | — | — |
| `UBS_CONNECTS_BUF_DEFAULT_KB` | uint32_t | 64 | 4-256，且必须为 2 的幂（非 2 的幂向下取整，如 200→128） | 收发缓冲环默认大小 KB（原 SEND/RECV 两常数归一，经握手报文上报）；brpc 场景下 gflag 默认值 128 覆盖库默认值 | 是 | `UBS_CONNECTS_BUF_DEFAULT_KB` | `ubsocket_connects_buf_default_kb` | — |
| `UBS_CONN_SHARED_BUF_ENABLE` | bool | 1 | 0 / 1 | 是否跨连接共享 connects 收发缓冲；与共享 Jetty 同时开启时可能改写 `UBS_BUF_DIRECT_INIT_SIZE_MB`，并关闭 direct 池的异步（阈值触发）扩容——arena 启动时已划走 direct 池全部块，不再因“块被申请光”而扩容；关闭时（独享 conn-buf）每条连接从 direct 池申请收发环，direct 池保持异步扩容 | 是 | `UBS_CONN_SHARED_BUF_ENABLE` | `ubsocket_conn_shared_buf_enable` | — |
| `UBS_TX_PLAN_MODE` | std::string | "auto" | "threshold" / "merge" / "compose" / "auto" | 发送计划（tx plan builder）选择策略：threshold=阈值分批（小包内联、大包走 PRE_WRITE）；merge=按 mini block 合并后走大IO（实验特性）；compose=单条消息混合内联小IO与 PageBuffer 大IO；auto=按 iov 尺寸分布自动选择。固定值模式下不再按分布调整，开发调试项 | 是 | `UBS_TX_PLAN_MODE` | — | — |
| `UBS_INLINE_DATA_THRESHOLD` | uint32_t | 6144 | 256-8192 | 大小包派发预算（字节，含 24B 消息头）：单笔 writev 总量 ≤ (值−24) 走 inline（WRITE_IN_BAND），否则走大包路径；仅本端策略，无需两端一致；`UBS_CONN_SHARED_BUF_ENABLE=1` 时不超过 `UBS_CONN_SHARED_BUF_PAGE_SIZE`（超限启动期钳制到 page size） | 是 | `UBS_INLINE_DATA_THRESHOLD` | `ubsocket_inline_data_threshold` | — |
| `UBS_WRITE_LARGE_THRESHOLD` | uint32_t | 64 | 0-1024 | 单次writev发送中大iovec分批发送，该值限制每批大iovec数量；0表示逐个flush | 是 | `UBS_WRITE_LARGE_THRESHOLD` | `ubsocket_write_large_threshold` | — |
| `UBS_WRITE_SMALL_THRESHOLD` | uint32_t | 16 | 1-32 | 小 iovec 合并上限：一批 INLINE 小包最多容纳该数量的小 iov，再加入一个会超出则当前 iov 起新的一批；开发调试项 | 是 | `UBS_WRITE_SMALL_THRESHOLD` | — | — |
| `UBS_TX_MERGE_MAX_IOVCNT` | uint32_t | 8 | 1-65536 | merge 模式下 writev 的 iov 个数下限：iov 个数小于该值则跳过 merge，回退 threshold 原始流程；开发调试项 | 是 | `UBS_TX_MERGE_MAX_IOVCNT` | — | — |
| `UBS_COMPOSE_MAX_SEND_BUF_UNITS` | uint32_t | 8 | 1-511 | compose 单条 PRE_WRITE_COMPOSE 消息占用 send_buf 的上限（1 unit = 128B），超出则拆成多条消息；默认 8 即 1KB；开发调试项 | 是 | `UBS_COMPOSE_MAX_SEND_BUF_UNITS` | — | — |
| `UBS_COMPOSE_MAX_LARGE_64K_UNITS` | uint32_t | 16 | 4-64 | compose 单条消息携带的大IO数据量上限，单位 64KB（默认 16 即 1MB），超出则拆成多条消息；开发调试项 | 是 | `UBS_COMPOSE_MAX_LARGE_64K_UNITS` | — | — |
| `UBS_RX_MAX_IN_FLIGHT` | uint32_t | 1024 | 1-32767 | 接收侧在途窗口：已到达但尚未被readv消费的报文数，超出窗口的报文直接丢弃；数据量与并发高时建议增大 | 是 | `UBS_RX_MAX_IN_FLIGHT` | `ubsocket_rx_max_in_flight` | — |
| `UBS_RX_QUEUE_TYPE` | RxQueueType | LIST | "array" / "list" | 接收槽位（data slot）存储结构：array=每连接定长数组（按 seq_no 取模寻址，无锁）；list=从 UrmaDataSlotPool 申请节点的有序链表（每连接自旋锁保护）。连接创建时读取，修改后仅对新连接生效；开发调试项 | 是 | `UBS_RX_QUEUE_TYPE` | — | — |
| `UBS_CONN_SHARED_BUF_PAGE_COUNT` | uint32_t | 16384 | 1-32768 | 每个 data jetty 的 conn-buf 页个数（send+recv 合计，收发共享同一页池）；每个 ctx 含 jetties_per_ctx 个 data jetty；开发调试项 | 是 | `UBS_CONN_SHARED_BUF_PAGE_COUNT` | — | — |
| `UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT` | uint32_t | 75 | 50-95 | conn-buf 池中用于接收（RX）的百分比，其余作为发送（SEND）配额；开发调试项 | 是 | `UBS_CONN_SHARED_BUF_RECV_PAGE_PERCENT` | — | — |
| `UBS_CONN_SHARED_BUF_PAGE_SIZE` | uint32_t | 2048 | 1024/2048/4096 | shared conn-buf 收发页大小（字节），仅支持 1024/2048/4096；开发调试项 | 是 | `UBS_CONN_SHARED_BUF_PAGE_SIZE` | — | — |
| `UBS_FLOW_CONTROL` | std::string | "tx_fc" | "none" / "rx_fc" / "tx_fc" / "tx_rx_fc" | 流控模式：none=关闭；rx_fc=接收侧大消息流控（进程内所有连接在途的 RDMA READ WR 共享信用池）；tx_fc=发送侧流控（默认开启，`UBS_FC_TX_CREDIT_BYTES` 置 0 关闭）；tx_rx_fc=收发双向流控。busy_poll 模式下 rx_fc 自动关闭并打印告警，tx_fc 不受影响；开发调试项 | 是 | `UBS_FLOW_CONTROL` | — | — |
| `UBS_FC_RX_CREDIT_READ_WRS` | uint32_t | 2048 | 64-8192 | 接收侧大消息流控的进程级信用额度（WR 条数维度）：所有连接同时在途的 RDMA READ WR 总数上限，超限的 READ 链暂存并按批提交，由 CQE 归还信用后继续；仅 `UBS_FLOW_CONTROL=rx_fc` 或 `tx_rx_fc` 时生效；开发调试项 | 是 | `UBS_FC_RX_CREDIT_READ_WRS` | — | — |
| `UBS_FC_RX_CREDIT_BYTES` | uint64_t | 8 MiB | 1 MiB - 1 GiB | 接收侧大消息流控的内存维度额度：所有连接同时在途的 RDMA READ SGE 字节总数上限，与 `UBS_FC_RX_CREDIT_READ_WRS` 共同约束同一信用池，任一先到即限流；仅 `UBS_FLOW_CONTROL=rx_fc` 或 `tx_rx_fc` 时生效；开发调试项 | 是 | `UBS_FC_RX_CREDIT_BYTES` | — | — |
| `UBS_FC_TX_CREDIT_BYTES` | uint64_t | 16 MiB (16777216) | 0 - 1 GiB | 发送侧大消息流控的进程级信用额度（字节）：本进程所有连接同时在途的 PRE_WRITE 所承诺的对端 RDMA READ payload 字节总数上限；准入按批全或无，由 socket 的 EPOLLOUT 唤醒后重试；单连接另有上限 `UBS_FC_TX_CREDIT_PER_CONN_BYTES`；仅 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 时生效，0 表示不限制；开发调试项 | 是 | `UBS_FC_TX_CREDIT_BYTES` | — | — |
| `UBS_FC_TX_CREDIT_SHARD_CHUNK` | uint64_t | 512 KiB (524288) | 0 - 1 GiB | 发送侧流控的借出式分片 chunk（字节）：>0 时写线程向池整段借出该额度到线程本地原子账户，批准入走账户扣减；仅 `UBS_FC_TX_CREDIT_BYTES`>0 且 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 时生效，0 表示关闭分片：准入走全局池，确认侧也直接回池、不碰分片行（性能对比的基线）；开发调试项 | 是 | `UBS_FC_TX_CREDIT_SHARD_CHUNK` | — | — |
| `UBS_FC_TX_CREDIT_PER_CONN_BYTES` | uint64_t | 8 MiB (8388608) | 0 - 1 GiB | 发送侧流控的单连接信用上限（字节）：一条连接同时在途的字节数不超过该值，超过时该连接的写被拒绝并挂起；连接在途为空时，单条大于上限的消息整条放行；0 表示不限制；仅 `UBS_FLOW_CONTROL=tx_fc` 或 `tx_rx_fc` 且 `UBS_FC_TX_CREDIT_BYTES`>0 时生效；开发调试项 | 是 | `UBS_FC_TX_CREDIT_PER_CONN_BYTES` | — | — |
| `UBS_FC_STAT_ENABLE` | bool | false | 0 / 1 | 是否开启流控 slot-park KPI 计数（周期 stat dump 中的 flowControl 块）；关闭时 park/resume/wake 记账不执行，数据面零开销 | 是 | `UBS_FC_STAT_ENABLE` | `ubsocket_fc_stat_enable` | — |
| `UBS_JETTY_POOL_MODE` | std::string | "shared" | "shared" / "dedicated" | Jetty工作模式，分为共享Jetty或独占Jetty | 是 | `UBS_JETTY_POOL_MODE` | `ubsocket_jetty_pool_mode` | — |
| `UBS_JETTY_POOL_SHARED_TX_COUNT` | uint32_t | 128 | 1-1024 | 仅共享Jetty时生效，Jetty池用于发送的Jetty数量 | 是 | `UBS_JETTY_POOL_SHARED_TX_COUNT` | `ubsocket_jetty_pool_shared_tx_count` | — |
| `UBS_JETTY_POOL_SHARED_RX_COUNT` | uint32_t | 4 | 4-64 | 仅共享Jetty时生效，Jetty池用于接收的Jetty数量 | 是 | `UBS_JETTY_POOL_SHARED_RX_COUNT` | `ubsocket_jetty_pool_shared_rx_count` | — |
| `UBS_JETTY_POOL_SHARED_TX_DEPTH` | uint32_t | 2048 (2K) | 1-8192 | 仅共享Jetty时生效，每个发送 Jetty 的 JFS（发送队列）深度；共享池的发送 JFS 深度按该值显式建队列并据此计算 CQE 上报周期，不再按 `UBS_CONNECTS_BUF_DEFAULT_KB` 推导；上限为设备 max_jfs_depth (8K) | 是 | `UBS_JETTY_POOL_SHARED_TX_DEPTH` | `ubsocket_jetty_pool_shared_tx_depth` | — |
| `UBS_CTRL_CHANNEL_MODE` | std::string | "isolated" | "isolated" / "shared" | 仅共享Jetty时生效，控制消息通道模式，与数据消息通道分离或共享 | 是 | `UBS_CTRL_CHANNEL_MODE` | `ubsocket_ctrl_channel_mode` | — |

### 1.2 GlobalSetting — 全局配置类

定义: `common/ubsocket_global_setting.h`，默认值与环境变量加载: `ubsocket_global_setting.cpp`（`LoadEnv()`/`AddRules()`）。

| 配置项目或变量名 | 类型 | 默认值 | 取值范围 | 说明 | 是否对外 | 环境变量名 | brpc变量名 | 处理 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `UBS_ALLOWED_PROTOCOL` | uint32_t | `UBS_PROTOCOL_TCP` | 协议位集 | 允许的底层协议位集（`UBS_PROTOCOL_TCP`/`UBS_PROTOCOL_UB_RM_RTP`/`UBS_PROTOCOL_UB_RC_RTP`），零侵入数据面开关；环境变量取值 `tcp` / `ub_rm_rtp` / `ub_rc_rtp`，用 `|` 连接、大小写不敏感（如 `tcp|ub_rm_rtp`）；未设置时默认 `tcp`（纯 TCP 透传、零开销），仅当解析出 `ub_rm_rtp`/`ub_rc_rtp` 时才启用 URMA 数据面；未知 token 告警并忽略 | 是(API/环境变量) | `UBS_ALLOWED_PROTOCOL` | — | — |
| `UBS_NATIVE_TCP_MODE` | bool | false | true/false | 纯 TCP 透传模式；`UBS_ALLOWED_PROTOCOL==TCP` 时 LoadEnv 自动置 true | 是(API/派生) | — | — | — |
| `UBS_PORT_COOLDOWN_SEC` | uint32_t | 60 | 1-300 | 故障 port 口冷却时间（秒）；开发调试项 | 是 | `UBS_PORT_COOLDOWN_SEC` | — | — |
| `UBS_PRE_ALLOC_SYSTEM_FD_NUM` | uint32_t | 400000 | 0-1048576 | `ubsocket_init` 开始时预扩容进程 fd 表，避免建链期间多线程扩容等待 RCU 宽限期。默认 400000 对应 524288 档，覆盖 20 万条双 fd 连接。实际目标受 `RLIMIT_NOFILE` 软上限约束。0=关闭 | 是 | `UBS_PRE_ALLOC_SYSTEM_FD_NUM` | — | — |
| `UBS_STAT_EXPORT_ENABLE` | bool | false | true/false | 后台周期 stat 采集和落盘开关 | 是 | `UBS_STAT_EXPORT_ENABLE` | `ubsocket_stat_export_enable` | — |
| `UBS_STAT_INTERVAL` | uint64_t | 120 | 1–300 秒 | 后台每轮 stat 采集和落盘完成后的等待时间 | 是 | `UBS_STAT_INTERVAL` | `ubsocket_stat_interval` | — |
| `UBS_STAT_FILE_PATH` | std::string | "/tmp/ubsocket/log" | 非空，长度 ≤ 512 字节 | stat JSON 和 TXT 共用的落盘目录 | 是 | `UBS_STAT_FILE_PATH` | `ubsocket_stat_file_path` | — |
| `UBS_PROF_ENABLE` | bool | false | true/false | 性能打点开关 | 是 | `UBS_PROF_ENABLE` | `ubsocket_prof_enable` | — |
| `UBS_PROF_MODE` | std::string | "fast" | fast/ext | 打点模式（fast 高性能 7 字段, ext 含百分位 11 字段） | 是 | `UBS_PROF_MODE` | `ubsocket_prof_mode` | — |
| `UBS_PROF_DUMP_INTERVAL_MIN` | uint16_t | 1 | 1-5 | 打点 dump 周期（分钟） | 是 | `UBS_PROF_DUMP_INTERVAL_MIN` | `ubsocket_prof_dump_interval_min` | — |
| `UBS_PROF_DUMP_PATH` | std::string | "/tmp/ubsocket/profiling" | 非空,长度≤512 | 打点 dump 路径 | 是 | `UBS_PROF_DUMP_FILE_PATH` | `ubsocket_prof_dump_file_path` | — |
| `UBS_DIRECT_IO_ENABLE` | bool | false | true/false | 非 ubsocket 托管 fd（sock 表查不到）在 accept/listen/connect/readv/writev/send 等入口直接透传 libc，避免误报 EBADF（rpc_dump 等自建 fd 工具场景，上游 !113 引入） | 是 | `UBS_DIRECT_IO_ENABLE` | `ubsocket_direct_io_enable` | — |
| `UBS_CONNECTS_MODE` | ConnMode | "full_async" | "sync" / "half_async" / "full_async" | 建链模式（server/client 共用一档）：sync=两侧同步；half_async=server 半异步线程池（client 不支持半异步，回退同步）；full_async=server 全异步 reactor + client 全异步 connect。env/gflag 字符串经 `ConnModeFromStr` 解析为枚举，调用点经 `GetConnMode()` 取值比较 | 是 | `UBS_CONNECTS_MODE` | `ubsocket_connects_mode` | — |
| `UBS_CONNECTS_POLL_THREAD_NUM` | uint32_t | 1 | ≥1 | 统一建链线程数：半异步 ExecutorService 与全异步 ConnDispatcher 共用（旧名 `UBSOCKET_SERVER_ASYNC_HANDLER_NUM` 已不再读取） | 是 | `UBS_CONNECTS_POLL_THREAD_NUM` | `ubsocket_connects_poll_thread_num` | — |

# UBSocket Golden 诊断与性能基准工具设计文档

| 项目    | 内容                                  |
| ----- | ----------------------------------- |
| 文档名称  | UBSOCKET-GOLDEN-DESIGN-v2.md        |
| 文档版本  | v2（与当前代码实现一致：单层目录、原始命令名与文件名）        |
| 组件    | `src/ubsocket/tools/golden`         |
| 语言/构建 | C++17（编译器默认标准）、CMake                |
| 依赖库   | `ubsocket_shared`（`libubsocket.so`） |
| 授权    | Mulan PSL v2                        |

***

## 1. 设计目标

### 1.1 背景

UBSocket 在 libc socket / epoll 语义之上提供 UB（URMA）传输能力，对外仍是 `socket/bind/listen/accept/connect/readv/writev/epoll_*` 这套 POSIX 形态的 API。业务框架（如 brpc）接入后，一旦出现连通性、数据正确性或性能问题，问题定位往往被业务逻辑、线程模型、协议栈封装层层遮蔽。

Golden 是一个**独立于业务框架的最小可执行诊断工具**：它只依赖 UBSocket 公开 API，用最少的代码把"连得上 / 数据对不对 / 设备在不在 / 建链快不快"四类问题隔离出来。

### 1.2 实现目标

#### 1.2.1 功能性目标

功能性目标 Functional Goals，简写 FG

| 编号  | 目标         | 说明                                                  |
| --- | ---------- | --------------------------------------------------- |
| FG1 | 连通性可验证     | 提供阻塞与 epoll 非阻塞两种 pingpong，验证建链、收发、事件通知三条链路         |
| FG2 | 数据正确性可验证   | 提供带序号、长度与 CRC32 的消息测试，能区分"丢/乱序/截断/内容损坏"             |
| FG3 | 设备状态可观测    | 枚举本机 URMA 设备及其属性，支持按名称过滤与全量展开                       |
| FG4 | UBSocket 异步建链性能量化 | 通过公开 `ubsocket_*` API 以多线程并发发起非阻塞建链（每线程 1 个 `ubsocket_epoll` + 1 条连接），统计耗时分布与建链速率 |

#### 1.2.2 非功能性目标

架构性目标 Architecture Goals，简写 AG

| 编号  | 目标       | 说明                                                                      |
| --- | -------- | ----------------------------------------------------------------------- |
| AG1 | 外部依赖     | 不引入 gtest/brpc 等框架，单二进制、可直接拷贝到目标机运行，仅依赖 `libubsocket.so` 和 `liburma.so` |
| AG2 | 单一二进制双角色 | 客户端与服务端由同一二进制、通过 `--role` 切换，避免两端版本漂移                                   |
| AG3 | 帮助信息完整   | 提供 `-h` 输出子命令与选项列表、各子命令参数说明；提供 `-v` 输出版本号                          |
| AG4 | 失败可诊断    | 参数错误给出明确约束提示，运行期错误输出 errno 与阶段信息，进程返回非 0                                |

### 1.3 非目标

非目标 Non Goals，简写 NG

| 编号  | 非目标       | 原因                                 |
| --- | --------- | ---------------------------------- |
| NG1 | 通用性能压测框架  | Golden 只做定点验证；压测由专门工具承担，避免工具本身成为瓶颈 |
| NG2 | 多客户端并发数据面 | 虽然部分功能会涉及多连接，但设计目标是正确性验证而非并发能力评估   |
| NG3 | 跨平台/跨语言   | 仅面向 Linux（aarch64 / x86\_64），仅 C++ |
| NG4 | 生产级配置管理   | 参数只支持 `--key=value` 命令行形式，不读配置文件   |

### 1.4 设计原则

1. **框架与业务分离**：框架（解析、校验、帮助、注册）与能力业务（连接、收发、统计）分层，新增能力不动框架。
2. **同构 client/server**：每个子命令的 client 与 server 共享同一份参数规则与消息格式定义，降低两端不一致风险。
3. **最小假设**：不假设 UBSocket 内部实现，全部通过公开 API 交互；直接验证urma功能时，直接显式依赖 `under_api/urma`。
4. **功能复用**：抽离各不同子命令需要用到的相同能力（如 client、server等），同时各子命令尽量共享相同的参数校验与消息格式，避免重复实现。
5. **错误立即反馈**：参数在进入业务前全部校验完毕；运行期错误按"告警不中断 / 致命即退出"两类处理。
6. **无状态**：每个子命令运行时不保留任何状态，所有状态信息都在参数中传递。
7. **高度可配置**：所有参数都通过 `--key=value` 命令行形式传递，不读配置文件。
8. **兼容性**：工具依赖的libubsocket.so和liburma.so只需保证接口兼容，对版本编号没有要求。

***

## 2. 功能列表及说明

### 2.1 功能总览

Golden 采用**子命令模式**：`argv[1]` 选择子命令，其余 `--key=value` 为子命令参数。

基于设计目标，提供如下功能：

| 子命令           | 达成目标       | 功能                                               | 核心验证点                                      | 支持协议                          |
| :------------ | ---------- | ------------------------------------------------ | ------------------------------------------ | ----------------------------- |
| `pp`          | 连通性可验证     | 阻塞式 pingpong（10 轮）                               | 建链、`writev/readv` 收发、基础协议栈                   | `tcp`、`ub` |
| `pp-epoll`    | 连通性可验证     | 非阻塞 epoll 驱动的 pingpong（10 轮）                     | 非阻塞建链、事件通知、ET 模式 errno 语义                  | `tcp`、`ub` |
| `data`        | 数据正确性可验证   | 滑动窗口 + CRC32 回显数据传输                              | 消息完整性、顺序确认、QPS 限速、部分写处理                    | `tcp`、`ub` |
| `show`        | 设备状态可观测    | 枚举本机 URMA 设备                                     | 设备存在性、名称、EID 等属性                           | 设备查询（不涉及建链）                   |
| `conn`        | UBSocket 异步建链性能量化 | 并发 UBSocket 异步建链性能测试                           | 非阻塞 `ubsocket_connect`/`ubsocket_accept`、多线程独立 `ubsocket_epoll`、`SO_ERROR` + `UBS_OPT_PROTOCOL` 校验 | `ub`、`tcp`（兼容别名 `urma_rtp`） |
| `-h`          | 帮助信息完整     | 给出子命令与选项列表，以及指定子命令的参数与示例                         | 无                                          | 无                             |
| `-v`          | 帮助信息完整     | 给出库libubsocket.so所需的版本号，运行时与该版本兼容的liburma.so均可运行 | 无                                          | 无                             |

### 2.2 各功能说明

#### 2.2.1 `pp` — 阻塞式连通性测试

- **行为**：client 串行发送 `"ping"` 并等待 `"pong"`；server `accept` 一个连接后串行读 `"ping"`、回 `"pong"`，固定 10 轮。
- **I/O 模型**：socket 保持默认阻塞语义；`connect` 同步返回；`EAGAIN` 以 `usleep(1ms)` 后退重试，`EINTR/EAGAIN` 读失败以 `sleep(1s)` 重试。两端额外调用 `ubsocket_epoll_create(1MB)` 并注册 `EPOLLOUT|EPOLLET`，但**不调用** **`epoll_wait`**——该实例不参与收发驱动，仅保留为后续扩展/对照用。
- **发送缓冲**：pp 消息为 4~10B 小包恒走 inline 路径，缓冲经 `AllocMsgBuf(usePool=false)` 走堆分配（无需池化内存）。`data` 的 UB 大消息（> inline 阈值）走 `WriteZeroCopy` 零拷贝路径，发送数据必须位于池化 registered 内存（`ubsocket_iobuf_allocate` + 块头构造 `Block`），>64KB 载荷由 `PooledIovChain` 拆多个池化块下发；接收侧大消息以内部 block 链返回，golden 用 `ReadvToContiguous` 池化锚点+链收集消费（issue #8 已修）。
- **输出**：轮次与总耗时（`us`），例如 `Pingpong client finished successfully after 10 times pingpong`。
- **适用**：最快确认"对端能否建链、字节能否双向流动"。

#### 2.2.2 `pp-epoll` — 非阻塞式连通性测试

- **行为**：client 用状态机（`connected` / `wait_pong`）驱动 ping 与 pong 交替，10 轮；server 监听 fd 与 client fd 均由 `epoll_wait` 驱动。
- **I/O 模型**：`fcntl(O_NONBLOCK)` + `EPOLLET`；`connect` 允许返回 `EINPROGRESS`，由 `SO_ERROR` 确认结果。
- **消息校验**：收到的 4 字节必须是 `"pong"`（client 侧）或 `"ping"`（server 侧），否则报错退出。
- **超时**：`epoll_wait` 超时 1000ms；client 超时即退出，server 超时继续等待。
- **部分写处理**：server 回 `pong` 遇 `EAGAIN` 时置 `pending_pong`，在下一次 `EPOLLOUT` 重试。
- **输出**：`Client finished: 10 pingpong in <us>us` / `Server finished: 10 pingpong`。
- **适用**：验证 ET 模式下事件是否被漏发、非阻塞 API 是否返回正确 errno。

#### 2.2.3 `data` — 数据传输一致性验证

- **行为**：client 以滑动窗口（32）发送带 `[seq|crc|msgSize|body]` 头的消息；server 校验 CRC 后**原样回显**；client 收到回显再次校验并按 `seq` 记账，全部确认后打印报告。
- **完整性**：CRC32（表驱动、初值 `0xFFFFFFFF`、末位取反），同时校验 `msgSize` 上限（1MB）与 `seq` 范围。
- **限速**：`--qps>0` 时启用 TokenBucket（单桶、上限=rate），否则不限速。
- **错误策略**：CRC 不匹配只累加 `errorCount` 并打印告警，不中断（工具目标为"报告"而非"阻断"）。
- **终止条件**：client 全部消息确认后退出；60 秒无活动判定超时；server 由 `SIGINT/SIGTERM` 置退出标志后优雅退出。
- **输出**：client 报告（发送/接收消息数、CRC 错误数、总收发字节、耗时、Mbps）；server 按连接报告（断开时输出）。
- **适用**：吞吐基准、CRC 校验、QPS 控制下的正确性回归。

#### 2.2.4 `show` — URMA 设备枚举

- **行为**：初始化 URMA 后端（dlopen 模式）后遍历 `UrmaDevice::AllDevices()`，按 `--device-name` 子串过滤，逐设备打印。
- **展开粒度**：`--device-detail=short`（默认）打印摘要；`whole` 打印完整属性。
- **输出**：设备列表（按名称序）、过滤后数量、设备总数。
- **适用**：部署前确认 URMA 设备是否可见、EID 索引与设备命名是否匹配。
- **前置条件**：运行期需能 dlopen 到 `liburma.so`；加载/初始化失败时打印 `Init urma backend failed` 并返回 -1。

#### 2.2.5 `conn` — 并发 UBSocket 异步建链性能测试

- **行为**：通过 UBSocket 公开 C API（`ubsocket_init`/`ubsocket_socket`/`ubsocket_connect`/`ubsocket_listen`/`ubsocket_accept`/`ubsocket_epoll_*`/`ubsocket_getsockopt`/`ubsocket_close`）端到端压测 UBSocket 全异步建链路径（UB 模式在 `ubsocket_init()` 前强制写入 `UBS_CONNECTS_MODE=full_async` 覆盖外部环境变量）。
- **Client 并发模型**：起 `thread-count` 个并发 client 线程（线程创建失败时安全中止起跑屏障并回收已建线程，不触发 `noexcept` 终止），每个线程各自持有 1 个独立 `ubsocket_epoll` 并发起 1 条非阻塞连接（即 1 线程 = 1 epoll + 1 连接，总连接数 = `thread-count`）。所有线程通过起跑屏障同步发起，单独统计“经 epoll 异步完成”与“立即（同步）完成”的连接数，校验 `ubsocket_getsockopt(SO_ERROR) == 0` 且 UB 模式下 `SOL_UB/UBS_OPT_PROTOCOL == URMA`（检测并禁止静默降级 TCP）；UB 模式固定要求所有目标连接都必须经异步 epoll 完成且协议为 URMA（发生同步回退直接判失败），`--protocol=tcp` 对照组允许立即完成；全部连接落定后再统一批量 `ubsocket_close`。
- **Server 并发模型**：单 `ubsocket_epoll` 驱动非阻塞 `listen_fd`（先注册 epoll 再 `accept`，满足异步 `accept` 唤醒要求），每次唤醒循环排空 `ubsocket_accept` 直到 `EAGAIN`（单连接瞬态错误继续重试，遇到 `EMFILE` 等持续性错误打印 errno 与汇总后非零退出，避免水平触发空转刷日志）；新连接在成功注册进 epoll 后再统一累计 `total_accepted` 与协议计数（注册失败单独计入 `register_failed`），并监听对端关闭自动回收；响应 `SIGINT`/`SIGTERM` 优雅清理全部活跃 fd 并输出统计。
- `--device-name` 和 `--device-eid-index`（`int64`，0–256）为可选参数：传入时在 `ubsocket_init()` 前透传写入 `UBS_DEV_NAME` / `UBS_DEV_EID_INDEX`（CLI 优先覆盖环境变量）；不传则沿用外部环境变量或默认自动发现多设备。`--protocol=urma_rtp` 仍是 `ub` 的别名。
- **输出**：`Protocol`、`Client threads`、`Target connections`、`Settled connections`、`Established (URMA/TCP)`（细分 `via epoll (async)` 与 `immediate (sync)`）、`TCP fallback`、`Failed`、`Timed out`、`Wall time`、`Connect rate`（`conn/s`）以及单连接 `Total/Avg/Min/P50/P99/Max latency`（`us`）。
- **适用**：端到端验证 UBSocket `full_async` 全异步建链功能、检测同步回退与静默降级 TCP、评估多线程并发异步建链速率与尾时延。

#### 2.2.6 `-h` — 帮助信息

- **触发方式**：`golden -h`（`argv[1]` 直接为 `-h`）、`golden <sub-cmd> -h`（查看某子命令参数，要求恰好 3 个参数）、`golden`（无参数，parser 将子命令名置为 `-h`，直接输出总览）、`golden <未知子命令>`（打印 `Invalid sub command` 后回落至 `-h`）。
- **总览输出**：`Supported sub commands:` 列出 `cmds[]` 中的全部子命令与一句话说明；`Supported options:` 列出 `-v`（print version）与 `-h`（print help tips）。
- **子命令输出**：该子命令的用法、参数表（名称/类型/是否必选/默认值/说明）与使用示例；参数校验失败时同样打印该帮助，随后返回非 0。
- **退出码**：总览与 `-h` 查看帮助返回 0；参数校验失败返回 (-1)。

#### 2.2.7 `-v` — 版本信息

- **实现形态**：与 `-h` 一样是**内建子命令**（`SUB_CMD_MINUS_V`，`golden_cmd_version.h`），main 无任何特判。
- **触发方式**：仅 `golden -v`（`argv[1]` 为 `-v`）；不支持 `--version`，也不支持与其他子命令组合。
- **输出**：`UBS_LIB_VERSION_FULL` 去掉 `library ` 前缀后的完整版本串，单行打印。
- **用途**：确认当前二进制链接的 libubsocket 版本，核对其与部署的 liburma 是否兼容；版本串与 1.2 中"仅要求接口兼容、不约束版本编号"的约束配合使用。
- **退出码**：恒为 0，不执行任何子命令初始化。

### 2.3 能力矩阵

| 能力                             | `pp` | `pp-epoll` | `data`     | `show` | `conn`                |
| ------------------------------ | ---- | ---------- | ---------- | ------ | --------------------- |
| 纯 TCP（无 UB 硬件）                 | 支持   | 支持         | 支持         | 不适用    | 支持 TCP 对照（仍需可初始化 UBSocket 环境） |
| UB 传输（`ub`，映射 `UBS_PROTOCOL_UB_RM_RTP`） | 支持   | 支持         | 支持         | 不适用    | 支持（兼容 `urma_rtp`） |
| 阻塞 I/O                         | 是    | 否          | 否          | 不适用    | 否                    |
| 非阻塞 + EPOLLET                  | 否    | 是          | 是          | 不适用    | 是                    |
| 消息完整性校验                        | 仅长度  | 内容比对       | CRC32 + 序号 | 不适用    | 不适用（仅建链 + 协议校验） |
| 性能统计                           | 总耗时  | 总耗时        | 吞吐/耗时      | 不适用    | 墙钟/速率/P50/P99/Max |
| 多连接                            | 否（单连接） | 否（单连接）     | server 多连接 | 不适用    | 是（client ≤1024，server 多连接常驻） |

### 2.4 参数总表

参数名的宏定义集中在 `golden_common.h`，避免字符串散落。

| 参数                 | 类型    | 适用子命令                          | 约束                                         | 说明                     |
| ------------------ | ----- | ------------------------------ | ------------------------------------------ | ---------------------- |
| `role`             | enum  | `pp`/`pp-epoll`/`data`/`conn`  | 必选，`client\|server`                        | 角色                     |
| `protocol`         | enum  | `pp`/`pp-epoll`/`data`/`conn`  | 见各子命令                                      | 传输协议，大小写不敏感            |
| `ip`               | str   | `pp`/`pp-epoll`/`data`/`conn`  | `pp`/`pp-epoll`/`conn` 必选；`data` 仅 client  | 监听或对端 IPv4             |
| `port`             | int64 | 全部通信类子命令                       | 必选，10000–65535，默认 10001                    | 端口                     |
| `msg-count`        | int64 | `data`                         | 1–100000，默认 100                            | 消息条数（仅 client 生效）      |
| `msg-size`         | int64 | `data`                         | 1–1048576，默认 1024                          | 单条消息体大小（仅 client 生效）   |
| `qps`              | int64 | `data`                         | 0–100000，默认 0                              | 发送限速，0=不限（仅 client 生效） |
| `device-type`      | enum  | `show`                         | 必选，`ub`                                    | 设备类型                   |
| `device-name`      | str   | `show`/`conn`                  | 可选 | `show` 按子串过滤，`conn` 透传写入 `UBS_DEV_NAME`（CLI 优先） |
| `device-detail`    | enum  | `show`                         | `short\|whole`，默认 `short`                  | 输出详细程度                 |
| `device-eid-index` | int64 | `conn`                         | 可选，0–256，可单独传入 | 透传写入 `UBS_DEV_EID_INDEX`（CLI 优先，配合设备名生效） |
| `thread-count`     | int64 | `conn`                         | 1–1024，默认 1                                | 并发 client 线程数，每线程 1 个 epoll + 1 条连接（client 生效） |

`-h` 与 `-v` 不参与 `ParamRuleMap`：`-h` 作为 `argv[1]` 或第三个参数被识别；`-v` 与其他子命令一样按名字查表、`Execute()`，二者都不作为其他子命令的参数声明。

***

## 3. 使用说明

> 构建、部署、命令行解析规则与各子命令的典型运行方式，统一维护在
> [UBSocket Golden 编译与验证手册](./UBSOCKET-GOLDEN-VERIFY-GUIDE.ch.md)，本文档不再重复具体命令，
> 仅保留与设计相关的约束。

- **运行时依赖**：`libubsocket.so` + `liburma.so`（urma 后端，dlopen 加载），无需 `libumq.so`；UBSocket 已切换为 urma 单一后端（`BUILD_URMA_DLOPEN_BACKEND=ON`），不再依赖 UMQ。
- **构建约束**：CMake release 下 `core/urma` 符号未导出会导致 golden 链接失败，须用 debug / coverage 构建（Bazel 静态链接不受影响），成因见 [5.10.1](#5101-已知缺陷release-构建下-golden-链接失败)。
- **参数与帮助**：完整参数表见 [§2.4 参数总表](#24-参数总表)，`-h`/`-v` 等命令行为见验证手册。

***

## 4. 软件架构

### 4.1 软件分层架构

```
+--------------------------------------------------------------+        +-----------------+
|                       golden.cpp (main)                      |        |   公共能力 util  |
|  1. RegisterAll() 按类型登记各子命令                          |        |                 |
|  2. CmdParser 解析 argc/argv -> 子命令名 + ParamMap           | 依赖    |  参数模型        |
|  3. Create(name, params) 查表并实例化 (-v / -h 同样在案)      |------> |  名称宏          |
|  4. not found -> fallback "-h"                               |        |  日志            |
|  5. 设置 GOLDEN_LOG_LEVEL（默认 3）                           | 依赖    |  时间时戳        |
|  6. Create(name, params) -> sub_cmd->Execute()               |------> | 协议映射         |
+-----------------------------+--------------------------------+        |  CRC32          |
                              |                                         |   ...           |
        +---------------------+---------------------+                   |                 |
        |                     |                     |                   |                 |
        v                     v                     v                   |  被 main、框架   |
+----------------+   +----------------+   +----------------+            |  与各子命令共享   |
|  SubCommand    |   |  SubCommand    |   |  SubCommand    |  依赖      |  自身不依赖 URMA  |
| PP/PP-Ep/Conn  |   |   Data (data)  |   |  Show (show)   |------->    |                 |
+--------+-------+   +--------+-------+   +--------+-------+            +------------------+
         |                    |                    |
         v                    v                    v
+----------------+   +----------------+   +----------------+
| PP / Epoll /   |   | DataClient /   |   | UrmaDevice     |
| ConnClient/Srv |   | DataServer     |   | 枚举直连       |
+--------+-------+   +--------+-------+   +--------+-------+
         |                    |                    |
         +----------+---------+                    |
                    v                              |
+-------------------------------------+            |
| UBSocket 公开 API（ubsocket_*）      |            |
| socket/bind/listen/accept/connect/  |            |
| readv/writev/getsockopt/epoll_*     |            |
+------------------+------------------+            |
                   |                               |
                   +---------------+---------------+   南向依赖
                                   v
+--------------------------------------------------------------------------+
| URMA 后端                                                                |
|   core/urma：UrmaDevice / UrmaContext / Jfc / Jfs / Jfr / Jetty          |
|   under_api/urma：dl_urma_api.h（运行时 dlopen liburma.so）               |
+--------------------------------------------------------------------------+
```

图中两条南向路径：

1. **UBSocket 公开 API**：`pp`/`pp-epoll`/`data`/`conn` 全部经 `ubsocket_*` 公开 API 落到 URMA 后端（或 TCP）；
2. **URMA 直连**：仅 `show` 直接枚举 `UrmaDevice`，经 `under_api/urma` 的 `dlopen` 封装访问 `liburma.so`。

公共能力层（`golden_common.h`/`golden_log.h`/`golden_func.h`/`golden_crc.h`）只依赖标准库与 UBSocket 公开头文件，**不直接依赖 URMA**。

模块分层与依赖方向（与 4.4 的单层文件划分一一对应）：

| 层       | 文件                                                                                                                                    | 职责                           | 依赖                                             |
| ------- | ------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------- | ---------------------------------------------- |
| main    | `golden.cpp`                                                                                                                          | 解析、日志级别、按名取工厂并执行                       | 框架层                                            |
| 公共框架    | `golden_cmd.h`、`golden_cmd.cpp`、`golden_cmd_parser.h`                                                                                 | 参数解析、`SubCommand` 生命周期、注册表   | 公共 util                                        |
| 公共 util | `golden_common.h`、`golden_log.h`、`golden_func.h`、`golden_crc.h`                                              | 参数模型、日志、字符串/时间/协议映射、CRC32 | 标准库 + UBSocket 公开头文件（不依赖 URMA）                   |
| 子命令     | `golden_cmd_help.h`、`golden_cmd_version.h`、`golden_cmd_pingpong.*`、`golden_cmd_pingpong_epoll.*`、`golden_cmd_data.*`、`golden_cmd_show.*`、`golden_cmd_connecting.*` | 各子命令业务实现                     | 框架层 + util + UBSocket API；仅 `show` 另南向依赖 URMA |

依赖方向严格单向：main → 框架层 → util；子命令可依赖框架层与 util，反之不允许。框架层不承载业务逻辑（`golden_cmd.cpp` 的 `RegisterAll()` 只按类型登记子命令）。client 与 server 必须共存于同一二进制，用 `--role` 切换，避免两个程序版本与参数漂移。

### 4.2 命令分发机制

采用**工厂注册表**而非 `switch/if-else` 分发：`golden_cmd.cpp` 的 `RegisterAll()` 在启动时以**子命令类型**为模板参数登记，注册表按需实例化对象；main 只按名字取出创建函数并调用。

```
sub_commands_ : map<string, SubCommandCreateFunc>   // 注册名 -> 创建函数
SubCommandCreateFunc = SubCommand *(*)(const std::string &, const ParamMap &)
template <typename T> RegisterSubCommand(name)      // 由框架实例化 new T(name, params)
```

| 环节     | 实现                                                                                                     |
| ------ | ------------------------------------------------------------------------------------------------------ |
| 注册     | main 开头调用 `SubCommandRegistry::Instance().RegisterAll()`，其中逐条 `RegisterSubCommand<SubCommandXxx>(SUB_CMD_XXX)`；模板内部生成无捕获 lambda 转函数指针，子命令自身不写创建函数 |
| 注册防护   | 空函数、空名、重复注册只记日志，不覆盖已有项                                                                                |
| 对象生命周期 | `Create(name, params)` 查表后直接实例化对象；进程执行完即退出，不做显式释放                                        |
| 查找与创建  | `Create(name, params)` 一次完成"查表 + 实例化"，未命中返回 `nullptr`；创建函数不对外暴露                                   |
| 参数注入   | 参数在创建时经构造函数传入对象（`SubCommand(name, params)`），`Execute()` 不再接收参数                                         |
| 版本子命令  | `-v` 以 `SUB_CMD_MINUS_V` 注册，输出集中在 `DoExecute()`，main 无特判分支                                                |
| 未命中回落  | `Create` 返回 `nullptr` → 打印 `Invalid sub command` → 再 `Create(SUB_CMD_MINUS_H, ...)` 展示帮助                              |

新增子命令需新增一对 `.h/.cpp`，并在 `RegisterAll()` 增加一行 `RegisterSubCommand<SubCommandXxx>(SUB_CMD_XXX)`。`cmds[]`（`golden_common.h`）仅用于帮助输出的子命令清单。

### 4.3 运行期对象结构

每个子命令的 client/server 都是**子命令类的内部/友元类**，持有子命令参数的引用，生命周期限定在一次 `DoExecute()` 内：

| 子命令        | 角色对象                          | 关键资源                                                            |
| ---------- | ----------------------------- | --------------------------------------------------------------- |
| `pp`       | `PPClient` / `PPServer`       | `fd_`、`client_fd_`；发送 iov 由 `AllocMsgBuf(usePool=false)` 堆分配提供 |
| `pp-epoll` | `EpollClient` / `EpollServer` | `fd_`/`client_fd_`、`epoll_fd_`                               |
| `data`     | `DataClient` / `DataServer`   | `sendBuf_`/`recvBuf_`、`acked_[]`、`clients_`（fd → `ClientState`） |
| `conn`     | `UbsocketConnClient` / `UbsocketConnServer` | 每 client 线程独立 `ubsocket_epoll` 与单连接槽位、server `active_fds_`（全部经 `ubsocket_*`） |
| `show`     | 无（`DoExecute` 内直连）            | `UrmaBackend` / `UrmaDevice` 全局设施                               |
| `-h`       | 无                           | 读取 `cmds[]` 打印子命令与选项列表                                      |

资源释放统一放在析构函数（RAII），异常路径通过提前 `return` 交回子命令对象，再由 main 的返回值反映结果。

### 4.4 目录结构

`tools/golden/` 采用**单层目录**：main、构建文件、公共框架、公共 util 与各子命令文件全部平铺在同一目录，通过文件名前缀与注释分区区分归属，不引入子目录。

```
src/ubsocket/tools/golden/
├── CMakeLists.txt                      # 【构建】GLOB 收集 *.cpp，链接 ubsocket_shared
├── golden.cpp                          # 【main】入口：解析、日志级别、按名取工厂并执行
│
├── golden_cmd.h                        # 【公共框架】SubCommand 基类 + SubCommandRegistry
├── golden_cmd.cpp                      # 【公共框架】RegisterAll 登记各子命令工厂 + 查表
├── golden_cmd_parser.h                 # 【公共框架】CmdParser
│
├── golden_common.h                     # 【公共 util】参数模型、名称宏、cmds[] 描述表
├── golden_log.h                        # 【公共 util】Log 单例 + LOG_DEBUG/LOG_INFO/LOG_ERROR
├── golden_func.h                       # 【公共 util】ProtocolFromString / Str* / TimeUs
├── golden_crc.h                        # 【公共 util】表驱动 CRC32
│
├── golden_cmd_help.h                   # 【子命令】help（注册名 "-h"），纯头文件实现
├── golden_cmd_version.h                # 【子命令】version（注册名 "-v"），纯头文件实现
├── golden_cmd_pingpong.h/.cpp          # 【子命令】pp（阻塞式 pingpong）
├── golden_cmd_pingpong_epoll.h/.cpp    # 【子命令】pp-epoll（非阻塞 epoll pingpong）
├── golden_cmd_data.h/.cpp              # 【子命令】data
├── golden_cmd_show.h/.cpp              # 【子命令】show
└── golden_cmd_connecting.h/.cpp        # 【子命令】conn
```

各文件的职责与新增规则：

| 归属       | 文件                                                                     | 规则                                                              |
| -------- | ---------------------------------------------------------------------- | --------------------------------------------------------------- |
| main     | `golden.cpp`                                                           | 全仓唯一含 `main()`，只做解析、日志级别、按名取工厂并执行，**不放业务逻辑**                    |
| 构建       | `CMakeLists.txt`                                                       | 用 `file(GLOB ...)` 收集同目录 `*.cpp`，新增源文件无需改脚本                      |
| 公共框架     | `golden_cmd.h`、`golden_cmd.cpp`、`golden_cmd_parser.h`                   | `golden_cmd.cpp` 的 `RegisterAll()` 是**唯一**引用子命令头文件的地方（按类型登记）；基类与解析器不感知具体子命令                    |
| 公共 util | `golden_common.h`、`golden_log.h`、`golden_func.h`、`golden_crc.h` | 只依赖标准库与 UBSocket 公开头文件，**不得依赖框架层或任何子命令头文件**                              |
| 子命令      | `golden_cmd_<sub>.h/.cpp`，`<sub>` 为文件名后缀                          | 一子命令一对文件，与 `SUB_CMD_<XXX>` 宏一一对应；只定义子命令类，不写创建函数                     |

文件名与子命令的对应关系：`pingpong` ↔ `pp`、`pingpong_epoll` ↔ `pp-epoll`、`data` ↔ `data`、`show` ↔ `show`、`connecting` ↔ `conn`、`help` ↔ `-h`、`version` ↔ `-v`。文件名是历史命名，与注册名不要求字符串一致。

约束：

1. **新增能力按归属落位**：通用能力并入 util 组（`golden_*.h`），框架能力并入框架组；新增子命令则**新增一对 `golden_cmd_<sub>.h/.cpp`**，不得把业务代码塞进框架或 util 文件。
2. **依赖单向**：子命令 → 框架 → util，反向引用一律禁止；util 之间不得形成环。
3. **单层不嵌套**：不引入子目录，避免与 `file(GLOB ...)` 的非递归收集方式冲突。
4. **构建无需改动**：新增的 `golden_cmd_<sub>.cpp` 放在同目录即被 GLOB 自动纳入编译。

***

## 5. 功能实现

### 5.1 cmd 框架实现

框架文件（`golden_cmd.h`、`golden_cmd.cpp`、`golden_cmd_parser.h`）承载三件事：参数模型（规则声明）、CLI 解析、子命令生命周期。三者共同构成子命令与框架之间的契约。

#### 5.1.1 参数模型（`golden_common.h`）

所有子命令参数只能在 `SetRules()` 中以 `ParamRuleMap` 声明，由框架统一解析与校验，子命令实现不直接读取 `argv`。

`Param` 结构体承载 4 种数据类型的规则，四种类型共享 `name/dataType/required/help`，规则数据放在三个并列匿名结构体中：

```cpp
struct Param {
    std::string name;
    ParamDataType dataType;
    bool required;
    struct { int64_t defaultValue, min, max, value; } int64Rule;
    struct { float   defaultValue, min, max, value; } floatRule;
    struct { std::string defaultValue, allEnum, value; } strRule;
    std::string help;
};
```

| 类型             | 转换                        | 校验                                    |
| -------------- | ------------------------- | ------------------------------------- |
| `PDT_INT64`    | `std::stoll`（异常即失败）       | 闭区间 `[min, max]`                       |
| `PDT_FLOAT`    | `std::stof`               | 闭区间 `[min, max]`                       |
| `PDT_STR`      | 直接赋值                      | 非空                                    |
| `PDT_STR_ENUM` | 赋值（统一转小写）                 | 在 `allEnum` 的 `\|` 分隔集合内，匹配方式为 `find(x)` |

`Param` 通过 3 个构造函数重载区分 int/float/str 规则，避免调用方写冗长的初始化代码；`ParamRuleMap` 为 `map<string, Param>`，遍历顺序稳定（帮助输出顺序稳定）。

`Param` 提供 4 个格式化方法，保证错误提示与帮助文本同源：

| 方法                                        | 用途         |
| ----------------------------------------- | ---------- |
| `RequiredError()`                         | 必选参数缺失     |
| `InvalidError()`                          | 转换失败或超出约束  |
| `HelpString()`                            | 帮助表一行的右侧说明 |
| `IsValueValid()` / `SetValueFromString()` | 校验与转换      |

#### 5.1.2 CLI 解析（`golden_cmd_parser.h`）

`CmdParser` 在构造时一次性完成解析：

```
argc <= 1                    -> sub_cmd_ = "help"
argc >= 2                    -> sub_cmd_ = argv[1]
argc == 3 && argv[2] == "-h" -> params_["-h"] = "" 并返回
argv[2..] 逐个处理：
    不以 "--" 开头        -> 忽略
    不含 '='              -> 忽略
    否则 params_[key] = value
```

设计取舍：非 `--key=value` 形式被**静默忽略**而非报错，保证脚本里混入无害参数时不致失败；代价是拼写错误的参数（如 `--protocal`）不会立即报错——但会在 `DoParamByRule()` 的"未知参数"阶段被捕获（因为该 key 不在规则表中，不会被 erase）。

#### 5.1.3 子命令生命周期（`golden_cmd.h`）

`SubCommand::Execute()` 是唯一入口，四步驱动：

```cpp
int SubCommand::Execute() noexcept
{
    SetRules();                     // 1. 子类声明规则与示例
    if (has("-h")) return DoPrintHelp();
    if (DoParamByRule() != 0) {     // 2. 校验 + 转换 + 剔除已匹配参数
        DoPrintHelp();
        return -1;
    }
    if (DoInitialize() != 0) {      // 3. 取参 + 必要初始化（如 ubsocket_init / urma backend）
        return -1;
    }
    return DoExecute();             // 4. 业务
}
```

`DoParamByRule()` 的关键语义：**校验通过的参数会从** **`params_`** **中删除**，循环结束后 `params_` 中残留的即为"该子命令不认识的参数"，统一报错。这保证了：

1. 参数校验与"未知参数"检测共用一次遍历；
2. 子类在 `DoInitialize()` 中通过 `param_rules_[NAME].xxxRule.value` 读取**已类型化的值**，不再接触字符串。

子命令可覆写 `DoParamByRule()` 追加**语义校验**（先调 `SubCommand::DoParamByRule()`，通过后再校验，如 `Func::IsValidIpv4()` 检查 `--ip`）；这类检查与"参数错误"同阶段，不会进入 `DoInitialize()` 的初始化动作。

返回值约定：`0` 成功；负值失败（多数直接返回 `-errno`）。main 原样返回该值作为进程退出码。

### 5.2 `help` 与 `-v` 实现

两者都不含业务逻辑：`help` 与 `version` 都是纯头文件实现的子命令（`golden_cmd_help.h` / `golden_cmd_version.h`），main 不做任何特判。

#### 5.2.1 `help`（`golden_cmd_help.h`）

- 以 `SUB_CMD_MINUS_H` 注册，逻辑全部内联在头文件（无对应 `.cpp`）：`SetRules()` 为空，`DoPrintHelp()` / `DoParamByRule()` / `DoInitialize()` 全部直接返回 0，输出集中在 `DoExecute()`。
- 总览输出遍历 `cmds[]`（`golden_common.h`）：

```cpp
printf("Supported sub commands:\n");
for (auto &item : cmds) {
    std::cout << "  " << std::left << std::setw(10) << item.name.c_str() << item.help_str.c_str() << std::endl;
}
printf("\nSupported options:\n");
// 固定输出 -v（print version）与 -h（print help tips）
```

- 三个 hook 返回 0 的设计意图：`help` 不能被参数规则或初始化阻断，永远只做打印。
- **子命令帮助**不走这里，而是基类 `SubCommand::DoPrintHelp()`：先打印 `Params for sub command '<name>':` 并逐行列出 `param_rules_`（`--<name>` + `HelpString()`），再打印 `Example:` 与子类登记的示例。`golden <sub-cmd> -h`、参数校验失败、未知参数三处都会落到同一实现，保证"报错即见用法"。

#### 5.2.2 `version`（`golden_cmd_version.h`）

与 `help` 同构：以 `SUB_CMD_MINUS_V` 注册，逻辑全部内联在头文件（无对应 `.cpp`），`SetRules()` / `DoPrintHelp()` / `DoParamByRule()` / `DoInitialize()` 全部直接返回，输出集中在 `DoExecute()`。

```cpp
int DoExecute() noexcept override
{
    const std::string library_prefix = "library ";
    std::string version = UBS_LIB_VERSION_FULL;
    if (version.compare(0, library_prefix.size(), library_prefix) == 0) {
        version.erase(0, library_prefix.size());
    }

    std::cout << version << std::endl;
    return 0;
}
```

- 与其他子命令共用同一套"查表 → 创建对象 → `Execute()`"路径，main 中无 `if (name == "-v")` 分支。
- `UBS_LIB_VERSION_FULL` 来自 `common/ubsocket_version.h`（由 CMake `configure_file` 生成），与 `UBSOCKET_VERSION` 同源。
- 去掉 `library ` 前缀是因为该宏面向 `ldd` 风格的完整描述串，命令行只需版本号本身。

### 5.3 `pp` 实现

`pp` 是阻塞式实现：socket 保持默认阻塞语义，收发直接靠 `writev/readv` 加退避重试。非阻塞 epoll 版本由独立子命令 `pp-epoll` 承担（见 5.4）。

#### 5.3.1 时序

**client**：

```
ubsocket_socket(AF_INET, SOCK_STREAM, 0)
  -> ubsocket_connect()                 // 同步
  -> ubsocket_epoll_create(1MB) + EPOLL_CTL_ADD(EPOLLOUT|EPOLLET)   // 不 wait
  -> send_iov.iov_base = AllocMsgBuf(4, /*usePool=*/false)       // "ping" (pp 小包走堆分配)
  -> loop 10 次:
       writev(ping)  --EAGAIN--> usleep(1ms) 后重发
       readv(pong)   --EAGAIN/EINTR--> sleep(1s) 后重读
  -> 打印轮次与总耗时
```

**server**：

```
ubsocket_socket -> setsockopt(REUSEADDR|REUSEPORT) -> bind -> listen(3)
  -> accept()                           // 单连接，阻塞
  -> epoll_create + EPOLL_CTL_ADD(client_fd, EPOLLOUT|EPOLLET)      // 不 wait
  -> send_iov.iov_base = AllocMsgBuf(4, /*usePool=*/false)       // "pong" (pp 小包走堆分配)
  -> loop 10 次: readv(ping) -> writev(pong)
```

实现要点：

| 点                         | 说明                                         |
| ------------------------- | ------------------------------------------ |
| `AllocMsgBuf`/`FreeMsgBuf` | pp 消息用 `usePool=false` 走堆分配（小包 inline 不需要池化）；`data` 用池化优先（`ubsocket_iobuf_allocate` + 块头构造 `Block`），符合 writev 零拷贝前置条件，池不可用回退 malloc；>64KB 载荷由 `PooledIovChain` 拆多个池化块零拷贝下发（与 brpc 多 BlockRef 打包一致） |
| EAGAIN 语义                 | 视为"暂时不可用"，退避后重试；不视为错误                      |
| 校验强度                      | 只比较长度是否等于 4，**不比对内容**；内容比对由 `pp-epoll` 承担 |
| 轮次固定                      | `loop_times = 10` 硬编码，不可配置                 |

### 5.4 `pp-epoll` 实现

`pp-epoll` 与 `pp` 的角色语义、消息内容（`"ping"`/`"pong"`，各 4 字节）、轮次（10 轮）完全一致，差异仅在**事件驱动方式**：`fcntl(O_NONBLOCK)` + `EPOLLET`，全部收发由 `epoll_wait` 驱动。

#### 5.4.1 client 状态机

```
状态变量: connected, wait_pong, recv_len, round
EPOLLERR|EPOLLHUP -> getsockopt(SO_ERROR) 打印并退出
EPOLLOUT:
    !connected -> getsockopt(SO_ERROR) 确认 -> connected=true
    connected && !wait_pong -> writev("ping")
EPOLLIN && wait_pong:
    循环 readv 直到 EAGAIN/累积 4 字节
    4 字节 != "pong" -> 报错退出
    round++；若 round < 10 立即写下一 ping（ET 下不会再来新的 EPOLLOUT）
```

#### 5.4.2 server 状态机

```
listen_fd EPOLLIN  -> accept -> SetNonBlocking -> EPOLL_CTL_ADD(EPOLLIN|EPOLLOUT|EPOLLET)
client_fd EPOLLIN  -> 循环 readv 累积 4 字节 -> 校验 "ping" -> writev("pong")
                      写失败且 EAGAIN -> pending_pong = true
client_fd EPOLLOUT && pending_pong -> 重试 writev("pong")
```

#### 5.4.3 设计要点

| 点               | 说明                                                                                |
| --------------- | --------------------------------------------------------------------------------- |
| 链式发送            | client 收到 pong 后**主动**发下一 ping，而不是等 EPOLLOUT——因为 socket 始终可写，ET 模式不会重复上报 EPOLLOUT |
| 部分读累积           | `recv_len` 支持一次事件内多次 `readv`，直到凑满 4 字节或 EAGAIN                                    |
| `SO_ERROR` 二次确认 | `connect` 的非阻塞完成只能通过 `SO_ERROR` 判定成败                                              |
| 超时策略            | client 超时=失败退出；server 超时=继续等待（允许 client 晚到）                                       |

#### 5.4.4 与 `pp` 的差异边界

| 维度 | `pp` | `pp-epoll` |
|------|--------------|-----------------|
| 连接建立 | `connect` 同步返回 | `EINPROGRESS` + `SO_ERROR` 确认 |
| 收发驱动 | 直接 `writev/readv` + 退避重试 | `epoll_wait` + `EPOLLET` 状态机 |
| 内容校验 | 仅长度 | 逐字节比对 `ping`/`pong` |
| epoll 实例 | 创建并注册但从不 `epoll_wait` | 实际驱动收发 |
| 适合场景 | 最快确认连通性 | 验证事件通知与非阻塞 errno |

### 5.5 `data` 实现

#### 5.5.1 消息帧与 UB 零拷贝机制

```
offset 0        4              8              12
+---------------+--------------+--------------+-------------------+
|  seq (uint32) | crc (uint32) | size(uint32) |  body (size B)    |
+---------------+--------------+--------------+-------------------+
```

- 全部字段按主机序 `memcpy` 读写（两端同构环境使用，工具不做跨端字节序转换）。
- `HEADER_SIZE = 12`；`MAX_MSG_SIZE = 1MB`；单条消息以 3 个头部 iovec + N 个池化载荷块 iovec 写出（≤64KB 单块，>64KB 由 `PooledIovChain` 拆块），零拷贝不额外拼包。
- 接收侧基于**累积缓冲 + memmove 压缩**：先凑齐 12 字节头部，再按头部 `size` 凑齐 body，处理完一条后把剩余字节前移。缓冲经 `AllocMsgBuf` 池化优先申请。
- **UB 大消息接收**：库侧 `readv` 恒带 `UBS_IO_FLAG_USE_BRPC_BLOCK`，大消息（PRE_WRITE）接收走 `ZeroCopyRead`，数据以内部 block 链返回而非拷贝到用户 iov；golden 经 `ReadvToContiguous` 用 8KB 池化锚点块 readv + 遍历链拷入连续解析缓冲，逐块 `DecRef` 归还池（issue #8 已修）。

**UB 零拷贝机制与根因（issue #8 沉淀）**：

- 库侧 `SocketBase::ReadV/WriteV` 恒带 `UBS_IO_FLAG_USE_BRPC_BLOCK`：PRE_WRITE 大消息 RX 走 `ZeroCopyRead`（`BlockCache::CutAndInsertAfter` 把数据链到调用方 iov[0] 所在池化块之后）；TX 走 `WriteZeroCopy`（`BuildBlockRefs` 逐 iov 用 `get_mini_block_head` 位掩码定位块头）。
- **伪块头陷阱**：调用方 iov[0] 若是堆/栈地址，位掩码得到伪块头——RX 数据链挂到伪块后读不到，且伪块地址会被写入 Block 元数据（内存破坏风险）；TX `get_local_target_seg` 为空返回 EINVAL。inline（WRITE_IN_BAND）小消息不经 `ZeroCopyRead`，数据直接拷入 iov，不受影响。
- **对策（golden 侧）**：RX `ReadvToContiguous` 用 8KB 池化锚点块当 iov[0]（位掩码取到真实块头），返回后遍历链拷入连续解析缓冲、逐块 `DecRef` 归还池；TX `PooledIovChain` 把载荷按 `kMaxPooledMsgBufSize` 拆多个 ≤64KB 池化块、每块一个 iov 一并 writev（与 brpc 多 BlockRef 打包一致）。

#### 5.5.2 TokenBucket 限速

```
rate_ == INT64_MAX  -> 不限速，TryAcquire 恒 true
RefillTokens(): tokens += elapsed_s * rate_，上限 = rate_
TryAcquire():   tokens >= 1 -> tokens -= 1, true；否则 false
WaitTimeUs():   1/rate 的微秒间隔减去已流逝时间
```

使用 `clock_gettime(CLOCK_MONOTONIC)`，不受系统时间跳变影响。

#### 5.5.3 client 滑动窗口

```
kWindowSize = 32
msgSent_       已发送条数（含未确认）
msgRecv_       连续确认前缀长度
outstanding_   = 已发送未确认数
acked_[seq]    按序确认位图
```

| 动作   | 逻辑                                                            |
| ---- | ------------------------------------------------------------- |
| 发送准入 | `msgSent_ < msgCount_ && outstanding_ < 32`                   |
| 发送   | `seq = msgSent_`；成功后 `msgSent_++`、`outstanding_++`            |
| 接收确认 | 解出 `seq` → `acked_[seq]=true`、`outstanding_--`；再前推 `msgRecv_` |
| 退出   | `msgRecv_ >= msgCount_`                                       |

窗口语义保证在途消息数受控，同时允许乱序回显（server 是逐条回显，实际通常有序）。

#### 5.5.4 client 事件循环

```
epoll_wait(1000ms)
  超时      -> 距上次活动 > 60s 则失败退出，否则继续
  EPOLLOUT  -> 未连接先确认连接；然后 while(窗口有空位) SendOneMessage
  EPOLLIN   -> 循环 readv 到 EAGAIN；每次读入后 ProcessRecvBuffer 消费完整消息
  EPOLLERR|EPOLLHUP -> 失败退出
```

`SendOneMessage` 遇 `EAGAIN` 直接返回 0（不推进 `msgSent_`），由下一次 EPOLLOUT 继续；遇 `qps>0` 且无 token 时 `usleep(WaitTimeUs)` 后返回。

#### 5.5.5 server 多连接管理

```
clients_ : unordered_map<int fd, ClientState>
ClientState { recvBuf, sendBuf, msgRecv, msgSent, errorCount,
              recvOffset, pendingSendSize, totalBytesRecv, totalBytesSent, timeStart }
```

| 事件                 | 处理                                                                                                           |
| ------------------ | ------------------------------------------------------------------------------------------------------------ |
| listen\_fd EPOLLIN | `accept`（EAGAIN 视为正常）→ `SetNonBlocking` → 分配 `32*(1MB+12)` 双缓冲 → `EPOLL_CTL_ADD(EPOLLIN\|EPOLLOUT\|EPOLLET)` |
| client EPOLLIN     | 循环 `readv` → `TrySendEcho`：解析完整消息、校验 CRC、拷贝到 `sendBuf`、置 `pendingSendSize`、立即尝试发                             |
| client EPOLLOUT    | `TrySendPending`：排空剩余未发送字节                                                                                   |
| ERR/HUP/读写失败       | `ResetClientState`：`EPOLL_CTL_DEL` + `close` + `free` + 打印该连接报告 + `erase`                                    |

**ET 修复点**：`TrySendEcho` 在 `pendingSendSize` 清零后继续处理缓冲区内下一条完整消息；`EPOLLIN` 处理函数内部即调用 `TrySendEcho`，不依赖新的 EPOLLOUT 事件（socket 一直可写，ET 下不会重复上报）。

**信号处理**：server 注册 `SIGINT/SIGTERM` → `g_quitFlag=1`，主循环退出后由析构清理所有连接。

#### 5.5.6 关键常量

| 常量                      | 值      | 含义                    |
| ----------------------- | ------ | --------------------- |
| `kWindowSize`           | 32     | 滑动窗口大小                |
| `HEADER_SIZE`           | 12     | 帧头长度                  |
| `MAX_MSG_SIZE`          | 1MB    | 单条消息上限                |
| `MAX_MSG_COUNT`         | 100000 | 消息条数上限                |
| `MAX_QPS`               | 100000 | QPS 上限                |
| `MAX_EVENTS`            | 16     | 单次 `epoll_wait` 最大事件数 |
| `defaultEpollTimeoutMs` | 1000   | `epoll_wait` 超时       |
| `defaultTimeoutMs`      | 60000  | client 无活动超时          |

### 5.6 `show` 实现

```
DoInitialize: 取参（device_type/device_name/device_detail），inet 无关，仅做日志
DoExecute:
    show_whole_info = (device_details_ == "whole")
    device_type_ == "ub" 分支:
        UrmaBackend::Instance().Init(true)     // 强制 dlopen 初始化
        UrmaDevice::Init()
        devices = UrmaDevice::AllDevices()     // map<string, DevicePtr>
        遍历并按 device_name_ 子串过滤（空串=全匹配）
        逐设备打印 ToString(show_whole_info, "  ", "\n")
        打印总数与过滤后数量
```

设计要点：

| 点     | 说明                                                             |
| ----- | -------------------------------------------------------------- |
| 过滤语义  | 空 `--device-name` 匹配全部；非空按 `std::string::find` 子串匹配            |
| 空设备跳过 | `device.second.Get()==nullptr` 时跳过，避免无效指针解引用                   |
| 输出与统计 | 打印的是 `devices.size()`（全部）与 `filtered_dev_count`（过滤后），两者都输出以免误导 |
| 无设备时  | 仍打印 `Total device count: 0`，不视为错误                              |

### 5.7 `conn` 实现

#### 5.7.1 初始化与参数兼容

`SubCommandConnecting::DoInitialize()` 统一通过 `InitUbsocket(effective_protocol_)` 初始化 UBSocket（不直接操作 `core/urma/` 或 `ubsocket_prof_init`）：

- `--protocol` 支持 `ub|tcp|urma_rtp`（默认 `ub`），`urma_rtp` 在初始化前归一为 `ub`，保证老脚本兼容；
- `--device-name` 和 `--device-eid-index`（`PDT_INT64`，0–256）均为可选参数：显式传入时在 `InitUbsocket()` 前通过 `setenv(..., 1)` 透传写入 `UBS_DEV_NAME` / `UBS_DEV_EID_INDEX`（CLI 优先覆盖外部环境变量，因 `UrmaSetting::LoadEnv()` 在 `ubsocket_init()` 内读取而生效）；未传时保持外部环境变量不变或默认自动发现。若生效了非空 `UBS_DEV_NAME`，打印实际生效的设备来源；若仅传 `--device-eid-index` 而无设备名，则提示其需配合 `--device-name` 或 `UBS_DEV_NAME`，库仍走自动发现。
- `DoInitialize()` 在 UB 模式下在 `InitUbsocket()` 前强制执行 `setenv("UBS_CONNECTS_MODE", "full_async", 1)` 覆盖外部环境变量（`GlobalSetting::LoadEnv()` 在 `ubsocket_init()` 内加载，与 bRPC `SetUBSocketEnv()` 时序一致）；内部建链 poll 线程池仍由 `UBS_CONNECTS_POLL_THREAD_NUM`（默认 `1`）控制，`--thread-count` 不再覆写 `GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM`。工具不为库侧缓冲池参数（如 `UBS_CONN_SHARED_BUF_PAGE_COUNT`）做额外兜底，多卡环境下按需由使用者显式配置环境变量。

#### 5.7.2 Client 并发与异步建链流程（`UbsocketConnClient`）

1. **线程分配**：启动 `thread-count` 个并发 client 线程，每个线程创建 1 个独立 `ubsocket_epoll` 并负责 1 条连接（1 线程 = 1 epoll + 1 连接）。线程创建遇到 `std::system_error`（如 Pod PID 配额不足）或 `ubsocket_epoll_create1` 失败（如 `EMFILE` 撞到 `ulimit -n` 或 `fs.epoll.max_user_instances`）时捕获/记录错误、取消启动屏障、唤醒并 join 已启动线程后返回 `-1`。
2. **起跑屏障**：全部线程创建好 `epoll_fd` 后经条件变量同步释放并记录墙钟起点 `wall_start`。
3. **非阻塞建链与延迟注册**：每条连接依次 `ubsocket_socket(AF_SMC/AF_INET, SOCK_STREAM, 0)` → `SetNonBlocking(fd)` → `ubsocket_connect()`：
   - 返回 `-1` 且 `errno == EINPROGRESS`：以 `EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET` 注册进本线程的 `ubsocket_epoll`（`ev.data.fd = fd`），完成后计入 `via epoll (async)`；
   - 直接返回 `0`（如 TCP 回环快速完成，或 UB 模式下触发异常同步回退）：直接记录耗时、校验协议并计入 `immediate (sync)`；UB 模式下立即记录错误并判整轮失败。
4. **事件收割与协议校验**：`ubsocket_epoll_wait`（200ms 轮询切片）等待本线程的 1 条连接就绪：
   - 调用 `ubsocket_getsockopt(fd, SOL_SOCKET, SO_ERROR, ...)` 确认异步建链及 UB 握手无错（不直接调 libc `getsockopt`，避免 URMA `dup3(/dev/null)` 后返回 `ENOTSOCK`，同时可透出库内记录的建链失败原因）；实机验收结合 server 侧 `total_accepted`/`urma` 计数做双端对账，验证服务端实际接收连接数与协商协议；
   - UB 模式下继续调用 `ubsocket_getsockopt(fd, SOL_UB, UBS_OPT_PROTOCOL, &proto, &len)`（`sizeof(int)`）：`URMA` 计入成功，`TCP` 计入 `TCP fallback`（判定失败，防止静默降级被误算成功）；
   - 超时保护：单连接等待达 60s 上限触发超时，将连接标记为 `TIMEOUT`、摘除 epoll 并走 `ubsocket_close` 取消。
5. **保活屏障与批量释放**：全部线程的连接都落定后记录 `wall_end`，再统一 `ubsocket_close(fd)` 与 `close(epoll_fd)`，保证并发连接峰值真正保持至全部建链完成。

#### 5.7.3 Server 异步接收流程（`UbsocketConnServer`）

- 创建非阻塞 `listen_fd`，仅启用 `SO_REUSEADDR`。`ubsocket_listen` 的 backlog 取 `max(SOMAXCONN, 4096)`。
- 监听 `0.0.0.0` 时，建议的 client 命令显示 `--ip=<SERVER_IP>`，供用户填入可达地址。绑定具体 IP 时直接显示该 IP。示例省略可选设备参数（默认走自动发现）。
- 先将 `listen_fd` 以 `EPOLLIN` 注册进 `ubsocket_epoll`，再进入事件循环（满足异步 `accept` 查找 `listen_fd` 所属 epoll 的前提）；
- 每次 `listen_fd` 就绪时循环排空 `ubsocket_accept` 直至 `EAGAIN`/`EWOULDBLOCK`（单连接瞬态错误及同步/回退路径上报的 `ECONNRESET` 继续重试；`EMFILE`/`ENFILE` 等持续性错误打印 errno、输出汇总后立即返回非零，避免水平触发持续空转刷日志）；新连接先设非阻塞并注册 `EPOLLIN | EPOLLRDHUP | EPOLLET`，注册成功后统一累计 `total_accepted` 与协议计数（`urma`/`tcp`），注册失败单列为 `register_failed`；
- 监听已建链 fd 的 `EPOLLERR | EPOLLHUP | EPOLLRDHUP` 与 `EPOLLIN` EOF（通过 `ReadvToContiguous` 安全排空），及时 `EPOLL_CTL_DEL` + `ubsocket_close` 回收资源，支持多轮压测；
- 响应 `SIGINT`/`SIGTERM` 优雅退出，关闭全部活跃 fd、监听 fd 与 epoll fd 并打印汇总。

#### 5.7.4 输出格式与退出码

```
Connect performance summary:
  Protocol:                     ub (expect URMA)
  Client threads:               1024
  Target connections:           1024
  Settled connections:          1024
  Established (URMA):           1024
    - via epoll (async):        1024
    - immediate (sync):         0
  TCP fallback:                 0
  Failed:                       0
  Timed out:                    0
  Wall time:                    <us>
  Connect rate:                 <rate> conn/s
  Total latency:                <us>
  Avg / Min / P50 / P99 / Max latency (us)
```

所有时延基于 `std::chrono::steady_clock` 统计，不依赖 `ubsocket_prof_init` 或 `std::locale`。退出码口径：
- `ub`（强制 `full_async`）：要求 `via epoll (async) == Target connections`、`immediate (sync) == 0`、`TCP fallback == Failed == Timed out == 0` 才返回 0，否则返回 -1；
- `tcp` 对照组：要求 `Established (TCP) == Target connections` 且 `Failed == Timed out == 0` 返回 0。

### 5.8 日志与工具函数

**`golden_log.h`**：`Log` 单例，级别 0=DEBUG/1=INFO/2=NOTICE/3=WARN/4=ERROR，默认 3；输出格式 `<级别><YYYYMMDD HH:MM:SS.usec> <file>:<line>] [GOLDEN <func>] <msg>`，直接写 stdout。宏 `LOG_DEBUG/LOG_INFO/LOG_ERROR` 通过 `LEVEL >= 当前级别` 短路，避免无谓的流拼接开销。

**`golden_func.h`**：

| 函数                                                 | 用途                                  | <br />                                                                                                                                                                        |
| -------------------------------------------------- | ----------------------------------- | :---------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ProtocolFromString()`                             | \`                                  | `分隔的协议串 →`allowed\_protocol    ` bitmask；`tcp→UBS\_PROTOCOL\_TCP`、`ub→UBS\_PROTOCOL\_UB\_RM\_RTP`；未识别项**忽略**（返回 0 表示无可用协议） |
| `StrTrim/StrSplit/StrLowerCase/StrLowerCaseDirect` | 字符串处理，`StrSplit` 去空段并返回 `set`（天然去重） | <br />                                                                                                                                                                        |
| `BoolFromStr()`                                    | `"true"` → true（其余 false）           | <br />                                                                                                                                                                        |
| `IsValidIpv4()`                                    | `inet_pton(AF_INET)` 严格校验 IPv4 字面量（整串匹配，`1.2.3`/`256.1.1.1`/`::1` 均非法） | <br />                                                                                                                                                                        |
| `SocketDomain()` / `AsSockaddr()`                  | 协议到 `AF_SMC`/`AF_INET` 映射，及 `sockaddr_in*` 到 `sockaddr*` 安全类型转换 | <br />                                                                                                                                                                        |
| `TimeUs()`                                         | `gettimeofday()` 微秒，用于总耗时统计         | <br />                                                                                                                                                                        |

**`golden_crc.h`**：标准 CRC-32（多项式 `0xEDB88320` 反射查表），256 项静态表，初值 `0xFFFFFFFF`，末尾取反。表为函数内 `static`，首调初始化后零开销。

### 5.9 扩展指南

**新增子命令**（在 `tools/golden/` 下新增一对文件，不新建目录）：

1. `golden_common.h` 增加 `#define SUB_CMD_XXX "xxx"`，并在 `cmds[]` 增加描述项（帮助输出用）。
2. 新增一对 `golden_cmd_<sub>.h/.cpp`——`<sub>` 为文件名后缀（如子命令 `new-feat` → 文件 `golden_cmd_new_feat.h/.cpp`）；类内继承 `SubCommand`，实现 `SetRules()`、`DoInitialize()`、`DoExecute()`。
3. 在 `golden_cmd.cpp` 的 `RegisterAll()` 中增加一行：

```cpp
RegisterSubCommand<SubCommandXxx>(SUB_CMD_XXX);
```

4. 无需修改 `CMakeLists.txt`（`file(GLOB ...)` 自动收集同目录源文件）。

命名自检：新增文件必须平铺在 `tools/golden/` 下，不放业务文件到其他目录；文件名后缀与 `SUB_CMD_<XXX>` 语义一一对应（历史命名如 `pingpong` ↔ `pp` 可保留）。

**新增参数类型**：在 `ParamDataType` 加枚举 → `Param` 加规则结构 → 实现 `SetXxxValueFromString()`/`IsXxxValueValid()` → 在 `SetValueFromString()`/`IsValueValid()`/`RequiredError()`/`InvalidError()`/`HelpString()` 的 `switch` 中补分支。

**新增协议**：在 `Func::ProtocolFromString()` 增加分支，并同步更新相关子命令 `SetRules()` 中 `protocol` 的枚举串（`pp`/`pp-epoll`/`data`/`conn` 四处）。

### 5.10 已知限制

以下为当前实现的客观行为，使用时需知晓（不改变设计目标，仅记录现状）：

| 项                | 说明                                                                                                                                                    |
| ---------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------- |
| `data` 服务端参数     | `msg-count/msg-size/qps` 在 server 角色下不做使用限制，取默认值参与校验即可；`--ip` 在 server 角色下传值会报错 |
| `data` 服务端内存     | 每连接按 `32 * (1MB + 12)` 分配 recv/send 双缓冲（约 64MB/连接），多连接时内存占用显著                                                                                         |
| UB 大消息接收 | `data` UB 大消息（> inline 阈值）发送经 `PooledIovChain` 池化零拷贝（每条消息独立块/拆块）；接收侧 `readv` 走 block 链返回，golden 用 `ReadvToContiguous` 池化锚点+链收集消费（issue #8 已修，实机验证 CRC=0） |
| UB 接收锚点开销 | 每次接收 readv 分配/释放一个 8KB 池化锚点块（`kRecvAnchorSize`），属每消息固定开销；验证工具优先正确性，未做每连接常驻复用 |
| 发送拆块上限 | `SendMessageChain` 固定 `3+32` 个 iov，对应载荷上限 32×64KB ≈ 2MB，覆盖 `MAX_MSG_SIZE = 1MB`；超限报 E2BIG |
| 接收截断 | `ReadvToContiguous` 在链总长超过剩余解析缓冲时只拷 `dstCap` 字节并丢弃其余（链块已 `DecRef`）；窗口缓冲（32×单条）正常足够，极端在途需按消息边界判断短读 |
| 回显部分发送 | `TrySendPending` 按 `echoTotal - pendingSendSize` 在块链中定位剩余段发送（修正了原实现部分发送后偏移不推进的 bug） |
| 块所有权 | client 发送链在 writev 返回后析构释放（库侧已 IncRef，`DecRef` 只释放本地初始引用，最终由 ack 路径释放）；server 回显链整条发完后 `Reset`；与 brpc TLS 块链常驻复用不同，golden 每条消息新建链 |
| `data` 吞吐统计      | `Mbps` 按累计发送字节/总耗时估算，含建链与限速等待时间，非纯链路带宽                                                                                                                |
| `data` 写重试       | `HandleEpollOut` 在 `SendOneMessage` 因 `EAGAIN` 返回 0 时会立即再次进入循环，极端情况下表现为忙等                                                                             |
| `pp` 轮次          | 固定 10 次，不可配置                                                                                                                                          |
| `pp` 的 epoll     | 创建并注册 `EPOLLOUT|EPOLLET` 但从不 `epoll_wait`，不影响收发语义（收发由阻塞 `readv/writev` 驱动） |
| `pp-epoll`       | 非阻塞 ET 状态机，事件丢发会直接表现为超时退出；`epoll_wait` 超时固定 1000ms，不可配置 |
| `data` server 报告 | `Messages sent` 统计的是 `writev` 成功次数而非消息条数（部分写会被计多次）                                                                                                    |
| 字节序              | 帧头按主机序处理，仅适用于同构环境                                                                                                                                     |
| Bazel            | 提供 `//src:golden` 目标（`src/BUILD.bazel`），产物 `bazel-bin/src/golden`                                                                                  |

#### 5.10.1 已知缺陷：release 构建下 golden 链接失败

**现象**

release 配置构建 golden 时，链接器报 `undefined reference to ock::ubs::urma::UrmaBackend::...`、`UrmaDevice::AllDevices()` 等未定义符号；debug / coverage 构建正常。

**根因**

1. golden 通过父目录 `include_directories(${UBSOCKET_BASE_DIR}/csrc ...)` 拿到库内部头，其中 `show` 直接以普通 C++ 调用方式使用 `core/urma` 的类（`UrmaBackend`/`UrmaDevice`）；`conn` 已重写为仅使用公开 `ubsocket_*` C API，不再直接依赖 `core/urma`。
2. release 构建为库加上 `-fvisibility=hidden -fvisibility-inlines-hidden`，唯一的导出手段是源码中的 `UBS_API`；而 `UBS_API` 只用于 `ubsocket.cpp` / `ubsocket_sock.cpp` / `ubsocket_epoll.cpp` 的 C API，`core/urma` 的类一处都没有。
3. 仓库没有 version script / 导出列表，因此 release 下 `libubsocket.so` 的动态符号表中不存在这些类的符号，隐式链接（`-lubsocket`）必然失败。

**影响范围**

- 仅影响 `golden` 可执行文件的链接；`libubsocket.so` 自身及只用公开 C API 的消费者不受影响。
- 与 `golden` 的 `#ifdef` 守卫、`-O0` 编译选项无关，是既有问题，不是近期重构引入。
- debug / coverage 构建不加隐藏可见性，符号默认导出，因此可正常链接运行；这也是该问题长期未暴露的原因。

**临时规避**

- 使用 debug 或 coverage 配置构建 golden（本轮开发即采用该方式）。
- 如需 release 产物，可临时在 `core/urma` 中为实际用到的类/方法补 `UBS_API` 后构建。

**修复方向（后续）**

1. 最小改动：给 `show` 实际引用的少量类和成员加 `UBS_API`（`UrmaBackend::Instance/Init`、`UrmaDevice::Init/AllDevices/ToString` 等）。
2. 架构方案：把 `core/urma` + `under_api/urma` 拆为独立的 `libubsocket_urma.so` 并导出符号，`libubsocket` 与 `golden` 共用同一份实现，避免双份 dlopen 状态。
3. 公开 API 方案：在 `include/ubsocket.h` 增加只读设备枚举 C API（如 `ubsocket_get_device_list` / `ubsocket_free_device_list`），`show` 改走公开 API，彻底消除对 `core/urma` 的直接依赖。


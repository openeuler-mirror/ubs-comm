# UBSocket Golden 编译与验证手册

> 适用：`golden` 工具（`src/ubsocket/tools/golden/`）全功能验证
> 目标环境：**有 urma 设备支持**的机器（openEuler aarch64，liburma.so + urma 设备；编译期不依赖 umdk-urma 头文件）
> 关联设计文档：[UBSocket Golden 设计文档](./UBSOCKET-GOLDEN-DESIGN.md)

## 1. 编译 golden

### 1.1 前置依赖

| 依赖 | 说明 |
|------|------|
| libboundscheck | **非 golden 构建/运行必需**（2026-11-12 实测未安装仍成功构建且全量用例通过；仅当链接 libubsocket 报 boundscheck 相关未定义符号时需安装） |
| liburma.so | **运行时** dlopen 加载（编译期不依赖系统 urma 头文件，`urma_types.h`/`urma_opcode.h` 已在仓内 `csrc/under_api/urma/` vendored） |
| liburma-udma.so | 可选，运行时 dlopen 预加载（缺失仅告警 `Preload liburma-udma failed`，不影响功能） |

### 1.2 CMake 编译（推荐）

```bash
# 仓库根目录
cmake -S src/ubsocket -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_URMA_DLOPEN_BACKEND=ON
cmake --build build -j"$(nproc)" --target golden
```

**产物**：`src/ubsocket/build/tools/golden/golden`
**配套库**：`src/ubsocket/build/csrc/libubsocket.so`（golden 的 NEEDED 动态依赖）。`libubsocket.a` **不随 `--target golden` 产生**，如需静态库请另行构建对应 target。

> ⚠️ **务必使用 Debug 构建**（推荐命令已带 `-DCMAKE_BUILD_TYPE=Debug`）：release 下 `core/urma` 符号未导出，链接报 `undefined reference to ock::ubs::urma::...`。coverage 构建亦可。成因与影响范围见 [设计文档 5.10.1](./UBSOCKET-GOLDEN-DESIGN.md#5101-已知缺陷release-构建下-golden-链接失败)。

UBSocket 已切换为 **urma 单一后端**（`BUILD_URMA_DLOPEN_BACKEND` 必须为 ON），不再依赖 UMQ，正常 CMake 构建**无需** `UMQ_BUILD`。

> 历史脚本 `build/build_ubsocket.sh` 仍保留 `UMQ_BUILD=on` 强制检查（待清理）；若改用该脚本，需临时带上：`UMQ_BUILD=on UBSOCKET_BUILD=on bash build/build_ubsocket.sh`。

**构建要点**

| 项 | 说明 |
|------|------|
| 链接 | `target_link_libraries(golden PUBLIC ubsocket_shared)` |
| 编译选项 | `-g -O0`（工具自身不做优化，避免干扰被测路径的观测） |
| 源文件收集 | `file(GLOB ... tools/golden/*.cpp)`（单层目录；新增 `.cpp` 后需重跑 cmake） |
| 运行期依赖 | `libubsocket.so` + `liburma.so`（urma 后端，dlopen 加载）；无需 `libumq.so` |

`pp`/`pp-epoll`/`data`/`show`/`conn` 均直接编译、无独立条件编译开关。

### 1.3 Bazel 编译（可选，静态链接不受 release 缺陷影响）

```bash
bazel build -c opt //src:golden
# 产物: bazel-bin/src/golden
```

> 目标 `//src:golden` 由 `src/BUILD.bazel` 定义，依赖 `//src:ubsocket`（`cc_library`），源码静态链接进可执行文件，因此不受 §1.2 的 release 动态符号未导出问题影响。

### 1.4 出包/部署 libubsocket.so（golden 动态依赖）

golden 的 RPATH 硬编码为**构建目录绝对路径**，换机器/删 build 目录后需手动定位 `libubsocket.so`：

```bash
# 方式一：LD_LIBRARY_PATH（最常用）
export LD_LIBRARY_PATH=<libubsocket目录>:/<liburma目录>:$LD_LIBRARY_PATH
# 方式二：拷贝到系统库目录
sudo cp build/csrc/libubsocket.so /usr/lib64/
sudo ldconfig
```

运行期需要两个库都可用：`libubsocket.so`（NEEDED）+ `liburma.so`（dlopen）。

## 2. 验证前自检

```bash
# 确认 golden 能找到 libubsocket.so
ldd src/ubsocket/build/tools/golden/golden | grep ubsocket

# 确认 urma 设备可见（底层库自带工具）
urma_admin show               # 概览（可能只显示 bonding 设备一行）
urma_admin show --all --whole # 拿 conn 所需 eid index: 从 udmac* 设备的 eidN 标签取 N

# 快速冒烟：版本 + 帮助
./golden -v
./golden -h
```

## 3. 功能验证清单

### 3.1 CLI 层（无需 urma 设备，编译机即可验证）

**命令风格**（解析规则）

| 风格 | 说明 |
|------|------|
| 子命令位置 | 必须是第一个参数：`golden <sub-cmd> --key=value ...` |
| 参数格式 | 仅支持 `--key=value`；`--key value`、`-k value` 形式会被静默忽略 |
| 枚举大小写 | 不敏感，解析时统一转小写 |
| 子命令帮助 | `golden <sub-cmd> -h`（要求恰好 3 个参数） |
| 版本 | `golden -v`，输出去掉 `library ` 前缀的完整版本串 |
| 无参数 | parser 将子命令名置为 `-h`，直接输出帮助总览 |
| 未知参数 | 参数校验阶段报错并打印该子命令帮助，返回非 0 |

```bash
./golden -h                # 子命令与选项总览
./golden pp -h             # 查看 pp 的参数与示例
./golden -v                # 打印版本号
```

| # | 命令 | 预期结果 |
|---|------|----------|
| 1 | `golden -v` | 输出 `version: <ver>, build time: <date> <time>, commit: <hash>`，版本号与 `UBSOCKET_VERSION` 一致 |
| 2 | `golden -h` | 列出 5 个子命令 `pp/pp-epoll/data/show/conn` + 选项 `-v/-h` |
| 3 | `golden`（无参数） | 回落 `-h` 输出总览 |
| 4 | `golden nonexist` | 打印 `Invalid sub command` 后回落 `-h`，RC=0（回落帮助属正常路径；仅参数错误类用例才 RC=255） |
| 5 | `golden pp -h` | 打印 pp 参数表 + Example |
| 6 | `golden data -h` | 打印 data 参数表（含 msg-count/msg-size/qps 范围） |
| 7 | `golden show -h` | 打印 show 参数表 |
| 8 | `golden conn -h` | 打印 conn 参数表 |
| 9 | `golden pp`（缺必选） | 报 `param 'ip' is required` + 打印帮助，RC=255 |
| 10 | `golden pp --role=foo ...`（非法枚举） | 报 `invalid value for param 'role'`，RC=255 |
| 11 | `golden pp --role=client ... --foo=bar`（未知参数） | 报 `... the following param is not for it:` 换行后列出 `  --foo=bar`，RC=255 |
| 12 | `golden show --device-type=roce`（非法枚举） | 报 `invalid value for param 'device-type'`，RC=255 |
| 13 | `golden conn --role=client --ip=999.1.1.1 ...`（非法 IP） | 报 `Invalid param '--ip=...', which should be a valid IPv4 address`，RC=255 |
| 14 | `golden pp-epoll -h` | 打印 pp-epoll 参数表（与 pp 同参，`tcp\|ub`）+ Example |

### 3.2 `pp` — 阻塞式连通性（10 次 ping-pong，loop 固定）

```bash
# 终端 A（服务端）
./golden pp --role=server --protocol=tcp --ip=127.0.0.1 --port=10001
# 终端 B（客户端）
./golden pp --role=client --protocol=tcp --ip=127.0.0.1 --port=10001
```

- **参数**：`role`(client\|server) / `protocol`(tcp\|ub) / `ip` / `port`[10000-65535]
- **通过判据（含 issue #1/#5 回归断言）**：
  - 客户端打印 `Pingpong client finished successfully after 10 times pingpong` + 耗时统计；服务端循环收发
  - **UB 阻塞模式 10 轮须在 60s 上限内完成**，不出现双方死等/RC=124（issue #1 回归：errno 残留 EAGAIN 已修，死等即失败）
  - `GOLDEN_LOG_LEVEL=0` 下**不得出现 `WakeUpReadyEventFd failed, not initialized` 告警**（issue #5 回归：监听 fd 已注册进 epoll，告警即失败）
- **UB 版本**：`--protocol=ub`（统一走 UB RM RTP）。`--ip` 语义按角色区分：**client 填服务端 UB IP**，**server 填本端监听 UB IP**。上面示例两端同机故均用 `127.0.0.1`；跨机部署时 client 一侧必须换成 server 的实际 UB IP（如本仓实机验证 brpc93 server `192.168.219.205` ↔ brpc94 client `192.168.219.240`）

### 3.3 `pp-epoll` — 非阻塞 epoll 连通性

```bash
./golden pp-epoll --role=server --protocol=tcp --ip=127.0.0.1 --port=10001
./golden pp-epoll --role=client --protocol=tcp --ip=127.0.0.1 --port=10001
```

- 参数同 `pp`；内部走 epoll + EPOLLET 非阻塞路径
- **UB 版本**：`--protocol=ub`（`--ip` 语义同 `pp`：client 填服务端 UB IP，server 填本端监听 IP）

### 3.4 `data` — 数据一致性（CRC + 序列号校验）

```bash
# 服务端（不指定 ip，绑定 INADDR_ANY）
./golden data --role=server --protocol=tcp --port=10001

# 客户端：1000 条 4KB 消息，限速 10000 QPS
./golden data --role=client --protocol=tcp --ip=127.0.0.1 --port=10001 \
    --msg-count=1000 --msg-size=4096 --qps=10000
```

- **参数**：`role` / `protocol` / `port`(必选) / `ip`(client only) / `msg-count`[1-100000, 默认100] / `msg-size`[1-1MB, 默认1024] / `qps`[0-100000, 0=不限]
- **校验逻辑**：客户端按序列号 + CRC-32 校验每条消息；异常打印 `CRC mismatch at message N` / `invalid sequence number N`
- **通过判据（统一验收模板）**：客户端 Report 中 `Messages sent == Messages received == msg-count`、`CRC errors: 0`，client 正常退出 RC=0；服务端每连接 Report 中 `Messages received == msg-count`、`CRC errors: 0`。**data server 是长驻服务**：客户端完成后仍保持监听，由测试框架 `timeout` 主动终止（**server RC=124 属预期，不算失败**）；**无 `writev short write` / `writev failed`**（issue #2 回归：zcopy 半条消息误判已修）
- **UB 版本**：`--protocol=ub`（如 10 万条 1KB 消息压测；client `--ip` 填服务端 UB IP）。UB 大消息（超过 inline 阈值，如 4096B/128KB）端到端已支持，**只改 golden 不改库**（issue #8）：golden 接收侧用 `ReadvToContiguous`（池化锚点块 → 遍历库返回的块链 → 拷入连续解析缓冲），发送/回显侧用 `PooledIovChain` 把 >64KB 载荷拆成多个池化块、多 iov 一并下发（与 brpc 多 BlockRef 打包一致）。**池化告警口径（2026-11-12 实机验证）**：`msg-size≤64KB` 与 `>64KB`（如 128KB）均正常零拷贝、**无任何池化告警**（告警误报逻辑 `WarnSendPayloadFallback` 已删除，出现 `not allocated from UB pool`/`WriteZeroCopy: local target seg is null` 即回归）
- **错误分支可验证**：`--ip` 用于 server 报 `Error: --ip is not allowed for server role`；`--msg-count=0`/`100001` 报范围错误；client 缺 `--ip` 报 required

### 3.5 `show` — URMA 设备枚举

```bash
./golden show --device-type=ub
./golden show --device-type=ub --device-name=udma --device-detail=whole
```

- **参数**：`device-type`(仅 `ub`) / `device-name`(可选过滤) / `device-detail`(short\|whole, 默认 short)
- **预期**：打印设备清单；末尾 `Total device count: N` 为**全量设备数（不受 `--device-name` 过滤影响）**；指定名称过滤时另打印 `Device count whose name contains '<name>': M`（M 为过滤后条数）。无设备时 `Init urma backend failed` 或报无设备

### 3.6 `conn` — 并发建链性能

```bash
# 服务端（--device-eid-index 需用本机 urma_admin show --all --whole 查实际 eid index, 不一定是 0）
./golden conn --role=server --protocol=urma_rtp --ip=127.0.0.1 --port=20000 \
    --device-name=<device> --device-eid-index=<index> --thread-count=64
# 客户端
./golden conn --role=client --protocol=urma_rtp --ip=127.0.0.1 --port=20000 \
    --device-name=<device> --device-eid-index=<index> --thread-count=64
```

- **参数**：`device-name`(必选) / `device-eid-index`[0-100, 必选] / `thread-count`[1-1024, 默认1] / `role` / `protocol`(**仅 `urma_rtp`**) / `ip` / `port`
- **⚠️ 地址语义**：上面示例两端均为 `127.0.0.1`，**仅适合同机**；跨机时 client 的 `--ip` 必须是 server 的 IP（server 的 `--ip` 为本端监听 IP）。
- **⚠️ eid index**：`--device-eid-index` 取 `urma_admin show --all --whole` 中对应 `udmac*` 设备的 `eidN` 的 N（不一定从 0 开始）。server 启动会打印客户端提示命令，已回显本端实际 `--device-eid-index`/`--device-name`，可直接复制；若客户端目标设备不同，需替换为客户端本机 eid。
- **通过判据（client 侧）**：输出 `Connect performance summary`，含 `Concurrent threads` / `Finished threads` / `Connect times` / `Total time` / `Avg time` / `Min/Max`，以及 `Create jfc/jfr/jfs/jetty avg`、`Exchange avg` 分项；`Finished threads == thread-count`、`Connect times == thread-count`、client RC=0；**不得出现 `ImportRemoteJetty EPERM`**（tp_type 已与 socket 侧一致用 `UrmaTpTypeOf(UBS_TRANS_MODE)`，EPERM 即回归）；`std::locale` 不可用时打印 `Warning: en_US.UTF-8 locale unavailable` 后继续（不 abort）
- **⚠️ server 长驻**：server 侧无汇总报告且持续 accept，客户端完成后由测试框架 `timeout` 终止（server RC=124 属预期）；建链交换仅校验交换凭证（jetty id/token），不对业务 payload 做一致性校验。

### 3.7 日志级别

```bash
GOLDEN_LOG_LEVEL=0 ./golden pp --role=server --protocol=tcp --ip=127.0.0.1 --port=10001
```

- `GOLDEN_LOG_LEVEL` 同时设置 golden 自身与 ubsocket 库日志；0=DEBUG/1=INFO/2=NOTICE/3=WARN(默认)/4=ERROR

## 4. 验证顺序建议

1. **编译机**：先跑 3.1 CLI 层 14 项（快速回归，无需 urma）
2. **urma 机**：3.2/3.3/3.4 先 TCP 后 UB；3.5 show 设备枚举；3.6 conn 建链压测
3. 记录每项通过/失败，失败时抓 `golden` stdout + `GOLDEN_LOG_LEVEL=0` 的日志
4. **退出语义**：client 应正常退出 RC=0；`data`/`conn` 的 server 是长驻服务，由测试框架 `timeout` 主动终止（**server RC=124 属预期，不算失败**）
5. **teardown 检查**：进程退出后无 `jetty ... refcnt`/`still used`/`tseg not exist` 等告警。`golden` 的 `main()` 在子命令返回后显式调用 `ubsocket_uninit()`（见 `golden.cpp`），内部按 Stop→ReleaseAll→UnInit 的固定顺序清理；出现上述告警即视为回归

### 4.1 UB 大消息回归（issue #8，快速）

> **定位**：本节前半的 ctest 为**可选的库侧单测回归**，不属于 golden 功能验收的必需项（golden 功能验收以 §3 为准，实机验证可不执行 ctest）；后半的 golden 端到端为必需项。
>
> **前置**：ctest 用例需测试构建产物，§1.2 的 `--target golden` 不含测试二进制。
> 须用 `cmake -S src/ubsocket -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_URMA_DLOPEN_BACKEND=ON -DUBSOCKET_BUILD_TESTS=ON`
> 重配后 `cmake --build build` 全量构建。

```bash
# 单测（库侧基线）
ctest --test-dir src/ubsocket/build \
  -R 'urma_data_(rx|tx)_test|urma_socket_test|ubsocket_send_recv_test' --output-on-failure

# 核心：UB 大包端到端（断言 CRC errors=0；两端 Messages received 全量确认）
./golden data --role=server --protocol=ub --port=10001 &
./golden data --role=client --protocol=ub --ip=<ub-ip> --port=10001 \
    --msg-count=1000 --msg-size=4096 --qps=10000

# 池化块边界（mini block 64KB 减预留块头 40B：≤65496B 单块、>65496B 拆块）
./golden data --role=server --protocol=ub --port=10001 &
./golden data --role=client --protocol=ub --ip=<ub-ip> --port=10001 \
    --msg-count=100 --msg-size=60000 --qps=1000    # 单池化块，零拷贝
./golden data --role=client --protocol=ub --ip=<ub-ip> --port=10001 \
    --msg-count=100 --msg-size=70000 --qps=1000    # >64KB：拆 2 块，零拷贝

# 不回归
./golden data --protocol=ub --msg-size=1024      # inline
./golden data --protocol=tcp --msg-size=4096
./golden pp --protocol=ub
./golden pp-epoll --protocol=ub
```

## 5. 常见问题

| 现象 | 原因 | 解决 |
|------|------|------|
| `Init urma backend failed` | liburma.so 找不到 / 无 urma 设备 | 装 liburma.so 并设 `LD_LIBRARY_PATH`；用 `urma_admin show` 确认设备 |
| 链接期 `undefined reference to ock::ubs::urma::...` | release 构建 | 改用 `-DCMAKE_BUILD_TYPE=Debug` 或 Bazel |
| 拷到新机器报 `cannot open shared object file: libubsocket.so` | RPATH 是构建目录绝对路径 | `export LD_LIBRARY_PATH=<libubsocket目录>:$LD_LIBRARY_PATH` 或拷贝到 `/usr/lib64` |
| `conn` 报 `invalid value for param 'protocol'` | example 误导（已修正为 `urma_rtp`） | 用 `--protocol=urma_rtp` |
| `conn` 报 `Create context failed` | `--device-eid-index` 在本机不存在 | `urma_admin show --all --whole` 查实际 eid index |
| `WriteZeroCopy: local target seg is null` | 发送缓冲未走池化 registered 内存（UB 大消息零拷贝前置条件） | 已修（golden 块感知消费者方案，issue #8）：发送/回显载荷经 `PooledIovChain` 按 64KB 上限拆多个池化块、多 iov 下发（与 brpc 多 BlockRef 打包一致），≤64KB 单块、>64KB 拆块均零拷贝；接收经 `ReadvToContiguous` 池化锚点 + 块链收集；2026-11-12 实机验证 4096/1024/128KB 均 CRC 0 全量通过，128KB 无池化告警 |
| `pp` UB 阻塞模式卡死（`Read 'pong' ... result 4 errno 0`，两端 RC=124） | 阻塞客户端 read 循环用 `errno` 判断成功读取（`golden_cmd_pingpong.cpp`）：pong 已读出但 `errno` 残留 EAGAIN 时丢弃 pong，双方死等 | 已修（issue #1，模仿 brpc errno 纪律）：client/accepted fd 设非阻塞（库走 `shortReadAllowed` 单次返回）+ `ReadvWithRetry`/`WritevWithRetry` 以 `result > 0` 优先消费、仅 `result < 0 && EAGAIN/EINTR` 短轮询重试（60s 上限），不再依据 errno 误判 |
| `pp` UB 服务端 `SelectJfc: NO jfc created` | accept 提前返回 EAGAIN 未重试（已修） | pp 服务端监听 fd 已非阻塞 + 60s 重试轮询；accept 完成前不 uninit |

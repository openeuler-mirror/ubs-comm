# ubsocket 示例程序

本目录提供三类 URMA 通信示例，用于演示 ubsocket 数据面（UB RM RTP 协议）在不同接入方式下的用法。

## 目录结构

```
example/
├── CMakeLists.txt             # 顶层：挂入 direct_urma / posix_urma（brpc/grpc 独立构建）
├── README.md
├── direct_urma/               # 直连 ubsocket_* API 示例（挂主构建）
│   ├── CMakeLists.txt
│   ├── direct_urma_common.h   # 直连 API 示例公共头
│   ├── direct_urma_server.cpp # 直连 API echo 服务端
│   └── direct_urma_client.cpp # 直连 API echo 客户端
├── posix_urma/                # POSIX 接口 + LD_PRELOAD 劫持示例（挂主构建）
│   ├── CMakeLists.txt
│   ├── posix_urma_common.h    # POSIX 劫持示例公共头（LD_PRELOAD + dlsym）
│   ├── posix_urma_server.cpp  # POSIX 劫持 echo 服务端
│   └── posix_urma_client.cpp  # POSIX 劫持 echo 客户端
├── brpc_urma/                 # brpc 集成示例（独立构建）
└── grpc_urma/                 # gRPC 集成示例（独立构建）
```

## 三种接入方式对比

| 示例 | 接入方式 | 是否链接 libubsocket | 触发 URMA 的方式 |
|---|---|---|---|
| posix_urma | POSIX 接口 + `LD_PRELOAD` 透明劫持 | 否（`constructor` 自动初始化） | `UBS_ALLOWED_PROTOCOL=ub_rm_rtp` + `socket(AF_SMC, ...)` 域触发 |
| direct_urma | 直连 `ubsocket_*` API | 是（链接 `ubsocket_shared`） | 显式 `options.allowed_protocol = UBS_PROTOCOL_UB_RM_RTP` + `ubsocket_socket(AF_SMC, ...)` 域触发 |
| brpc_urma | brpc + `LD_PRELOAD` 透明劫持 | 否 | `UBS_ALLOWED_PROTOCOL=ub_rm_rtp` + brpc 打 AF_SMC 补丁后以 `AF_SMC` 建流式 socket |
| grpc_urma | gRPC + `LD_PRELOAD` 透明劫持 | 否 | `UBS_ALLOWED_PROTOCOL=ub_rm_rtp` + gRPC 打 AF_SMC 补丁后以 `AF_SMC` 建流式 socket |

三者本质都是通过 `AF_SMC` 域让 ubsocket 将连接注册为 URMA socket，从而把数据面切到 URMA。
其中 grpc_urma 还额外依赖 ubsocket 导出 `sendmsg`/`recvmsg`/`epoll_create1` 等符号，因为 gRPC 数据面走
`sendmsg`/`recvmsg`（而非 brpc 的 `readv`/`writev`）。

> 零侵入初始化：`posix_urma`、`brpc_urma`、`grpc_urma` 这类 `LD_PRELOAD` 示例无需在代码里调用
> `ubsocket_init` —— `libubsocket.so` 的 `constructor` 在加载时读取 `UBS_ALLOWED_PROTOCOL`，并在首次被
> 劫持的 POSIX 调用上惰性执行 `ubsocket_init`（设值即启用 URMA，未设值则保持 TCP 透传）。
> 只有 `direct_urma`（直连 API）仍显式调用 `ubsocket_init` 来覆盖协议选择。
>
> 零侵入退出：上述 `LD_PRELOAD` 示例在进程退出时无需（也不会）调用 `ubsocket_uninit` —— 因为
> `__attribute__((destructor))` 的执行时机晚于其它单例/静态对象的析构，且此时后台工作线程可能仍在运行，
> 主动反初始化会访问已析构对象导致崩溃；libubsocket 采用 LeakySingleton 设计，退出时资源由 OS 统一回收。
> 如需显式释放资源，可自行调用 `ubsocket_uninit()`（`direct_urma` 即如此）。

## 构建

### posix_urma 与 direct_urma

随 ubsocket 主构建一起编译（`example` 已挂入 `add_subdirectory`）：

```bash
cmake -S src/ubsocket -B src/ubsocket/build -DBUILD_URMA_DLOPEN_BACKEND=ON
cmake --build src/ubsocket/build -j
```

产物位置：

- 示例二进制：`src/ubsocket/build/example/posix_urma/posix_urma_server`、`posix_urma/posix_urma_client`、`direct_urma/direct_urma_server`、`direct_urma/direct_urma_client`
- 数据面库：`src/ubsocket/build/csrc/libubsocket.so`

### brpc_urma

`brpc_urma` 不挂入 ubsocket 主构建，需单独构建（依赖 brpc / protobuf / gflags / leveldb / zlib / openssl）。

推荐使用自带脚本一键构建（自动下载源码、给 brpc 打补丁并构建全部依赖与示例）：

```bash
cd src/ubsocket/example/brpc_urma
./build_deps.sh
```

也可手动构建（前提是已安装上述依赖，并已给 brpc 打上同目录的补丁）：

```bash
cd src/ubsocket/example/brpc_urma
cmake -S . -B build \
    -DBRPC_ROOT=<brpc-prefix> -DGFLAGS_ROOT=<gflags-prefix> -DPROTOBUF_ROOT=<protobuf-prefix>
cmake --build build -j
```

### grpc_urma

`grpc_urma` 不挂入 ubsocket 主构建，需单独构建（依赖 gRPC 及其全部 submodule 依赖）。

推荐使用自带脚本一键构建（自动下载 gRPC 源码、给 gRPC 打补丁并构建全部依赖与示例）：

```bash
cd src/ubsocket/example/grpc_urma
./build_deps.sh
```

也可手动构建（前提是已安装 gRPC/protobuf，并已给 gRPC 打上同目录的补丁）：

```bash
cd src/ubsocket/example/grpc_urma
cmake -S . -B build -DGRPC_ROOT=<grpc-install-prefix>
cmake --build build -j
```

## 运行

所有示例都需要 URMA 后端库 `liburma.so` 可用（运行时 dlopen），请将其置于 `LD_LIBRARY_PATH` 或运行目录。

### posix_urma（需 `LD_PRELOAD` + `UBS_ALLOWED_PROTOCOL=ub_rm_rtp`）

先启动服务端，再启动客户端：

```bash
# 服务端：默认监听 127.0.0.1:10001
UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=<path>/libubsocket.so ./posix_urma_server [port] [ip]

# 客户端：默认连接 127.0.0.1:10001
UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=<path>/libubsocket.so ./posix_urma_client [ip] [port] [msg]
```

### direct_urma（无需 `LD_PRELOAD`）

direct_urma 直接链接 `libubsocket.so`，运行时需通过 `LD_LIBRARY_PATH` 定位 `libubsocket.so`
（`build/csrc`）以及 `liburma.so`：

```bash
# 假设在 src/ubsocket 目录下构建，libubsocket.so 位于 build/csrc
export LD_LIBRARY_PATH=$PWD/build/csrc:<liburma-dir>:$LD_LIBRARY_PATH

# 服务端：默认监听 127.0.0.1:10001
./direct_urma_server [port] [ip]

# 客户端：默认连接 127.0.0.1:10001
./direct_urma_client [ip] [port] [msg]
```

### brpc_urma（需 `LD_PRELOAD` + brpc 补丁 + `UBS_ALLOWED_PROTOCOL=ub_rm_rtp`）

`build_deps.sh` 会将示例与全部依赖 `.so` 合并到 `deps-output/run/` 目录。进入该目录后：

```bash
cd deps-output/run

# 服务端
UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=./libubsocket.so ./brpc_urma_server -ubsocket_enable=true -server=0.0.0.0:8000

# 客户端（另开终端）
UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=./libubsocket.so ./brpc_urma_client -ubsocket_enable=true -server=127.0.0.1:8000
```

### grpc_urma（需 `LD_PRELOAD` + gRPC 补丁 + `GRPC_UBSOCKET_ENABLE=1` + `UBS_ALLOWED_PROTOCOL=ub_rm_rtp`）

`build_deps.sh` 会将示例与全部依赖 `.so` 合并到 `deps-output/run/` 目录。进入该目录后：

```bash
cd deps-output/run

# 服务端（监听地址必须为 IPv4，如 127.0.0.1:8000）
UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_server 127.0.0.1:8000

# 客户端（另开终端）
UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_client 127.0.0.1:8000
```

## 注意事项

1. **`LD_PRELOAD` 必须生效**：`posix_urma`、`brpc_urma` 与 `grpc_urma` 依赖符号劫持，若未设置 `LD_PRELOAD`，程序启动时会打印 `socket hijack NOT active` 警告并静默回退到 TCP 数据面。
2. **`UBS_ALLOWED_PROTOCOL` 决定数据面协议**：`LD_PRELOAD` 类示例必须设 `UBS_ALLOWED_PROTOCOL=ub_rm_rtp` 才会启用 URMA；未设置时 `constructor` 保持 TCP 透传（零开销），示例仅打印警告提示。
3. **框架必须先打补丁**：`brpc_urma` 依赖 `brpc-1.15.0-urma-posix-hijack.patch`，`grpc_urma` 依赖 `grpc-1.60.0-urma-posix-hijack.patch`，两者均通过 AF_SMC 域适配触发 URMA，`build_deps.sh` 会自动应用。
4. **gRPC 需 `GRPC_UBSOCKET_ENABLE=1`**：该环境变量打开 gRPC 的 AF_SMC socket 建链开关；且服务端监听地址必须为 IPv4（如 `127.0.0.1`），否则会走 IPv6 双栈路径回退到 TCP。
5. **URMA 异步建链**：`accept`/`readv`/`writev`（及 gRPC 数据面的 `recvmsg`/`sendmsg`）在 URMA 建链/收发期间可能返回 `EAGAIN`，示例内部已做重试轮询（上限约 60s）。
6. **后端库依赖**：`liburma.so` 为厂商后端，需自行提供并保证运行时可见。

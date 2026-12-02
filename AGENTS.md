# ubs-comm Agent Notes

## Product

HCOM — high-performance communication library (RDMA, TCP, SHM, UB transports). Namespace: `ock::hcom`. C++11 compiled, aarch64 (Kunpeng) target. Mulan PSL v2 license.

## Build Commands

### HCOM (primary product)
```bash
./build.sh                                    # release build (default)
HCOM_BUILD_TYPE=debug ./build.sh              # debug build (required for tests)
HCOM_BUILD_TYPE=debug HCOM_BUILD_TESTS=on ./build.sh  # debug + test build
./build/generate_gtest_report.sh              # run hcom_ut + hcom_test, XML output
./build/generate_lcov_report.sh               # generate coverage report (lcov+genhtml)
```

测试工具需先安装: `./build/install_test_tools.sh` (安装 gtest 1.12.1 + mockcpp v2.7)。

### UBSocket (sub-component)

UBSocket 支持 **urma**（默认）和 **umq** 两种 UB 传输后端。umq 后端有两种 libumq.so 链接方式：dlopen（运行时加载，`BUILD_UMQ_DLOPEN_BACKEND`）和 adapter（编译期 link，`BUILD_UMQ_ADAPTER_BACKEND`），二者互斥；urma 与 umq（dlopen 或 adapter）也互斥。解耦代码用 `UMQ_BACKEND_ENABLED` 宏（umq dlopen 或 adapter）包裹 umq 通用逻辑。详见 `doc/ubsocket/URMA-BUILD-GUIDE.md`。

```bash
# urma 模式（默认，不依赖 libumq.so，运行时 dlopen liburma.so）
URMA_BACKEND=on UBSOCKET_BUILD=on ./build/build_umq_and_ubsocket.sh

# umq dlopen 模式（需先 build libumq.so；脚本自动设 URMA_BACKEND=off 避免互斥）
UMQ_BUILD=on UMQ_BACKEND=on UBSOCKET_BUILD=on ./build/build_umq_and_ubsocket.sh          # build only
UMQ_BUILD=on UMQ_BACKEND=on UBSOCKET_UT=on ./build/build_umq_and_ubsocket.sh             # build + run UT
UMQ_BUILD=on UMQ_BACKEND=on UBSOCKET_BUILD=on UBSOCKET_UT=on ./build/build_umq_and_ubsocket.sh  # full cycle

# 直接 cmake（src/ubsocket 下）
cmake -S src/ubsocket -B build -DBUILD_URMA_DLOPEN_BACKEND=ON  -DBUILD_UMQ_DLOPEN_BACKEND=OFF -DBUILD_UMQ_ADAPTER_BACKEND=OFF  # urma（默认）
cmake -S src/ubsocket -B build -DBUILD_URMA_DLOPEN_BACKEND=OFF -DBUILD_UMQ_DLOPEN_BACKEND=ON  -DBUILD_UMQ_ADAPTER_BACKEND=OFF  # umq dlopen
cmake -S src/ubsocket -B build -DBUILD_URMA_DLOPEN_BACKEND=OFF -DBUILD_UMQ_DLOPEN_BACKEND=OFF -DBUILD_UMQ_ADAPTER_BACKEND=ON   # umq adapter
```

UBSocket UT使用**ctest**运行(不是直接跑gtest binary)。**umq dlopen** 需先构建 libumq.so（`UMQ_BUILD=on`）；**umq adapter** CMake 自动构建 libumq.so（编译期 link）；**urma 模式**（默认）不需 libumq.so，运行时 dlopen liburma.so。

### Bazel (alternative)
```bash
./build_bazel.sh                              # build with Bazel
HCOM_BUILD_TESTS=on ./build_bazel.sh          # falls back to CMake for UT (no Bazel UT targets)
```

### 直接运行单个ubsocket UT binary
构建时加`UBSOCKET_BUILD_TESTS=ON`后，binary在`src/ubsocket/build/`。直接运行：
```bash
cd src/ubsocket/build
./umq_errno_converter_test
./umq_ops_errno_test
```
也可用ctest: `ctest --test-dir build --output-on-failure`

## Documentation Language Convention

**中英混写规则** — 适用于所有项目文档(skill文件、coverage分析、进度跟踪、AGENTS.md等):

| 内容类型 | 语言 | 示例 |
|----------|------|------|
| 函数名、变量名、类名、宏 | 英文(保持代码原样) | `UmqErrnoConverter::Convert`, `umq_handle_`, `UMQ_ERR_EPERM` |
| 技术术语/工具名 | 英文(不翻译) | mockcpp, gtest, epoll, UmqOperation, CMake, lcov |
| 表格中技术列 | 英文 | UmqOperation列、Converter API列、Expression列 |
| 代码块、CMake语法 | 英文(代码环境) | `target_link_libraries(...)`、`MOCKER_CPP(::umq_poll)` |
| 描述性语句(说明、解释、警告) | 中文 | "构造函数中调用OsAPiMgr静态方法，**必须在对象创建之前mock**" |
| 章节标题 | 中文 | "常见陷阱"、"高级模式"、"构建与运行" |
| 代码块内注释 | 英文(不改) | 代码本身英文环境，注释改中文造成割裂 |
| 列表项的描述部分 | 中文 | "- **必须mock `close`** — 析构函数调用close导致crash" |
| 列表项的代码/技术部分 | 英文 | "`OsAPiMgr::close(m_fd)`" |

**一句话原则: 看到代码符号就英文，看到人话就中文。**

- **Indent**: 4 spaces (Google default is 2)
- **Line width**: 120 chars max (enforced by clang-format and clang-tidy G.FMT.05-CPP)
- **Braces**: function definitions Allman (newline), control statements K&R
- **Pointer alignment**: right (`Type *name`)
- **No C-style casts** — use `static_cast` etc. (enforced, severity: critical)
- **No `reinterpret_cast`** in clang-tidy whitelist (but used in some legacy code)
- **camelBack** for parameters and local variables; **CamelCase** for classes/methods; **UPPER_CASE** for macros/enum constants; **g_** prefix for global variables
- **Comments**: follow the style of existing code in the same file/module
- **License header**: every source file must have the Mulan PSL v2 header (see existing files for exact format, includes blank line after Copyright line)
- **Include ordering**: corresponding header first, then standard library, then project headers, then 3rdparty. `IncludeBlocks: Preserve` in clang-format — do NOT rely on auto-sort; manual ordering must respect dependency chains
- **Build flags**: release mode adds `-fvisibility=hidden -Werror -fstack-protector-strong`; debug/test adds `-rdynamic -fPIC`; test adds `-fno-access-control -fno-inline --coverage -DMOCK_VERBS`

## Testing Framework

- **mockcpp** (not GMock) — patching for ARM64 required; links against `fake_ibv_static` for RDMA mocking
- **GoogleTest** 1.12.1 — test runner
- HCOM tests: `-fno-access-control` allows accessing private members
- `-DMOCK_VERBS` enables fake ibverbs stub
- Test fixture pattern: `class Test<Module> : public testing::Test`, `TEST_F(Test<Module>, <Scenario>)`
- HCOM test binaries: `hcom_ut` (UT), `hcom_test` (LLT)
- UBSocket test binaries: `umq_errno_converter_test`, `umq_socket_connector_test`, `ubsocket_signal_handler_test`, `profiling_test`

### UT约束

- **stub默认不启用**: 新增UT时优先使用mockcpp(`MOCKER_CPP`/`MOCKER`)mock C API和系统调用，**默认不使用stub方式**(fake_epoll_static/AllocMockBufWithBlock/SocketTestHelper等)。只有用户明确指定需要stub实现时才启用。现有stub基础设施保留不动(验证stub自身正确性)，但新增业务UT不应依赖stub。
- **单用例执行≤1s**: 每个`TEST_F`用例的执行时间不超过1秒。禁止在测试中使用长时间sleep、阻塞等待、密集计算循环等。如需等待异步事件，使用短超时(≤100ms)+轮询。

### Skill系统

opencode skill系统位于`.opencode/skills/`，指导AI生成符合项目约定的UT代码。详见`.opencode/README.md`。

| Skill | 触发关键词 | 覆盖模块 |
|-------|-----------|---------|
| `ut-gen` | UT, 单元测试, mockcpp, gtest | 通用UT模式(root skill) |
| `ut-gen-umq` | UMQ, umq, Share-JFR | `csrc/core/umq/` |
| `ut-gen-core` | epoll, SocketConnector, SocketAcceptor | `csrc/core/`(不含umq/) |
| `ut-gen-common` | GlobalSetting, LeakySingleton, ThreadPool | `csrc/common/` |
| `ut-gen-under-api` | DlApi, dlopen, dlsym | `csrc/under_api/` |
| `ut-gen-profiling` | ProfTracer, profiling | `csrc/profiling/` |
| `ut-coverage-coord` | coverage, 进度, 认领 | 协调层 |

写模块UT时需同时加载`ut-gen`+对应子skill。发现新模式/陷阱时按skill"知识回流"规则更新。

## Architecture & Package Boundaries

| Directory | Component | Key Info |
|-----------|-----------|----------|
| `src/hcom/` | HCOM core library | Main product. `ock::hcom` namespace. Entry: `hcom.h` |
| `src/hcom/transport/` | Transport implementations | `rdma/`, `sock/`, `shm/`, `ub/` — conditional compilation |
| `src/hcom/umq/` | UMQ messaging queue | Standalone CMake build. Outputs `libumq.so` |
| `src/ubsocket/` | UBSocket adapter | Depends on UMQ. Outputs `libubsocket.so` |
| `src/ubsocket/csrc/core/umq/` | UMQ socket adapter ops | `umq_errno_converter.h` (frozen — do NOT modify) |
| `src/ubsocket/csrc/core/` | 通用抽象层 | `ubsocket_*`文件，不应引用`umq/`头文件 |
| `test/hcom/` | HCOM tests | `unit_test/`, `llt/`, `stub/`, `opensslcrt/` |
| `src/ubsocket/unit_test/` | UBSocket tests | gtest+mockcpp, ctest runner |
| `doc/` | Documentation | Design docs in `doc/ubsocket/` and `doc/hcom/` |

### 依赖方向规则

`core/ubsocket_*`是通用抽象层，当前支持umq通信方式，后续新增通信方式只需在`core/`下新增子目录即可，不需要改动通用层代码：

- **通用层**(`core/ubsocket_*.cpp/.h`)只操作虚接口(`AcceptorOps/ConnectorOps/DataTxOps/DataRxOps`等)，**禁止引用任何具体实现子目录的头文件**（当前为`umq/`，后续新增如`urma/`、`posix_shm/`等同理禁止）
- **工厂方法**(`ubsocket_socket.cpp`)是唯一允许引用具体实现子目录头文件的通用层代码——它根据`SocketType`创建具体实现对象，新增通信方式时只需在此文件新增`case`分支
- **具体实现层**(`core/umq/*.cpp/.h`等)可以引用通用层头文件

## Pre-commit Hooks

`.pre-commit-config.yaml`在每次commit时运行: **全量构建** + clang-format + clang-tidy。非常耗时——这些是本地hooks，不是轻量检查。clang-tidy对源文件使用release构建目录(`-p=cmake-build-release`)，对测试文件使用debug构建目录(`-p=cmake-build-debug`)。

### commit前必做检查

**每次commit之前必须执行** `pre-commit run clang-format --all-files`，确保格式合规后再提交。完整pre-commit hook耗时过长（全量构建+clang-tidy），仅clang-format是轻量且可靠的检查。如clang-format修改了文件，需`git add`后再commit。

```bash
pre-commit run clang-format --all-files   # commit前必跑
git add -A                     # 如有格式修改，重新暂存
git commit --no-verify -m "..." # 跳过完整hook，仅依赖手动clang-format
```

clang-tidy当前有预存配置问题(no checks enabled)，hcom release build也有预存编译错误，两者均与ubsocket改动无关，commit时可用`--no-verify`跳过。

## Errno Mapping 工作进度 (ubsocket)

> **注意**: `umq_ops_errno_test`、`mock_infrastructure_test`、`iobuf_zcopy_adapter_test` 已被 `222bdc7` 临时禁用移出CMakeLists，当前活跃test binary仅4个。以下为禁用前的历史覆盖数据。
>
> **详细成果固化**: AGENTS.md §Errno Mapping工作进度 + `doc/ubsocket/UBSOCKET-CLAIMING.md`

### 代码修复
- `umq_errno_converter.cpp:24` — Convert(GET_STATE): ERR||MAX→EIO, else→0
- `umq_backend.cpp:199` — printf `%d→%zu`; `umq_socket.cpp:220` — `%u→%d`; `umq_socket.cpp:331` — `%d→%llu+cast`

### UT覆盖率 (220 total, 5 binaries)
| Binary | Count | Type |
|--------|-------|------|
| `umq_errno_converter_test` | 91 | converter级 (全部映射逻辑+override+BufStatus+HandleResult+GET_STATE) |
| `umq_ops_errno_test` | 51 | ops级 (RX/TX poll+rearm+cqe+handleError+AddUbDev+FindDevName+GetTxFd+GetDevEid+CheckDevAdd) |
| `mock_infrastructure_test` | 32 | mock基础设施验证 (Helper方式2 + Static方式19 + Block方式5 + Socket方式6) |
| `iobuf_zcopy_adapter_test` | 45 | iobuf模块全覆盖 (BlockMem 6 + ZcopyAdapter 15 + DynSymScanner 24) |
| `profiling_test` | 1 | profiling (DumpLoop无sleep) |

- 13/36 调用点已覆盖ops级; 所有7个UmqOperation枚举值均有ops级覆盖
- 23个未覆盖调用点因SocketPtr/epoll/connector/acceptor复杂依赖暂不测试

### fake_epoll_static (链接时系统调用替换)

- **位置**: `src/ubsocket/unit_test/stub/fake_epoll/` — `fake_epoll.h` + `fake_epoll.cpp`
- **原理**: 提供与libc同名C全局函数(`epoll_create1`, `epoll_create`, `epoll_ctl`, `epoll_wait`, `epoll_pwait`, `eventfd`, `eventfd_write`, `eventfd_read`, `close`)，链接器优先解析fake符号；`close()`对非fake fd通过`dlsym(RTLD_NEXT)`转发到真实libc
- **测试控制API** (`ock::ubs::test::FakeEpollCtl`): `Reset()`, `SetNextEpollCreateReturn(fd)`, `SetNextEpollWaitEvents(events)`, `SetNextEpollWaitReturn(ret)`, `SetNextEventfdReturn(fd)`, `IsFakeFd(fd)`, `AllocFakeFd()`, `ReleaseFakeFd(fd)`, `GetFdCount()`
- **fd分配**: 从`100`开始递增(`FAKE_FD_BASE`)，避免与真实fd冲突
- **内部状态**: `FakeEpollState`维护epoll_fds/event_fds/all_fake_fds集合 + registered_events映射(epfd→fd→epoll_event)
- **使用方式**: Ops级测试链接`fake_epoll_static`后，生产代码中直接调用的`epoll_create1()/epoll_ctl()/eventfd()/close()`自动被拦截；通过`FakeEpollCtl` API注入特定返回值

### AllocMockBufWithBlock (Block级8K对齐mock) — 快捷方式，非唯一入口

- **位置**: `src/ubsocket/unit_test/stub/umq_api_helper.h` — `AllocMockBufWithBlock()` + `GetBlockFromMockBuf()` + `ResetMockBufWithBlockIndex()`
- **原理**: 分配8K对齐内存(`alignas(8192)`)，在8K边界放置`Block`结构体(placement new)，`buf_data`指向Block之后的区域，`PtrFloorToBoundary(buf_data)`正确回溯到Block地址
- **Block初始nshared=1**: 与生产代码一致; IncRef→2, DecRef→1(存活); DecRef→0时调用`blockmem_deallocate_zero_copy`但g_zcopy_allocator为nullptr所以安全
- **缓冲池**: 8个静态`MockBufWithBlock`数组(每个16384字节)，循环使用；`ResetMockBufWithBlockIndex()`在SetUp中调用重置索引
- **灵活绕过**: 需自定义opcode/nshared/data_size等字段时，直接在test case中手写umq_buf_t构造+8K对齐placement new Block
- **使用方式**: `umq_buf_t *buf = AllocMockBufWithBlock(size); Block *block = GetBlockFromMockBuf(buf); block->IncRef(); ...`

### SocketTestHelper (UmqSocket对象构造) — 快捷方式，非唯一入口

- **位置**: `src/ubsocket/unit_test/stub/socket_test_helper.h` — `MakeTestUmqSocket()` + `DestroyTestSocketOps()`
- **原理**: 使用`MakeRef<UmqSocket>(fd)`创建UmqSocketPtr(绕过SocketBase::Create工厂链)，通过`-fno-access-control`设置`umq_handle_/event_fd_/state_`，创建`UmqTxOps/UmqRxOps`并赋给`tx_.tx_ops_/rx_.rx_ops_`，`RefConvert`转为SocketPtr
- **参数**: `MakeTestUmqSocket(fd, umqHandle, state=ESTABLISHED, shareUmqHandle=INVALID_HANDLE)` — state支持INIT/RAW_ESTABLISHED/ESTABLISHED/SHUTDOWN；shareUmqHandle模拟JFR场景
- **Ref管理**: MakeRef创建ref_count=1，RefConvert临时增到2，函数返回后SocketPtr持有ref_count=1，析构时ref_count→0→delete
- **灵活绕过**: 复杂场景(自定义ops/跳过ops创建/多handle配置)可在test case中手写MakeRef→设private字段→自定义构造
- **cleanup**: `DestroyTestSocketOps(sock)` 删除tx/rx ops + 释放fake event_fd，在SocketPtr析构前调用
- **使用方式**: `SocketPtr sock = MakeTestUmqSocket(TEST_FD, TEST_UMQ_HANDLE); ...; DestroyTestSocketOps(sock);`

### Coverage Baseline (csrc UT)
> **详细分析**: `doc/ubsocket/UBSOCKET-COVERAGE-ANALYSIS.ch.md`

| 指标 | 基线 | 目标 | 缺口 |
|------|------|------|------|
| 行覆盖率 | 15.1% (850/5637) | ≥80% | +3650行 |
| 分支覆盖率 | 7.0% (479/6861) | ≥50% | +2953分支 |

- 构建: `UMQ_BUILD=on UBSOCKET_UT=on UBSOCKET_COVERAGE=on bash build/build_umq_and_ubsocket.sh`
- 报告: `src/ubsocket/build/coverage_report/`, `coverage_summary.txt`, `coverage_detailed.txt`
- 79个文件已纳入; 24个未纳入(urma条件编译+纯声明头文件+无可执行行.cpp)
- profiling 已达标84.2%; core/umq和core/socket是主力战场(共+2586行)

## Errno 映射

单层三入口（urma 状态→errno）设计定稿，见 `doc/adr/0003-errno-conversion.md`；术语与 Avoid 指引见 `CONTEXT.md`；urma 接口错误分支行为事实见 `doc/ubsocket/UBSOCKET-URMA-INTERFACE-INVENTORY.ch.md`。唯一转换层：`core/urma/urma_errno_converter.h`。

### 关键陷阱 (UT相关)
- `mockcpp::Result` vs `ock::ubs::Result` 类型冲突 → 用 `using namespace ock::ubs;` + 显式限定 `ock::ubs::Result`
- `IO_SIZE_MB` 是 `ubsocket_defines.h` 中的宏 → 测试中不可重定义为constexpr
- `EidRegistry` 是 LeakySingleton → 测试中需 `UnregisterEid()` 清理
- `UmqBackend::UMQ_INITED` 是 static bool → SetUp中设为false重置
- errno必须在调用被测函数**之前**设置(生产代码在UMQ API调用后立即保存errno)
- lcov 1.16: 只用 `--ignore-errors gcov` (不支持 `unused,range`，那是旧版lcov的)
- coverage filter: `'*/_deps/*' '/usr/include/*' '*/3rdparty/*' '*/unit_test/*' '*/tools/*'`
- lcov必须加 `--initial --capture` 步骤才能纳入零覆盖率文件
- **`extern "C"` + namespace scope**: `extern "C"`块内无法直接使用C++命名空间中的变量(如`g_state`、`next_fd_`)，必须用显式限定(`ock::ubs::test::FakeEpollCtl::next_fd_++`)或提供全局访问器函数(`GetFakeEpollState()`)
- **`dlsym(RTLD_NEXT)` 转发**: `fake_epoll_static`的`close()`对非fake fd必须通过`dlsym(RTLD_NEXT, "close")`转发到真实libc，否则测试代码本身的close调用和LibcApi路径都会返回-1+EBADF
- **helper头文件自包含**: `libc_api_helper.h`使用`sockaddr_in`/`htons`/`INADDR_LOOPBACK`时需包含`<netinet/in.h>`+`<arpa/inet.h>`，否则独立编译报"incomplete type"
- **`LibcApi::open` 是variadic**: mockcpp无法mock variadic函数，改用`LibcApi::open_ptr`函数指针直接替换(`-fno-access-control`)
- **mockcpp `.stubs()` 默认返回Void**: 非void返回函数必须加`.will(returnValue(...))`
- **`LibcApi::_ptr` 初始为nullptr**: 未调用`LibcApi::Load()`时通过nullptr函数指针调用→segfault，SetUp中必须设置`_ptr`或调用`Load()`

## Commit规范

- commit前必须执行 `pre-commit run clang-format --all-files`，确保格式合规后再提交
- 完整pre-commit hook耗时过长(全量构建+clang-tidy)，commit时用 `--no-verify` 跳过，仅依赖手动clang-format
- **Co-Authored-By**: 当AI辅助生成代码时，commit消息必须包含 `Co-Authored-By: <模型名> <模型邮箱>`，标注实际使用的驱动模型(如 `Co-Authored-By: GLM-5.1 <noreply@zhipuai.cn>`、`Co-Authored-By: Claude Opus 4 <noreply@anthropic.com>` 等)，根据实际情况填写

## Known Gotchas

- **`golden -v` 的 commit/build time 从哪来**(Bazel build stamping): `UBS_LIB_VERSION_FULL` 里的 `UBS_GIT_LAST_COMMIT` / `UBS_BUILD_TIME` 由构建系统注入 —— CMake 走 `cmake/config_last_commit.cmake` 的 `add_compile_definitions`; Bazel 走 `.bazelrc` 的 `--workspace_status_command=tools/workspace_status.sh` → `src/BUILD.bazel:generate_ubs_build_stamp` genrule 生成 `build_stamp.h` → **仅** `csrc/common/ubsocket_version.cpp` 引入(`UBS_USE_BUILD_STAMP`, `local_defines`)。**绝不要把生成的 stamp 头文件挂进 `ubsocket_version.h`** — 那会让全库 TU 随每次出包时间戳变化级联重编; 现在时间戳变化只重编 1 个 TU + 重链。`golden` 通过 `ock::ubs::BuildVersionFull()`(`UBS_API`) 取全版本号, 自身 TU 不需要 stamp 宏。两个键都带 `STABLE_` 前缀, 因此参与 action key(时间戳每次变化→该 genrule 每次重跑); 若要缓存友好, 把脚本里的 `STABLE_BUILD_TIME` 改成 `BUILD_TIME`(volatile, 不 invalidate, 但会读到旧值)。`tools/workspace_status.sh` 必须保持可执行位(`100755`)。
- CMake编译 **C++11** (`-std=c++11`) 但 `.clang-format` 设 `Standard: c++17` — 格式化用c++17规则，但代码必须兼容c++11
- `IncludeBlocks: Preserve` 在clang-format中意味着自动排序不会重排includes；手动排序必须遵循依赖链(如 `umq_data_tx_ops.h` 必须在 `umq_buf_converter.h` 之前，因为后者用到 `umq_buf_t`)
- `SortIncludes: true` 实际上只在Preserve块内排序，不是全局排序
- Bazel构建没有UT目标；`HCOM_BUILD_TESTS=on` with Bazel会回退到CMake跑测试
- Release构建有 `-Werror`；debug/test构建没有
- Pre-commit hooks跑全量构建 — commit会很慢
- `urma_errno_converter.h` 是冻结/final — 永远不要提议修改它（语义变更须先改 `doc/adr/0003-errno-conversion.md`）
- **覆盖度构建残留文件**: `brpc/`目录已从源码树移除，但build目录可能残留旧的`.gcno`文件(如`ubs_mem/ring_buffer.cpp.gcno`)引用不存在的头文件(`ub_ring_buffer.h`)，导致`genhtml`报错。修复：`rm -rf src/ubsocket/build`清干净重跑，或genhtml已加`--ignore-errors source`容错。
- **DpRearmTxInterrupt成功路径不走Convert**: `umq_rearm_interrupt` ret==0时直接设errno=EAGAIN返回-1，不调用Convert。仅ret≠0(失败)走Convert路径
- **Share-JFR handle变量语义陷阱**: `PrefillRx`中本地变量`umq_handle`在`UBS_ENABLE_SHARE_JFR=true`时指向`share_umq_handle_`(主UMQ), `false`时指向`umq_handle_`(子UMQ)。等ready逻辑应查`umq_handle_`(子UMQ)——因为子UMQ是刚创建的、需从IDLE→READY; 主UMQ早已ready。提取`WaitUntilReady`时若错误传入本地`umq_handle`而非`umq_handle_`, share JFR模式下会导致查错handle。此陷阱适用于任何涉及主/子UMQ双handle的函数重构。
- **`UBS_ENABLE_SHARE_JFR`默认true** — 测试环境若未显式关闭, PrefillRx走主UMQ路径。重构时必须在两种模式下都验证。
- **冗余GetItem陷阱**: 当函数入参已持有`SocketPtr`/`SocketBasePtr`时，不应再用`ArraySet<Socket>::GetInstance().GetItem(fd_)`重新查找——入参就是同一个对象的引用，额外GetItem多一次atomic load + IncreaseRef且语义冗余。应直接用入参(`sock`)或函数内已计算的局部变量(`sockBase`)。反面: `RefConvert<Socket,SocketBase>(ArraySet<Socket>::GetInstance().GetItem(fd_))`; 正面: `RefConvert<Socket,SocketBase>(sock)` 或复用已有的 `sockBase`。
- **`RPC_ADPT_FD_MAX`与`ArraySet::Capacity()`语义不同**: `RPC_ADPT_FD_MAX=8192`是`ubsocket_defines.h`中编译时常量，仅用于`ProbeManager`固定大小环形队列(`mRecvQueue[RPC_ADPT_FD_MAX]`)——不可替换为运行时`Capacity()`，因为静态数组大小必须编译时确定。fd 注册表初始化时取 `RLIMIT_NOFILE` 软限与 `FD_CAPACITY_HARD_LIMIT` 中较小的值，硬上限由 URMA 即时数据的 18 位 fd 字段决定。
- **热路径不加日志**: `Init`是一次性初始化可加日志；`GetItem/OverrideItem/RemoveItem/ForEach`是高频热路径，加日志会显著影响性能，尤其`ForEach`遍历+回调场景。
- **mermaid渲染陷阱**: 方括号`[]`在`participant as`别名中被解析为链接语法(需改为纯文本如`set_obj_idx`)；泛型尖括号`<>`、Unicode圆圈数字①②③④、emoji如❌、特殊数学符号≤×、特殊箭头←→、HTML实体`&lt;&gt;`均可能导致渲染失败。文档中mermaid图应只用纯ASCII英文+中文描述。
- **C++11 `static constexpr` ODR-use陷阱**(严重 — 导致链接undefined reference): C++11中模板类的`static constexpr`成员变量如果被**ODR-use**(引用绑定)，需要类外提供定义，否则链接报undefined。典型场景：`std::min(const T&, const T&)`的参数是引用，直接传`static constexpr`变量会绑定引用→ODR-use→需要外部定义→未提供→链接错误。**修复方法**：`static_cast<类型>(CONSTEXPR_VAR)`创建临时rvalue，引用绑定到临时值而非原变量→不再ODR-use→不需要外部定义→链接OK。反面: `std::min(x, FD_CAPACITY_HARD_LIMIT)`；正面: `std::min(x, static_cast<uint32_t>(FD_CAPACITY_HARD_LIMIT))`。C++17的`inline constexpr`自动解决此问题(隐式提供定义)，但本项目编译C++11。**所有模板类中`static constexpr`成员传给引用参数函数(如`std::min/max/clamp`、日志函数的`%u`格式化参数等)都必须加`static_cast`避免ODR-use**。
- **版本协商 `mismatch_version` 陷阱**: `AcceptNegotiate`的Major mismatch分支中，`mismatch_version`用于通知client降级。**绝对不能发硬编码的`0`**——Major=0的client(0.1.0/0.2.0)会误判为兼容，继续等待NegotiateRsp直到超时。正确做法: 发`UBS_PROTOCOL_VERSION`(server自身版本)——因为server只在`peer_major≠local_major`时进入此分支，client收到后Major必然不匹配。
- **全异步建链不使用TFO**: `UBS_CONNECTS_MODE=full_async`时**TFO配置不被改写**——握手参数配置成TFO时client`connect`直接走同步路径(`ubsocket_sock.cpp`分流里的`!tfo`, 因为`DoConnectViaTfo`会临时`SetBlocking`+`sendto(MSG_FASTOPEN)`并`dup3`换raw fd, 不能进共享建链poll线程), server侧`listen`仍按TFO监听。**唯一改动是full_async下不做`OPT->TFO`运行时降级**: client`DoConnectViaHandshakeOpt`与server`listen`在内核`TCP_UB_SOCKET_HANDSHAKE`失败(`ENOPROTOOPT`/`EOPNOTSUPP`)时只告警并继续普通TCP握手, 不再把`UBS_HAND_SHAKE_MODE`切成TFO——否则会在poll线程里被换成TFO阻塞路径, 且两端握手模式错配。sync/half_async档位的降级行为保持不变。
- **TFO数据残留陷阱**: TFO模式下SYN携带`[magic][version][body_len][body]`。Server在Major mismatch时已消费magic+version(12B)，剩余`body_len+body`仍在socket缓冲区。**必须在`return`前消费这些残留字节**，否则后续brpc接管fd后会读到垃圾。修复: 读wire上的`body_len`(4B)然后精确丢弃`body_len`字节。**不要用`FlushSocketMsg`**——非阻塞fd无数据时可能死循环（`while(received>0)`循环内`errno==EAGAIN`时`continue`回到`recv`，无限重复）。
- **`RecvLengthPrefixed`跨版本兼容**: body_len来自对端wire，`min(body_len, obj_size)`读body，不足零填、超出丢弃。保证不同struct大小(如0.1.0无`reserved_version` vs 0.2.0有)两端可互通。**`NEGOTIATE_REQ_WIRE_SIZE`自动跟随`sizeof(NegotiateReq)`**，struct变更后不需手动维护常量。
- **`NegotiateVersion`/`ValidateNegotiatedVersion`纯函数**: 两函数仅做位运算，不依赖`UBS_PROTOCOL_VERSION`常量（`local_version`是入参）。UT中可构造任意版本组合测试，无需重编。
- **版本号来源**: `UBSOCKET_VERSION`文件(如`0.1.0`)→CMake `config_version.cmake`解析→`configure_file`生成`ubsocket_version_defs.h`→`ubsocket_version.h` include后定义`UBS_PROTOCOL_VERSION` constexpr。Bazel通过`genrule`等价实现。**全代码仓统一一个版本号文件**。
- **`ubsocket_uninit()` EpollRunner 停止顺序陷阱**(严重 — 退出时报 `mempool ... tseg not exist` 或空指针崩溃): `EpollRunner<T>` 是 `LeakySingleton`, 进程退出不会自动析构、后台 poller 线程不会自动 join, 会持续对 umq 做 `umq_poll/umq_post/umq_get_cq_event`。若 `umq_uninit()`(即 `UmqBackend::UnInit()`) 先执行, 释放了 umq/mempool/tseg, runner 线程再 poll 就触发底层 umq/urma 库报错 `mempool <id> tseg not exist`(该串不在本仓, 来自底层库, 是"释放后仍 poll"的特征)。**必须在 `umq_uninit` 之前 `Stop()` 掉三个 runner**(SHARE_JFR_RX_RUNNER / TRANSPORT_POOL_TX_RUNNER / TRANSPORT_POOL_EVENT_RUNNER)。**但 stop 位置不能放最前**: socket 析构链 `UmqSocket::~UmqSocket→UnInitialize()`(`umq_socket.cpp:44`) 会调 `EpollRunnerFactory::GetInstance(TRANSPORT_POOL_TX_RUNNER).DelEpollEvent(...)`, 而 `EpollRunner::Stop()` 会置 `ops_=nullptr`/`epoll_fd_=-1`(`ubsocket_event_epoll.cpp:262`), `DelEpollEvent` 里 `ops_->DelEpollEvent(...)` 会空指针崩溃。**正确顺序**: `TxCqePoller::Stop()` → `ArraySet<Socket>::ReleaseAll()` → `ArraySet<EventPoll>::ReleaseAll()` → 三个 runner `Stop()` → `UmqBackend::UnInit()`。`Stop()` 幂等且对未 Start 的 runner 是安全 no-op(`exit_efd_<0` 直接 return), 可无条件调用。**注意仅覆盖显式调用 `ubsocket_uninit()` 的路径**; 用户不调用时 LeakySingleton 线程仍会在 static destruction 阶段以不确定顺序退出(既有设计权衡)。

## UBSocket 架构参考

> **完整架构文档**: `doc/ubsocket/UBSOCKET-ARCHITECTURE.ch.md` (含mermaid图)

另外一定要保证，ubsocket 一定要兼容纯 TCP 模式，通常是指那些 socket fd 未放在 `ArraySet<Socket>` 中的，要使得在使用 ubsocket 之后它们的语义无变化，如

```c
epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event);
```

在经过 ubsocket 之后，对应的 fd 在 epfd 中该关注什么事件就是怎样的，对于其他 socket API、epoll API 都是如此。

### POSIX API 覆盖状态

**已实现(14个)**: `socket`, `close`, `shutdown`, `bind`, `listen`, `accept`, `connect`, `readv`, `writev`, `getsockopt`, `setsockopt`, `epoll_create`, `epoll_ctl`, `epoll_wait`

**桩函数返回0(13个)**: `accept4`, `send`, `recv`, `read`, `write`, `sendto`, `recvfrom`, `sendmsg`, `recvmsg`, `sendfile`, `sendfile64`, `epoll_create1`, `epoll_pwait` — 非 TCP 模式下返回0而非-1+errno，违反POSIX语义

**无NATIVE_TCP守卫的桩函数(4个)**: `fcntl`, `fcntl64`, `ioctl`, `sendmsg` — 即使TCP模式也返回0而非透传libc

### 已知代码问题

| 问题 | 严重度 | 位置 | 说明 |
|------|--------|------|------|
| close()潜在递归 | 中等 | `ubsocket_sock.cpp` | 非TCP模式调用`close(fd)`而非`LibcApi::close(fd)`，若`close`被符号替换为`ubsocket_close`则无限递归 |
| uninit()不完整 | 中等 | `ubsocket.cpp` | 不重置`UBS_INITED`、不释放`g_zcopy_allocator`、不销毁`ArraySet`、不注销信号处理器，无法安全重新初始化 |
| 桩函数POSIX语义 | 严重 | `ubsocket_sock.cpp` | `send/recv/read/write`等返回0而非-1+errno=ENOSYS，上层可能误判为"成功但0字节"或"连接关闭" |
| fcntl/ioctl无守卫 | 严重 | `ubsocket_sock.cpp` | TCP模式也返回0，fcntl设置non-blocking/O_CLOEXEC等静默失败 |
| init步骤编号混乱 | 低 | `ubsocket.cpp` | 注释中step3和step5各出现两次，实际10个阶段 |
| EventPollOps基类缺失 | 低 | `umq_epoll_ops.h` | `UmqEventPollOps`继承`EventPollOps`但该基类未找到定义 |

### URMA传输层状态

- **UrmaSocket** — 空壳类，无任何成员/方法覆盖
- **UrmaWrapper** — `UrmaDevice/Context/Jfc/Jfs/Jfr/Jetty`包装类已完整实现
- **UrmaApi** — 80+函数指针的动态加载封装(`under_api/urma/dl_urma_api.h`)
- **DlApi::Load(LOAD_URMA)** — 已预留加载标志位
- **EpollRunnerFactory** — 尚未添加`SOCK_TYPE_URMA` case(当前仅UMQ)
- **SocketType枚举** — 已含`SOCK_TYPE_SHM`(无实现)

### 关键目录补充

- `csrc/cli/` — CLI诊断工具(CLIClient/CLIArgsParser/TerminalDisplay)，通过Unix socket通信
- `csrc/iobuf/` — 零拷贝内存管理(Block/BlockRef/BlockCache + UbsZcopyAdapter + DynSymScanner)
- `csrc/core/ubsocket_wakeup_event.h` — 异步Accept唤醒机制(UbsocketWakeupEvent)
- `csrc/core/ubsocket_socket_helper.h` — TCP工具类(SocketConnHelper)
- `csrc/common/ubsocket_spsc_ring_queue.h` — 无锁SPSC环形队列(AsyncEventPoll使用)
- `csrc/common/ubsocket_qbuf_queue.h` — 动态扩缩容队列(扩容2倍，使用率<=25%缩容至50%)

### 关键陷阱 (SplitTrace/Profiling tracepoint 新增)

以下陷阱覆盖 Write 侧、Read 侧、poller 线程、结构变更四种场景，均源于本次调试经历。

#### 陷阱1: 本地变量名与已有变量冲突

在函数中段新增变量时，需检查后续是否有同名变量。

反面 (编译错误 `conflicting declaration 'int64_t ret'`):
```cpp
// data_tx.cpp WriteV() 中
int ret = tx_ops_->PollTx(sock);        // 新增的行65
...
int64_t ret = tx_ops_->PostSend(...);   // 原有的行113 — 冲突！
```

正面:
```cpp
int poll_ret = tx_ops_->PollTx(sock);   // 用独立命名避免冲突
```

#### 陷阱2: 用错 buffer (Read vs Write)

Write 路径必须进 `write_bufs_`，Read 路径进 `read_bufs_`。

正面:
```cpp
// Write 侧: trace->AddWriteTrace(...)
// Read 侧:  trace->AddReadTrace(...)
```

#### 陷阱3: UpdateWriteFirstTrace 硬编码相邻位，多 tracepoint 插入后全部 seq=0

`UpdateWriteFirstTrace` 最初检查 `core_write_pos+1` 是否为 `CORE_WRITE_POLL_TX`。当我们在 `CORE_WRITE` 和 `CORE_WRITE_POLL_TX` 之间插入 4 个新 tracepoint（UMQ_POLL/DECREF/FREE/POLL_CQE）后，`core_write_pos+1` 不是 type=15，所有新类型 + type=15 的 seq 都是 0。

**最终修复**: forward-scan — 从 `core_write_pos+1` 向前扫描，对所有 `seq_no==0` 的条目回填 seq_no/data_size/offset，遇到 `seq_no!=0` 则停。

#### 陷阱4: 头文件签名与 .cpp 不一致 (out_decref_ns)

添加参数后忘记同步 .cpp 定义 → Bazel/GCC release 构建报 `no declaration matches`。

**规则**: 头文件和 .cpp 每次参数变更后对比签名。

#### 陷阱5: RxDataSet 内部子操作打点需要 trace/fd 透传

`RxDataSet` 内部调用的 `RearmRxInterrupt()` 和 `recv(MSG_PEEK)` 无法直接访问 SplitTrace。需扩展函数签名传参。

正面:
```cpp
// ubsocket_data_rx.h
ssize_t RxDataSet(void *buf, uint32_t size, SplitTrace *trace = nullptr, int raw_socket = -1);
```

#### 陷阱6: 新增字段到 SplitTraceInfo → 重载歧义 (bitfield)

新增 `poll_num` 字段后在 `AddReadTrace` 4-param 重载加默认参数，导致与已有 5-param 重载对 bitfield 实参产生歧义。

修复: 对 bitfield 实参 `static_cast<uint32_t>(buf_pro->imm.user_data)` 消歧。

#### 陷阱7: Poller 线程产生 trace 爆炸

`TxCqePoller` 调用 `DoUmqTxPoll → PollUmqTxInternal` 时会走 `sock->split_trace_` 写 SplitTrace，1ms 周期产生海量 trace + clock_gettime 开销。

修复: poller 线程使用独立路径 `DrainTxCqe`，传 `trace=nullptr`，跳过所有 SplitTrace。

#### 陷阱8: ProfilingTPId 枚举新增值必须追加在 UBSOCKET_PROF_COUNT 之前

所有新 enum 值放在 `UBSOCKET_PROF_COUNT` 之前，保持已有类型号不变。

# UMQ 模块测试附录 (csrc/core/umq/)

与 `ut-gen/SKILL.md` 配合使用。本模块是 UBSocket 的主传输适配层,errno 映射逻辑的核心。

## 模块范围(2026-08-24 实测)

`.h`(22): `umq_backend.h`、`umq_bounded_seq.h`、`umq_buf_converter.h`、`umq_buffer_receive_queue.h`、`umq_conn_helper.h`、`umq_data_rx_ops.h`、`umq_data_tx_ops.h`、`umq_eid_table.h`、`umq_epoll_ops.h`、`umq_errno_converter.h`、`umq_intrusive_buf_queue.h`、`umq_qbuf_list.h`、`umq_setting.h`、`umq_share_jfr_epoll_runner_ops.h`、`umq_socket.h`、`umq_socket_acceptor.h`、`umq_socket_connector.h`、`umq_tp_event_epoll_runner_ops.h`、`umq_tp_tx_epoll_runner_ops.h`、`umq_tp_wait_queue.h`、`umq_transport_pool.h`、`umq_tx_helper.h`

`.cpp`(16): `umq_backend.cpp`、`umq_buffer_receive_queue.cpp`、`umq_conn_helper.cpp`、`umq_data_rx_ops.cpp`、`umq_data_tx_ops.cpp`、`umq_errno_converter.cpp`、`umq_setting.cpp`、`umq_share_jfr_epoll_runner_ops.cpp`、`umq_socket.cpp`、`umq_socket_acceptor.cpp`、`umq_socket_connector.cpp`、`umq_tp_event_epoll_runner_ops.cpp`、`umq_tp_tx_epoll_runner_ops.cpp`、`umq_tp_wait_queue.cpp`、`umq_transport_pool.cpp`、`umq_tx_helper.cpp`

注意: transport pool 重构产物(`umq_tp_*`、`umq_transport_pool.*`、`umq_tx_helper.*`、`umq_buffer_receive_queue.*`、`umq_conn_helper.*`)是当前主力文件,旧文档中的 `umq_epoll_runner_ops.*`、`umq_share_jfr_epoll_runner_ops.*` 描述已过时。

## 现有测试

| 测试文件 | target | 形态 |
|---------|--------|------|
| `unit_test/umq/umq_errno_converter_test.cpp` | `umq_errno_converter_test` | converter-only(仅 gtest_main,直接编入 converter .cpp) |
| `unit_test/umq/umq_socket_connector_test.cpp` | `umq_socket_connector_test` | ops 级(mockcpp) |
| `unit_test/umq/umq_setting_multi_level_test.cpp` | `umq_setting_multi_level_test` | ops 级 |
| `unit_test/umq/umq_tx_helper_multi_level_test.cpp` | `umq_tx_helper_multi_level_test` | ops 级 |
| `unit_test/umq/umq_zcopy_allocator_multi_level_test.cpp` | `umq_zcopy_allocator_multi_level_test` | ops 级 |

另: `umq_setting_multi_level_test.cpp` 在顶层 CMakeLists 被重复注册为 `ubsocket_umq_setting_multi_level_test`(历史遗留,新测试不要学)。

## Errno 映射要点

### UmqOperation 枚举(唯一合法操作集,冻结)

`umq_errno_converter.h:44-53`: `CONNECT` / `ACCEPT` / `WRITEV` / `READV` / `CREATE` / `BIND_INFO_GET` / `GET_STATE`

没有专门对应 `interrupt_fd_get`/`dev_add`/`poll`/`post`/`init` 的枚举值。**选择最近语义**:
- TX 数据通路 → `WRITEV`;RX 数据通路 → `READV`
- connector 上下文/backend 初始化/建立阶段 interrupt_fd_get/rearm → `CONNECT`;acceptor 上下文 → `ACCEPT`
- `umq_create` → `CREATE`(ConvertHandleResult,不走统一表);`umq_state_get` → `GET_STATE`(特殊路径)

### 三个 Convert API(冻结,声明在 `umq_errno_converter.h:89/105/126`)

| API | 使用场景 | 返回值 |
|-----|---------|--------|
| `Convert(op, umqRet, savedErrno)` | UMQ API 返回 `int`(负值=错误) | Linux errno(正值) |
| `ConvertBufStatus(op, bufStatus, savedErrno)` | CQE `buf->status` 字段 | Linux errno(正值) |
| `ConvertHandleResult(op, savedErrno)` | UMQ API 返回 handle/size(0=失败) | Linux errno(正值) |

`GET_STATE` 特殊路径: 不查表、无 override;`QUEUE_STATE_ERR/MAX` → EIO,`QUEUE_STATE_IDLE/READY` → 0;savedErrno 无关。

### override 语义(用于测试期望)

1. `UMQ_FAIL(=-1)` + savedErrno ∈ {EINVAL, ENODEV, ENOMEM, ENOEXEC, EIO} → 返回 savedErrno
2. `UMQ_ERR_ENODEV` + savedErrno ∈ {EINVAL, EIO} → 返回 savedErrno
3. 否则查表: 命中 → 映射 errno;未命中 → savedErrno(若>0),否则 EIO
4. 例外 `GET_STATE` 绕过以上全部

### op 标注规则

- 共享调用点(同一 UMQ API 多处调用)取枚举最小值;独立调用点取实际流程 op
- 共享调用点实例: `umq_bind`(connector:440 op=CONNECT / acceptor:169 op=ACCEPT)、`umq_dev_add`(backend init op=CONNECT / acceptor op=ACCEPT)、`umq_rearm_interrupt`(建立 CONNECT / TX WRITEV / RX READV)、`umq_post`(PrefillRx CONNECT / TX WRITEV / RX refill READV)

## 特有陷阱

1. **UmqApi adapter 后端无 `_ptr`** — 只能 `MOCKER_CPP(::umq_xxx)`;`UmqApi::xxx_ptr` 赋值仅 dlopen 后端存在(未启用),写了编译不过
2. **`UBS_ENABLE_SHARE_JFR` 默认 `true`** — 测试 SetUp 必须显式 `GlobalSetting::UBS_ENABLE_SHARE_JFR = false`,否则走 share 路径
3. **Share-JFR 双 handle 语义** — `PrefillRx` 本地变量 `umq_handle` 在 share 模式下解析为 `share_umq_handle_`(主 UMQ);等 ready 逻辑必须查 `umq_handle_`(子 UMQ,新创建需 IDLE→READY)。提取 `WaitUntilReady` 之类子函数时传 `umq_handle_` 成员,不传本地变量
4. **`DpRearmTxInterrupt` 成功路径不走 Convert** — `umq_rearm_interrupt` ret==0 时直接设 errno=EAGAIN 返回 -1;仅 ret≠0 走 Convert(WRITEV)。`DpRearmTxInterrupt` 在 `umq_data_tx_ops.h:96`
5. **`UmqBackend::UMQ_INITED` 是 static bool** — SetUp 重置 false,否则跨测试状态污染
6. **方法名已演进**(旧文档失效): `PrefillRx` 现属 `UmqConnHelper`(umq_conn_helper.h:28);数据路径现为 `PollRx`/`RearmRxInterrupt`/`GetAndAckEvent`/`UmqPollAndRefillRx`/`PollTx`/`PollUmqTx`/`DoUmqTxPoll`。写测试前 grep 验证

## 测试范例

- `umq_socket_connector_test.cpp` — ops 级完整模板: LibcApi `xxx_ptr` 替换、connector 状态机(`PrepareConnect_*` 用例组)、`SetLibcApiPtrsToNull()` 清理函数
- `umq_tx_helper_multi_level_test.cpp` — 全局 C 函数 mock + fixture 持有被测对象成员

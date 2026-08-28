# Core 模块测试附录 (csrc/core/, 不含 umq/urma/)

与 `ut-gen/SKILL.md` 配合使用。通用抽象层: socket/epoll/事件/数据收发,只操作虚接口(`AcceptorOps`/`ConnectorOps`/`DataTxOps`/`DataRxOps` 等)。

## 模块范围(2026-08-24 实测)

`.h`(14): `ubsocket_bigdata.h`、`ubsocket_bigdata_order.h`、`ubsocket_buf_converter.h`、`ubsocket_core_types.h`、`ubsocket_data_rx.h`、`ubsocket_data_tx.h`、`ubsocket_event_epoll.h`、`ubsocket_proto.h`、`ubsocket_socket.h`、`ubsocket_socket_acceptor.h`、`ubsocket_socket_connector.h`、`ubsocket_socket_helper.h`、`ubsocket_tx_cqe_poller.h`、`ubsocket_wakeup_event.h`

`.cpp`(11): `ubsocket_bigdata.cpp`、`ubsocket_core_types.cpp`、`ubsocket_data_rx.cpp`、`ubsocket_data_tx.cpp`、`ubsocket_event_epoll.cpp`、`ubsocket_socket.cpp`、`ubsocket_socket_acceptor.cpp`、`ubsocket_socket_connector.cpp`、`ubsocket_socket_helper.cpp`、`ubsocket_tx_cqe_poller.cpp`、`ubsocket_wakeup_event.cpp`

注意: 不存在 `ubsocket_socket_set.*`(SocketSet 类已不存在,职责由 `ArraySet<Socket>` 承担,见 `modules/common.md`);`ubsocket_ring_buffer`/`ubsocket_qbuf_queue`/`ubsocket_spsc_ring_queue`/`ubsocket_buf_converter` 是纯头文件(在 `csrc/common/`),别在 core 找 .cpp。

## 现有测试

顶层 `unit_test/` 中与 core 相关的 target: `ubsocket_signal_handler_test`、`ubsocket_socket_helper_test`、`ubsocket_core_types_test`、`ubsocket_buf_converter_test`、`ubsocket_bigdata_proto_test`、`ubsocket_tx_unified_poller_test`、`ubsocket_degrade_api_test`、`ubsocket_socket_acceptor_test`、`ubsocket_socket_connector_test` 等(完整清单以 `unit_test/CMakeLists.txt` 为准)。

## 特有模式与陷阱

1. **系统调用直接 `MOCKER_CPP(::xxx)`** — 本模块没有 OsAPiMgr 包装类(旧文档描述已过时),`poll`/`eventfd_write` 等全局 C 函数直接 mock(实测: `MOCKER_CPP(::poll).stubs().will(invoke(&FakePollSleep15ms))`、`MOCKER_CPP(::eventfd_write).expects(exactly(0))`)
2. **精确调用次数断言** — 用 `.expects(exactly(N))` / `.expects(once())`,典型场景: 验证 poller 路径只调一次 `umq_poll`、`eventfd_write` 零次
3. **poller 线程与 trace** — `TxCqePoller` 周期轮询,走 `DrainTxCqe` 独立路径(trace=nullptr)避免 SplitTrace 爆炸;测试直接操作 private 成员需要 `-fno-access-control`(顶层 target 按需加,实例: `ubsocket_tx_unified_poller_test` 的 CMake 块)
4. **纯 TCP 兼容性** — 通用层必须保持未放入 `ArraySet<Socket>` 的 fd 语义不变;涉及 epoll 语义的测试要覆盖"非托管 fd 透传"路径
5. **`epoll_event_num_` 原子协调** — `ubsocket_event_epoll.cpp`(550 行)与旧文档描述的简单包装差异大;写测试前先读实现,别照旧 skill 描述写
6. **虚接口成员函数必须 `MOCKER_CPP_VIRTUAL(实例, &Class::method)`** — 本模块只操作虚接口(`AcceptorOps`/`ConnectorOps`/`DataTxOps`/`DataRxOps`)。虚成员函数不能 `MOCKER_CPP(&Class::method)`(member-pointer 编码成 vtable 偏移,打桩即 SEGV);须用 `MOCKER_CPP_VIRTUAL` 从实例 vtable 槽位取真实地址后函数级打桩(实测: `ubsocket_socket_connector_test.cpp` 对 `UmqConnectorOps::PrepareConnect/Negotiate/CreateSocketResources`;`umq_conn_helper_test.cpp` 对纯虚 `EpollRunner::Start`)

## 测试范例

- `ubsocket_tx_unified_poller_test.cpp` — 成员函数 mock(`MOCKER_CPP(&UmqTxOps::DoUmqTxPoll)`)、精确次数断言、`LibcApi::close_ptr` 保存/恢复路由到真实 `::close`
- `ubsocket_socket_helper_test.cpp` — 类静态方法 mock(`MOCKER(&LibcApi::recv)`)与全局 C 函数 mock 混合使用
- `ubsocket_socket_connector_test.cpp` — 虚接口成员函数 `MOCKER_CPP_VIRTUAL(ops, &UmqConnectorOps::xxx)` 打桩 + `expects(never()/exactly(1))` 断言各建链阶段调用次数;`LibcApi::fcntl_ptr` 逐函数替换覆盖阻塞/非阻塞分支

## 边界清单

(占位——本模块首次认领时填写) 列出文件内**边界敏感类判定点**的具体实例(规则见 `ut-gen/SKILL.md` §2 质量加固目标;core 层候选: 长度截断如 `RecvLengthPrefixed` 的 body_len vs obj_size、版本/协议协商、fd 容量上限)。评审按此清单核对边界值 + 相邻值用例;认领时发现的新边界判定点先登记再写用例。

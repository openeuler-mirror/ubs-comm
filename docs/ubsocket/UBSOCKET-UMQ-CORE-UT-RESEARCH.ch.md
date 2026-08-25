# UBSocket UMQ Core UT 前期调研

> 本文件是 `csrc/core/umq/` 下**除 `umq_socket*` 与 `*_epoll_runner_ops*` 之外**文件的 UT 补充工作调研报告。
> 全部论断基于源码一级资料,标注 `文件路径:行号`。覆盖率数字来源与日期见 [§5 覆盖率汇总](#5-覆盖率汇总)。
> 政策: 每模块行 ≥80% / 分支 ≥50%(`docs/adr/0001-coverage-policy-per-module-80-50-no-cap.md`)。

## 1. 目标范围清单

源码目录: `src/ubsocket/csrc/core/umq/`(下文路径省略此前缀)。

| # | .cpp | 行数 | 对应 .h |
|---|------|------|---------|
| 1 | `umq_backend.cpp` | 584 | `umq_backend.h`(含 inline 类 `UmqZeroCopyAllocator`) |
| 2 | `umq_buffer_receive_queue.cpp` | 366 | `umq_buffer_receive_queue.h` |
| 3 | `umq_conn_helper.cpp` | 270 | `umq_conn_helper.h` |
| 4 | `umq_data_rx_ops.cpp` | 457 | `umq_data_rx_ops.h` |
| 5 | `umq_data_tx_ops.cpp` | 864 | `umq_data_tx_ops.h` |
| 6 | `umq_errno_converter.cpp` | 139 | `umq_errno_converter.h`(冻结,见 §6.6) |
| 7 | `umq_setting.cpp` | 476 | `umq_setting.h` |
| 8 | `umq_tp_wait_queue.cpp` | 120 | `umq_tp_wait_queue.h` |
| 9 | `umq_transport_pool.cpp` | 389 | `umq_transport_pool.h` |
| 10 | `umq_tx_helper.cpp` | 541 | `umq_tx_helper.h` |

| # | 纯头文件(.h,无 .cpp) | 行数 | 内容形态 |
|---|----------------------|------|---------|
| A | `umq_bounded_seq.h` | 161 | header-only 模板 (`UmqBoundedSeqTraits`/`UmqSocketBoundedSequence`) |
| B | `umq_buf_converter.h` | 72 | header-only (`UmqIovConverter`/`UmqBufferConverter`) |
| C | `umq_eid_table.h` | 348 | header-only (`UmqEidTable`/`EidRegistry`/`RouteListRegistry`/`MainUmqState`) |
| D | `umq_epoll_ops.h` | 29 | header-only,死代码(见 §6.9) |
| E | `umq_intrusive_buf_queue.h` | 158 | header-only SPSC 侵入式队列 (`UmqIntrusiveBufQueue`) |
| F | `umq_qbuf_list.h` | 79 | 纯宏(无可执行行,无需 UT) |

## 2. 现有测试与目标文件的对应关系

### 2.1 target 编译构成(`src/ubsocket/unit_test/umq/CMakeLists.txt`)

| target | 编入源文件 | 链接 | 覆盖的目标文件 |
|--------|-----------|------|---------------|
| `umq_errno_converter_test` | 仅 `umq_errno_converter_test.cpp` + `umq_errno_converter.cpp`(CMakeLists:21-24) | 仅 `GTest::gtest_main`(CMakeLists:20),不链 mockcpp | `umq_errno_converter.*` |
| `umq_socket_connector_test` | 仅测试 .cpp(CMakeLists:41-43) | `ubsocket_static` + `boundscheck` + `mockcpp`(CMakeLists:38-40) | `umq_socket_connector.*`(不在目标范围) |
| `umq_setting_multi_level_test` | 仅测试 .cpp(CMakeLists:58-60) | `ubsocket_static` + `mockcpp`(CMakeLists:55-57) | `umq_setting.cpp` 部分公共 API |
| `umq_tx_helper_multi_level_test` | 仅测试 .cpp(CMakeLists:74-76) | `ubsocket_static` + `mockcpp`(CMakeLists:71-73) | `UmqTxHelper::DataToBlock` 单函数 |
| `umq_zcopy_allocator_multi_level_test` | 仅测试 .cpp(CMakeLists:90-92) | `ubsocket_static` + `mockcpp`(CMakeLists:87-89) | `umq_backend.h` 内 `UmqZeroCopyAllocator` |

要点:

- **`umq_zcopy_allocator_multi_level_test` 测的是什么**: 被测对象是 `umq_backend.h:52-135` 内联定义的 `UmqZeroCopyAllocator`(无单独 .cpp 文件,这就是目录里找不到 `umq_zcopy_allocator.*` 的原因)。8 个用例(`umq_zcopy_allocator_multi_level_test.cpp:117-273`): `allocate` 的 4 种 pool type + 分配失败;`deallocate` 的 null 指针 / 正常路径 / `block->data==nullptr` 逃逸路径 / 二次 `umq_data_to_head` 间接路径。全部用 `MOCKER_CPP(::umq_buf_alloc)` / `MOCKER_CPP(::umq_data_to_head)` / `MOCKER_CPP(::umq_buf_free)` mock 全局 C 函数。
- 除 `umq_errno_converter_test` 外,其余 target 都链 `ubsocket_static`(libubsocket 全量静态库),因此**测试执行时可能顺带执行到目标文件**——这是 `umq_data_tx_ops.cpp`/`umq_tx_helper.cpp` 那 4.7%/5.4% 低覆盖率的来源,但都不是有意覆盖。
- **历史遗留**: `umq_setting_multi_level_test.cpp` 在顶层 `src/ubsocket/unit_test/CMakeLists.txt:158-190` 被重复注册为 `ubsocket_umq_setting_multi_level_test`(不链 mockcpp,仅 `ubsocket_static` + `boundscheck` + `gtest_main`),与 `umq/CMakeLists.txt:45-60` 的 `umq_setting_multi_level_test` 编同一份源码。新测试不要学这个模式。

### 2.2 目标范围外的测试也在贡献覆盖(实测数据,见 §5)

| 测试文件(非 umq 目录) | 顺带覆盖的目标文件 |
|----------------------|-------------------|
| `unit_test/ubsocket_bitset_lock_seq_test.cpp` | `umq_bounded_seq.h`(85.7% 行覆盖率来源) |
| `unit_test/ubsocket_tx_unified_poller_test.cpp` | `umq_data_rx_ops.h`/`umq_data_tx_ops.h` 内联构造体 + `umq_data_tx_ops.cpp` 的 23 行 |

## 3. 外部依赖与可 mock 点总览

所有目标文件的外部依赖分三类:

1. **UmqApi**(`under_api/dl_umq_api.h`): 全局 C 函数指针封装。测试只能 `MOCKER_CPP(::umq_xxx)`(adapter 后端无 `_ptr`,`UmqApi::xxx_ptr` 赋值编译不过——见 `.opencode/skills/ut-gen/modules/umq.md` 陷阱 1)。
2. **LibcApi**(`under_api/dl_libc_api.h`): `LibcApi::shutdown`(`umq_data_rx_ops.cpp:365`、`umq_data_tx_ops.cpp:653/665`、`umq_tx_helper.cpp:501`);`LibcApi::close`(`umq_transport_pool.cpp:313`);`LibcApi::open` 为 variadic 需用 `open_ptr` 替换。测试需 `LibcApi::Load()` 或逐个设 `_ptr`。
3. **进程内组件**: `EpollRunnerFactory`/`EpollRunnerBase`(`umq_backend.cpp:515`、`umq_conn_helper.cpp:214`、`umq_transport_pool.cpp:305/365/286`)、`TxCqePoller`(`umq_data_tx_ops.cpp:286/301/302/451/452/751`、`umq_transport_pool.cpp:77`)、`UmqEidTable`/`UmqTpWaitQueue`/`Statistics::ProbeManager`/`ArraySet<Socket>`/`PortCooldownManager`/`Validator` 等单例。

## 4. 逐文件分析

### 4.1 `umq_backend.cpp` / `umq_backend.h`

**职责**: UMQ 全局初始化/反初始化(`Init`/`UnInit`),设备发现(`AddUbDev`/`FindDevName`/`FindDevEid`),bonding 主 UMQ 创建与预填充(`CreateShareMainUmq`/`PrefillShareMainUmq`/`InitShareJfrMonitering`),share-JFR 中断 fd 注册;`UmqZeroCopyAllocator`(inline)为零拷贝分配器适配。

**关键函数**: `Init`(`.cpp:35-192`)、`UnInit`(:222-235)、`UmqCleanup`(:194-203)、`AddUbDev`(:237-290)、`FindDevName`(:292-334)、`FindDevEid`(:336-370)、`CreateShareMainUmq`(:372-490)、`PrefillShareMainUmq`(:492-511)、`InitShareJfrMonitering`(:513-581)。

**UMQ API 依赖**: `umq_init`(:90)、`umq_dev_add`(:278)、`umq_dev_info_list_get`/`_free`(:296/332/340/350)、`umq_create`(:486)、`umq_destroy`(:212)、`umq_uninit`(:201)、`umq_stats_perf_start`/`_reset`/`_tp_perf_start`/`_tp_perf_stop`(:131/142/152/197)、`umq_interrupt_fd_get`(:522/553)。

**errno 处理**: `Convert(UmqOperation::CONNECT, ...)`(:93/134/145/155/281/525/556);`ConvertHandleResult(UmqOperation::BIND_INFO_GET, ...)`(:299/343)。Init 阶段统一走 CONNECT。

**边界敏感判定点**:
- 重复初始化守卫 `UMQ_INITED`(:40,static bool,测试需 SetUp 置 false——AGENTS.md 已知陷阱)。
- 设备名长度: `UMQ_DEV_NAME.length() >= DEV_NAME_STR_LEN_MAX`(64,`common/ubsocket_defines.h:196`)(:253);`UMQ_DEV_NAME.size() >= UMQ_DEV_NAME_SIZE`(:325);`sprintf` 返回值 `ret < 0 || ret >= UMQ_DEV_NAME_SIZE`(:263-264,截断判定)。
- 设备名前缀分支: `strncmp(name, "udma", 4) == 0`(:246)、`strstr(name, "bonding_dev")`(:269)、`strcmp(name, "bonding_dev_0")`(:311)。
- `devCount <= 0`(:297/341)、`bondingIndex == -1 || bondingIndex > devCount || eid_cnt == 0`(:319)。
- trans mode switch `UMQ_TRANS_MODE_IB/UB/default`(:99-110)。
- 路由表: `route_num` 循环、`unique_chip_ids` 去重、`targetChipId = UINT32_MAX` 哨兵(:390-397);`used_ports` 按 chip/die/port 排序 + `value` 去重(:410-437)。
- `strncpy(...) == nullptr` 检查(:450/456)。

**现状覆盖**: .cpp 0.0%(无任何测试触碰);`umq_backend.h` 84.9% 行 / 75.0% 分支(全部来自 `umq_zcopy_allocator_multi_level_test`)。

### 4.2 `umq_buffer_receive_queue.cpp` / `umq_buffer_receive_queue.h`

**职责**: 每链路接收队列。在序/乱序两条路径: 在序包直接入侵入式 SPSC 环(`receive_queue_`),乱序包进懒创建 `FastHeap`(`out_of_order_queue`),超过 gap/超时触发熔断回灌。

**关键函数**: `ComputeQueueDepth`(:32-37)、构造(:39-58)、`Enqueue`(:112-134)、`DequeueBatch`(:136-155)、`EnqueueInOrder`(:169-223)、`ProcessNormalInOrder`(:253-302)、`CheckAndTriggerMeltdown`(:304-358)、`PushChainToRing`(static,:89-110)、`FlushReceiveQueueInternal`(:239-251)、`FlushOooQueueInternal`(:225-237)。

**UMQ API 依赖**: 仅 `UmqApi::umq_buf_free`(多处)和 `GetCurrentTimeNs` 的 `clock_gettime`(`.cpp:23`,aarch64 下走 `cntvct_el0` 汇编:17-20)。**外部依赖极少,是目标范围里最容易测的 .cpp**。

**errno 处理**: 无 Convert 调用;错误经 `OpResult` 枚举(`umq_buffer_receive_queue.h:28-33`: `OK`/`ERROR=-EPERM`/`QUEUE_FULL=-ENOBUFS`/`MELTDOWN_TRIGGERED=-EPIPE`)。

**边界敏感判定点**(§边界清单新候选):
- 队列深度 2 的幂取整: `queue_depth <= 1 ? 1 : 1ULL << (64 - clzll(queue_depth-1))`(:36);`QUEUE_DEPTH_FACTOR=1.2`(h:100)。
- O3 深度截断: `o3_queue_depth > queue_depth` → clamp 到队列容量(:50-53);`o3_max_depth_` 懒创建时 `min(O3_QUEUE_INIT_DEPTH=4, o3_max_depth_)`(:66)。
- 队列满/空: 环 Push 满 → `QUEUE_FULL` + `pending_error_` 置位(:175-179/127-129);乱序堆满 → `QUEUE_FULL`(:213-220);`DequeueBatch` 在 `pending_error_ != OK` 时反复返回错误(:149-151)。
- 熔断: `gap > m_max_ooo_gap`(:310)与 `now - m_ooo_start_time_ns > m_ooo_timeout_ns`(:311-312,默认 `UMQ_O3_TIMEOUT_MS=60000`);熔断回灌中环溢出 → 丢弃剩余乱序包 + `QUEUE_FULL`(:336-349)。
- 序列号: `gap > UmqSeqTraits::MAX_WINDOW` 丢包(:189);`status >= UMQ_FAKE_BUF_FC_UPDATE || raw_sn == UMQ_PROBE_USER_DATA_ID` 快路径(:174)。
- 参数校验: `DequeueBatch` 的 `buffers==nullptr || max_count==0 || dequeued_count==nullptr`(:139);`Enqueue(nullptr)`(:114);`is_shutdown_` 拒绝(:118-122/144-147)。
- `IsInitialized()` 恒返回 true(:83-87,历史残留,无分支价值)。

**现状覆盖**: .cpp 0.0%;h 仅 4 行可执行,0.0%。

### 4.3 `umq_conn_helper.cpp` / `umq_conn_helper.h`

**职责**: 连接侧纯逻辑 + 建链辅助。`GetTpInfo`/`GetTargetChipId` 为纯函数;`PrefillRx`/`GetLeftPostRxNum`/`GetRouteList`/`RegisterSharedJfrForRead`/`GetDevEid`/`NewBaseUmqCreateOptions` 走 UMQ API。

**关键函数**: `GetDevEid`(:22-47)、`PrefillRx`(:49-105)、`GetLeftPostRxNum`(:107-124)、`NewBaseUmqCreateOptions`(:126-156)、`GetTpInfo`(:158-177)、`GetRouteList`(:179-210)、`RegisterSharedJfrForRead`(:212-250)、`GetTargetChipId`(:252-266)。

**UMQ API 依赖**: `umq_dev_info_get`(:26)、`umq_post`(:87)、`umq_cfg_get`(:113)、`umq_get_route_list`(:194)、`umq_interrupt_fd_get`(:221)。进程内依赖: `EpollRunnerFactory`(:214)、`UmqShareJfrEpollRunnerOps::ExtContext`(:243)。

**errno 处理**: `Convert(UmqOperation::CONNECT, ...)`(:30/93/198/225),建链上下文统一 CONNECT。

**边界敏感判定点**(§边界清单新候选):
- `PrefillRx`: `left_post_rx_num == 0` → 错误(:52);批量上限 `left > UMQ_POST_BATCH_MAX(256) ? UMQ_POST_BATCH_MAX : left`(:61);`do-while ((left_post_rx_num -= cur_post_rx_num) > 0)` 循环(:102)。
- `GetTpInfo` 四分支 + 默认报错(:160-176);`NewBaseUmqCreateOptions` 中 `trans_mode_str[trans_mode]` 以枚举直接索引(:145-146,**先于** GetTpInfo 校验,`trans_mode > RC_CTP` 会越界——只影响日志)。
- `GetRouteList`: `route_num == 0` → 错误(:205)。
- `GetTargetChipId`: socket_id 未找到 → `UINT32_MAX`(:256-258);`index >= chip_id_list.size()` 越界 → `UINT32_MAX`(:260-263)。
- 优先级: `UMQ_LINK_PRIORITY != UBSOCKET_LINK_PRIORITY_NOT_SET` → 置 `UMQ_CREATE_FLAG_PRIORITY`(:140-143)。
- `RegisterSharedJfrForRead`: `umq_interrupt_fd_get` 返回 `< 0`(:222);`AddEpollEvent` 非 0(:245)。

**现状覆盖**: .cpp 0.0%。(注意: `umq_socket_connector_test.cpp:301-336` 的 `GetTargetChipId_*` 用例测的是 `UmqConnectorOps::GetTargetChipId`,不是本文件 `UmqConnHelper::GetTargetChipId`,别混。)

### 4.4 `umq_data_rx_ops.cpp` / `umq_data_rx_ops.h`

**职责**: RX 数据通路。`PollRx` 处理共享 JFR 弹出/`umq_poll` 的 qbuf: 探测包、流控/错误状态、`block_cache_` 记账;`UmqPollAndRefillRx` 维护 RX 窗口;`FlushRx` 关闭时排空。

**关键函数**: `PollRx`(:23-111)、`GetQbuf`(:122-135)、`UmqPollAndRefillRx`(:137-198)、`HandleBadQBuf`(:200-223)、`GetAndAckEvent`(:225-250)、`HandleErrorRxCqe`(:252-367)、`RearmRxInterrupt`(:369-388)、`PollSubUmqRx`(:390-405)、`FlushRx`(:407-454)、`DataToBlock`(:113-120)。

**UMQ API 依赖**: `umq_poll`(:142/395/427)、`umq_post`(:180)、`umq_get_cq_event`(:229)、`umq_ack_interrupt`(:245)、`umq_rearm_interrupt`(:377)、`umq_buf_free`、`umq_data_to_head`(:115)。进程内依赖: `UmqSocket::GetAndPopQbuf`(:128)、`Statistics::ProbeManager`(:61)、`sock->State/NotifyReadable`、`LibcApi::shutdown`(:365)。

**errno 处理**: `Convert(UmqOperation::READV, ...)`(:148/186/236/380);`ConvertBufStatus(UmqOperation::READV, ...)`(:255)。RX 数据通路统一 READV。

**边界敏感判定点**(§边界清单新候选):
- 探测包判定: `opcode == UMQ_OPC_SEND_IMM && imm.user_data == UMQ_PROBE_USER_DATA_ID(0xFFFFFF)`(:59)。
- CQE 状态分支: `status != 0` 时 `>= UMQ_FAKE_BUF_FC_UPDATE` 的三种细分(:72-93);`HandleErrorRxCqe` 的 ~20 个 status case 大 switch(:260-357)。
- 窗口阈值: `(UBS_RX_DEPTH - rx_queue_avail_num_) > TX_REFILL_THRESHOLD(32)` 触发 refill(:157);refill 失败不致命,`poll_num==0 && rx_queue_avail_num_==0` 才整体失败(:143)。
- ack 批量: `(ack_event_num_ += events) >= GET_PER_ACK(32)`(:243)。
- `RearmRxInterrupt`: `UMQ_TP_TYPE == POOL` 直接 OK(:371);`ret < 0` 才 Convert(:378)。
- `FlushRx`: 超时熔断 `SocketConnHelper::IsTimeout`(:419);循环条件 `Type() != SOCK_TYPE_COUNT && poll_total_cnt < rx_queue_avail_num_`(:449);泄漏计数 `(avail -= total) > 0`(:451)。
- `HandleBadQBuf` 的 `while (cur_qbuf != bad_qbuf)` + `rest_size` 递减(:205-215)。

**现状覆盖**: .cpp 0.0%;h 8 行可执行 87.5%(仅内联构造体,来自 `ubsocket_tx_unified_poller_test`)。

### 4.5 `umq_data_tx_ops.cpp` / `umq_data_tx_ops.h`

**职责**: TX 数据通路。`PostSend` 把 brpc iov/buffer 转成 umq WR 链(seq/solicited/unsignaled 标记),`umq_post` 失败按 EAGAIN/ETIMEDOUT/EFLOWCTL/EMLINK/ENOBUFS 分流;`PollTx`/`DoUmqTxPoll` 回收 TX CQE;`FlushTx` 关闭排空;`AllocTxBuf` 分配。

**关键函数**: `AllocTxBuf`(:31-45)、`PostSend`(:161-481)、`PollTx`(:483-522)、`GetAndAckEvent`(:536-566)、`PollUmqTx`(:568-583)、`PollUmqTxOnce`(:585-592)、`ForceDrainTx`(:594-600)、`QuickPollTx`(:602-609)、`WakeUpTx`(:611-619)、`Writable`(:621-641)、`DoUmqTxPoll`(:643-686)、`DpRearmTxInterrupt`(:688-707)、`HandleBadQBuf`(:723-767)、`FlushTx`(:769-860)、`DataToBlock`(:709-716)、`ProcessTracePacket`(:47-159)。

**UMQ API 依赖**: `umq_buf_alloc`(:34)、`umq_post`(:281)、`umq_poll`(经 `UmqTxHelper::PollUmqTx`,:660-661)、`umq_get_cq_event`(:541)、`umq_ack_interrupt`(:557)、`umq_rearm_interrupt`(:562/692)、`umq_data_to_head`(:711)、`umq_buf_free`。进程内依赖: `TxCqePoller`(MarkActive/NotifyInflight/NotifyPosted)、`UmqTpWaitQueue::Enqueue`(:360)、`PortCooldownManager::MarkPortInCooldown`(:681)、`LibcApi::shutdown`(:653/665)、`UmqTxHelper`(PollArgs/PollUmqTx,:660)。

**errno 处理**: `Convert(UmqOperation::WRITEV, ...)`(:308/467/700);`GetAndAckEvent` 用 WRITEV(:548)。TX 数据通路统一 WRITEV。

**边界敏感判定点**(§边界清单新候选):
- WR 分组: `++sge_idx >= TX_SGE_MAX(1) || moved_total_len >= io_buf_size(4064)` 切分 WR(:222);`moved_total_len == 0` 跳过空 WR(:227-231)。
- solicited 阈值: `tx_queue_avail_num_ == 1 || i+1 == batch`(:246)、`unsolicited_wr_num_ > TX_REPORT_THRESHOLD(1) || unsolicited_bytes_ > TX_UNSOLICITED_BYTES_MAX(1MB)`(:249)。
- unsignaled 批量: `++unsignaled_wr_num_ >= TX_REPORT_THRESHOLD(1)` → `complete_enable=1`(:263-268)。
- `umq_post` 错误分流(:304-387): `bad_qbuf==nullptr` 分支(:463-478)、EAGAIN 全败/部分(:309-341,`SetNotWritableReadyIfUnchanged` CAS 语义)、ETIMEDOUT → EIO(:342-346)、`ret==-UMQ_ERR_EFLOWCTL*` → EIO(:347-350)、EMLINK → 入等待队列 + EAGAIN(:351-362)、ENOBUFS(:363-379)、其余 → EIO(:380-387)。
- 全败恢复: `bad_qbuf == tx_buf_list` 时恢复 unsolicited/unsignaled 计数与 head/tail(:399-418)。
- `PollTx` 的 `compare_exchange_strong(expect_epoll_event_num_, 0)` 循环(:502-503)。
- `PollUmqTx` 循环条件 `(poll_total_cnt < TX_RETRIEVE_THRESHOLD(32) || poll_to_empty)`(:581)。
- `DpRearmTxInterrupt` 成功路径不走 Convert: `ret==0` → 直接 `errno=EAGAIN; return -1`(:693-697,AGENTS.md 已知陷阱)。
- `Writable`: RNR 反压 `IsRnrBlocked()`(:628)与 jetty `WAITING` 状态(:636)。
- `DoUmqTxPoll`: `TryRnrBlockFatal()` 断链(:651-656);CLOS 拓扑下 status ∈ {LOC_LEN, LOC_ACCESS, ACK_TIMEOUT, FC_ERR, FC_ERR_FATAL} → 全部 port 冷却(:673-684)。
- `FlushTx`: 超时熔断(:782)、PollerYield 周期(:798-805)、unsignaled 缓存 WR 释放(`cached_wr_cnt < left_wr_num` 循环,:810-854)、泄漏日志(:856-859)。

**现状覆盖**: .cpp 4.7% 行 / 2.0% 分支(LH=23,来自 `ubsocket_tx_unified_poller_test` 顺带执行);h 92.3% 行(内联构造体)。

### 4.6 `umq_errno_converter.cpp` / `umq_errno_converter.h`(冻结)

**职责**: UMQ 错误码 → Linux errno 映射(冻结文件,只读不写——AGENTS.md 红线)。

**关键 API**: `Convert`(`.cpp:17-37`)、`ConvertBufStatus`(:39-64)、`ConvertHandleResult`(:119-135)、`GetErrorDescription`(:66-86)、`GetBufStatusDescription`(:88-105);`UmqOperation` 枚举(`.h:44-53`: CONNECT/ACCEPT/WRITEV/READV/CREATE/BIND_INFO_GET/GET_STATE);三张映射表 `kCommonErrnoMappings`/`kCommonConnectAcceptBufStatusMappings`/`kWritevBufStatusMappings`/`kReadvBufStatusMappings`(`.h:151-248`)。

**errno 处理**(即本体): `Convert` 的 override 规则(`.cpp:107-117`: `UMQ_FAIL`+savedErrno∈{EINVAL,ENODEV,ENOMEM,ENOEXEC,EIO} → 返 savedErrno;`UMQ_ERR_ENODEV`+{EINVAL,EIO} → 返 savedErrno);GET_STATE 特殊路径(:23-28,不查表);未命中回退 savedErrno>0,否则 EIO。

**边界敏感判定点**: 已登记于 `ut-gen/modules/umq.md` §边界清单(3 条,全部冻结文件),无新增。

**现状覆盖**: .cpp 82.2% 行 / 100% 函数 / 88.2% 分支;h 91.7% 行 / 90% 分支。**已达标且测试存在(`umq_errno_converter_test`,546 行用例覆盖全部操作枚举与映射表),本轮不需要也不应该动它**。

### 4.7 `umq_setting.cpp` / `umq_setting.h`

**职责**: UMQ 配置。env 解析(`LoadEnv`,22 个 `UBSOCKET_*` 环境变量)、规则注册(`AddRules`)、校验(`VerifySetting`)、纯函数(尺寸/分类/合并)。

**关键函数**: `AddRules`(:97-136)、`LoadEnv`(:138-263)、`VerifySetting`(:265-305)、`Init`(:307-328,private,friend `UmqBackend`)、`BlockSizeToBytes`(:330-354)、`GetIOBufSizeByClass`(:361-367)、`GetIOBufSize`(:369-372)、`GetRXBufCountsByClass`(:374-380)、`CountRXBufByClass`(:382-405)、`MergeBufLists`(:407-425)、`FloorMask`(:427-430)、`BlockTypeFromStr`(:437-443)、`TinyBlockSizeFromStr`(:445-459)、`SchedulePolicyFromStr`(:462-473)。

**UMQ API 依赖**: 无。进程内依赖: `GlobalSetting::GetEnvAndValidate`、`Validator::Instance()`(加规则/校验)。

**errno 处理**: 无 Convert;`VerifySetting` 失败直接 `errno = EINVAL`(:319)。

**边界敏感判定点**(§边界清单新候选):
- `AddRules` 区间(:100-115): credit 1..1024、`UBSOCKET_POOL_MAX_SIZE` 1..6144、`UBSOCKET_LINK_PRIORITY` -1..15、`UBSOCKET_JETTY_POOL_SIZE` 1..1000、O3 超时 ≥2、各 pool depth 0..15360 等;枚举串(block type/tiny size/schedule policy/trans mode/tp type)。
- `VerifySetting`: `UMQ_MIDDLE_POOL_BLOCK_SIZE` ∈ [8K, 1M] 且 4K 对齐且 2 的幂(:274-286);`UMQ_MEM_POOL_MAX_SIZE_MB` 过 Validator(:269)。
- `GetIOBufSizeByClass`: `sc >= UMQ_SIZE_CLASS_COUNT` 回退到末位 class(:363-366);`UMQ_EXPLICIT_BLOCK_SIZES` 与 `IOBUF_DIFF` 截断。
- `CountRXBufByClass`: `data_size + headroom_size` 与 block size 比较分类,超界归入最大 class(:391-404)。
- 字符串解析回退: `TinyBlockSizeFromStr` 默认 1K(:445-459)、`SchedulePolicyFromStr` 默认 affinity_priority(:462-473)、`BlockTypeFromStr` 默认 4K(:437-443)。

**现状覆盖**: .cpp 14.4% 行 / 43.8% 函数 / 5.3% 分支。已覆盖的是公共纯函数(GetIOBufSize*、GetRXBufCountsByClass、CountRXBufByClass、FloorMask,来自 `umq_setting_multi_level_test`);`AddRules`/`LoadEnv`/`VerifySetting`/`Init`(private)与字符串解析函数 0 覆盖。

### 4.8 `umq_tp_wait_queue.cpp` / `umq_tp_wait_queue.h`

**职责**: jetty 资源等待队列(EMLINK 时挂起 socket,FC-return 时挂起 handle),`WakeUp` 按释放数唤醒。

**关键函数**: `Enqueue(SocketPtr)`(:19-37)、`Enqueue(uint64_t)`(:103-116)、`TryWakeupOne`(:39-70)、`WakeUp`(:72-101)。元素类 `UmqTpWaitQueueElement`(h:31-63)。

**UMQ API 依赖**: 无直接调用。进程内依赖: `UmqSocket`(`TryAcquireForWaiting`/`ResetToIdle`/`RxQueueEmpty`/`NotifyReadable`/`NotifyWritable`,可 mockcpp mock 类方法)、`UmqTxHelper::PollUmqTxForFcReturn`(:64/94)。

**errno 处理**: 无 Convert。

**边界敏感判定点**(§边界清单新候选):
- `WakeUp(wakeUpNum)`: `wakeUpNum > UMQ_TP_POOL_SIZE(800)` → 直接返回 0(:74);`MultiPop` 实际弹出数 `count`。
- `Enqueue(sock)`: null 检查(:21-24);`TryAcquireForWaiting()` 失败 → 不排队返回 OK(:26-36);`Push` 失败 → `ResetToIdle` + UBS_ERROR(:31-33)。
- `Enqueue(handle)`: `UMQ_INVALID_HANDLE` → UBS_ERROR(:105-113)。
- 元素类型三分支: `UMQ_SOCKET`/`UMQ_HANDLE`/other(:51-68/81-98,other 只打日志)。
- 队列容量: `MPSCRingQueue` 容量 = `next_pow2(UBS_RX_DEPTH)`(h:84-92,`cap==0` 回退 `DEFAULT_CAPACITY=1024`,h:71)。

**现状覆盖**: .cpp 0.0%;h 14 行 0.0%。

### 4.9 `umq_transport_pool.cpp` / `umq_transport_pool.h`

**职责**: transport pool(jetty 池)预热与维护。`WarmUp` 创建池 + 注册 poller/timer/epoll 事件;`CreateOneTp` 按 affinity/round-robin 选 port 创建 TP;`RebuildTp` 故障重建。

**关键函数**: `WarmUp`(:29-95)、`CreatePool`(:97-110)、`CreateOneTp`(:138-256)、`RebuildTp`(:258-290)、`Clean`(:112-136)、`PoolSize`(:292-300)、`AddTimerEvent`(:302-360)、`AddTransportEpollEvent`(:362-386)。

**UMQ API 依赖**: `umq_transport_pool_resource_create`(:238)、`_modify`(:124/276)、`_destroy`(:129/281)、`umq_interrupt_fd_get`(:248)、`umq_transport_pool_eventfd_get`(:370)。进程内依赖: `EpollRunnerFactory`(TRANSPORT_POOL_TX/EVENT_RUNNER,:305/365/286)、`UmqConnHelper::GetRouteList`(:60)、`TxCqePoller::RegisterOrphanSweep`(:77)、`LibcApi::close`(:313)、`timerfd_create/timerfd_settime`(libc,可直接 mockcpp)。

**errno 处理**: 无 Convert(include 了 `umq_errno_converter.h` 但未使用,仅 errno 直传日志)。

**边界敏感判定点**(§边界清单新候选):
- `CreatePool`: `pool_size` 循环,成功计数(:97-110);`WarmUp` 已预热去重 `umq_tp_pool.count(main_umqh)`(:54)。
- `WarmUp`: 非 RM 模式或非 POOL 提前返回(:50-52);`unifiedEnabled` 走 `RegisterOrphanSweep` 否则 `AddTimerEvent`(:72-85);任一失败 → `Clean()`。
- `CreateOneTp`: affinity 分支 `aff_ports.empty()` → 错误(:174-177);`all_ports.empty()` → 错误(:190-193);`aff_rr_num_ %= aff_ports.size()` / `rr_num_ %= all_ports.size()` 轮转(:179/195);port 去重保序(:209-219);`tp_idx == UINT32_MAX` → 错误(:239);`fd < UBS_OK` → 错误(:249)。
- `RebuildTp`: 池空/umq 不存在/tp_idx 不存在三查(:261-275);modify/destroy 返回负 → 错误。
- `AddTimerEvent`: `timerfd_create < 0`(:308)、`tx_epoll_event` 分配失败(:320-323)、`timerfd_settime < 0`(:343-346)、`AddEpollEvent < 0`(:352);ScopeExit 双重清理语义(:312-315/324-327/357-358)。
- `Clean`: 池空直接 OK(:114-117);`resource_modify < 0` continue、`resource_destroy < 0` 记日志(:124-132)。

**现状覆盖**: .cpp 0.0%;h 7 行 0.0%。

### 4.10 `umq_tx_helper.cpp` / `umq_tx_helper.h`

**职责**: TX CQE 轮询通用逻辑(被 `UmqTxOps::DoUmqTxPoll`、FC-return 轮询复用)。`PollUmqTxInternal` 分发 CQE: bigdata 完成 / RNR 软反压 / 错误 / 探测包 / 正常 WR;`ProcessTxCqe` 沿 qbuf 链 DecRef + 释放;`PollUmqTxForFcReturn` 无 socket 上下文轮询。

**关键函数**: `PollUmqTxInternal`(:27-175)、`ProcessTxCqe`(:177-235)、`HandleTxCqeError`(:237-248)、`HandleProbePacket`(:250-260)、`LogTxCqeErrorMsg`(:262-399)、`ProcessErrorTxCqe`(:401-433)、`HandleRnrNotify`(:435-469)、`DataToBlock`(:471-478)、`PollUmqTxForFcReturn`(:480-537);模板 `PollUmqTx`(h:57-70)、`PollArgs`(h:39-53)。

**UMQ API 依赖**: `umq_poll`(:37)、`umq_buf_free`、`umq_data_to_head`(:473)。进程内依赖: `UbsBigdata::HandleTxCompletion`(:78)、`UmqTpWaitQueue::WakeUp`(:167)、`ArraySet<Socket>`(:134/367/491)、`UmqSocket` 的 RNR 状态机(`IsRnrBlocked`/`SetRnrBlocked`/`OnRnrRecover`/`OnRnrEnter`/`OnRnrTimeout`/`ReadyAndExchange`)、`PortCooldownManager`(:515)、`LibcApi::shutdown`(:501)。

**errno 处理**: `Convert(UmqOperation::WRITEV, ...)`(:47/522);`ConvertBufStatus(UmqOperation::WRITEV, ...)`(:265)。TX 通路统一 WRITEV。

**边界敏感判定点**(§边界清单新候选):
- `PollUmqTxInternal` 无效 CQE 判定: `buf[i]==nullptr || status != 0 || qbuf_ext==nullptr || user_ctx==nullptr`(:92-93);status!=0 → `error_cb.invoke` + `HandleTxCqeError`(:102-105)。
- 静默轮询: `silent_poll_err && poll_num < 0` → Convert 后 `errno == EMLINK` 分支只打 DEBUG(:45-59)。
- RNR 软反压: `status == UMQ_BUF_RNR_RETRY_CNT_EXC_ERR && UBS_RNR_BACKPRESSURE_ENABLED`(:87-91);`HandleRnrNotify` 首/重复进入(first_entry,:448-460),**不释放 buf**(:463-468 注释: bonding 重发会 double free)。
- `ProcessTxCqe`: `left_size` 递减循环(:192-211),`is_coalesced_small` 跳过 DecRef(:195-201);`wr_first_buf == nullptr` → -1(:220-223)。
- `LogTxCqeErrorMsg` 的 status 大 switch(:273-297 桶归类 + :306-398 日志分支),含 `UMQ_BUF_RNR_RETRY_CNT_EXC_ERR_FATAL` 的 `OnRnrTimeout` 路径(:358-372)。
- `ProcessErrorTxCqe`: `status >= UMQ_FAKE_BUF_FC_UPDATE` → 直接 free 不走链(:403-406)。
- `PollUmqTxForFcReturn`: `silent_poll_err = (UMQ_TP_TYPE == POOL)`(:486);`ret < 0` 时 EMLINK 静默、其余 Convert + UBS_ERROR(:520-535)。

**现状覆盖**: .cpp 5.4% 行 / 3.7% 分支(仅 `DataToBlock` 的 17 行,来自 `umq_tx_helper_multi_level_test` 8 个用例);h 80.0% 行(模板 PollUmqTx 有 50% 分支覆盖)。

## 5. 覆盖率汇总

### 5.1 数据来源

| 来源 | 日期/时间 | 说明 |
|------|----------|------|
| A: `docs/ubsocket/UBSOCKET-COVERAGE-ANALYSIS.ch.md` | 快照日期 2026-08-24(文件 mtime 2026-08-25 11:11) | 唯一权威数字源,§5 逐文件 .cpp 表 + §6 零覆盖 .h 表 |
| B: `src/ubsocket/build/coverage_filtered.info` 实测 | mtime 2026-08-25 10:33(同批 `coverage_summary.txt`/`coverage_detailed.txt`) | 本次读取的实测数据,与 A 的逐文件 .cpp 数字完全一致;全局数字略新(A: 行18.1%/函数34.5%/分支10.9% vs B: 行19.4%/函数36.0%/分支11.5%) |

两来源逐文件数字一致,下文统一列出并注明"来源 A/B 一致";仅全局指标有差异。

### 5.2 目标范围逐文件覆盖率

| 文件 | 行% | 分支% | 来源 | 达标(行≥80/分支≥50)? |
|------|-----|-------|------|----------------------|
| `umq_errno_converter.cpp` | 82.2 | 88.2 | A/B 一致 | 达标(冻结,测试已存在) |
| `umq_backend.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_buffer_receive_queue.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_conn_helper.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_data_rx_ops.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_data_tx_ops.cpp` | 4.7 | 2.0 | A/B 一致 | 未达标 |
| `umq_setting.cpp` | 14.4 | 5.3 | A/B 一致 | 未达标 |
| `umq_tp_wait_queue.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_transport_pool.cpp` | 0.0 | 0.0 | A/B 一致 | 未覆盖 |
| `umq_tx_helper.cpp` | 5.4 | 3.7 | A/B 一致 | 未达标 |
| `umq_backend.h` | 84.9 | 75.0 | 仅 B(header 非零覆盖在 A 中需查 index.html) | 达标(来源: zcopy 测试) |
| `umq_bounded_seq.h` | 85.7 | 58.3 | 仅 B | 达标(来源: bitset_lock_seq 测试) |
| `umq_buf_converter.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 30 行) | 未覆盖 |
| `umq_buffer_receive_queue.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 4 行) | 未覆盖 |
| `umq_data_rx_ops.h` | 87.5 | 50.0 | 仅 B | 达标(仅内联构造体) |
| `umq_data_tx_ops.h` | 92.3 | 50.0 | 仅 B | 达标(仅内联构造体) |
| `umq_eid_table.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 98 行) | 未覆盖 |
| `umq_epoll_ops.h` | — | — | 无可执行行记录 | 死代码(见 §6.9) |
| `umq_errno_converter.h` | 91.7 | 90.0 | 仅 B | 达标(冻结) |
| `umq_intrusive_buf_queue.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 47 行) | 未覆盖 |
| `umq_qbuf_list.h` | — | — | 纯宏,无 LF 记录 | 无需 UT |
| `umq_setting.h` | — | — | 无 LF 记录(纯声明+constexpr) | — |
| `umq_tp_wait_queue.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 14 行) | 未覆盖 |
| `umq_transport_pool.h` | 0.0 | 0.0 | A/B 一致(A §6 登记 7 行) | 未覆盖 |
| `umq_tx_helper.h` | 80.0 | 50.0 | 仅 B | 达标(仅模板与 DataToBlock) |

**结论**: 目标范围内真正需要补 UT 的 .cpp 有 9 个(除冻结且达标的 `umq_errno_converter.cpp` 外,6 个零覆盖 + 3 个低覆盖);需要补的纯头文件 3 个(`umq_buf_converter.h`/`umq_eid_table.h`/`umq_intrusive_buf_queue.h`,另 `umq_tp_wait_queue.h`/`umq_transport_pool.h`/`umq_buffer_receive_queue.h` 随 .cpp 覆盖顺带覆盖)。

## 6. 补 UT 优先级建议

### 6.1 优先级排序(建议认领顺序)

| 优先级 | 文件 | 理由 | 主要 mock 点 | 已登记的边界清单(ut-gen §边界清单) |
|--------|------|------|-------------|-----------------------------------|
| P0 | `umq_buffer_receive_queue.cpp` | 208 可执行行全零;外部依赖最少(仅 `umq_buf_free` + clock_gettime);纯逻辑(seq/熔断/队列满)是边界用例富矿 | `::umq_buf_free` | 新候选: 2 的幂深度、O3 容量截断、队列满/空、熔断 gap/超时 |
| P0 | `umq_intrusive_buf_queue.h` | 47 行全零;无任何外部依赖;SPSC 入队/批量出队/容量上限纯逻辑 | 无(构造 `umq_buf_t` 堆栈对象,`qbuf_ext` 指向 `umq_buf_pro_t` 即可) | 新候选: `enq-deq >= capacity_` 返回 false |
| P1 | `umq_setting.cpp` | 14.4%→目标;env 解析/校验/字符串解析的边界(区间、幂次、对齐)已登记;现有测试只覆盖公共纯函数 | `GlobalSetting::GetEnvAndValidate`(可 mockcpp)、`Validator`(单例,可直接用) | 新候选: AddRules 区间、middle block 8K..1M/4K 对齐/2 的幂、GetIOBufSizeByClass 越界回退 |
| P1 | `umq_conn_helper.cpp` | 159 行全零;`GetTpInfo`/`GetTargetChipId`/`NewBaseUmqCreateOptions` 纯逻辑先覆盖,`PrefillRx`/`GetRouteList`/`RegisterSharedJfrForRead` 需 UMQ mock | `::umq_dev_info_get`/`::umq_post`/`::umq_cfg_get`/`::umq_get_route_list`/`::umq_interrupt_fd_get`、`EpollRunnerBase`(mockcpp 类方法) | 新候选: `left_post_rx_num==0`、`UMQ_POST_BATCH_MAX` 批量、`GetTargetChipId` 越界、trans_mode_str 索引 |
| P1 | `umq_tp_wait_queue.cpp` | 66 行全零;逻辑短;依赖 `UmqSocket` 方法(mockcpp 可 mock)与 `UmqTxHelper::PollUmqTxForFcReturn` | `UmqSocket::TryAcquireForWaiting/ResetToIdle/RxQueueEmpty/NotifyReadable/NotifyWritable`、`::umq_poll`(经 FC-return) | 新候选: `wakeUpNum > UMQ_TP_POOL_SIZE → 0`、invalid handle |
| P2 | `umq_tx_helper.cpp` | 314 行 5.4%;CQE 分发的分支面极大(status switch、RNR、probe、bigdata),但单个函数可独立测 | `::umq_poll`/`::umq_buf_free`/`::umq_data_to_head`、`UbsBigdata::HandleTxCompletion`、`ArraySet<Socket>` | 新候选: `UMQ_BUF_RNR_RETRY_CNT_EXC_ERR`+`UBS_RNR_BACKPRESSURE_ENABLED` 分支、status 大 switch |
| P2 | `umq_data_rx_ops.cpp` | 286 行全零;`PollRx` 状态机 + `UmqPollAndRefillRx` 窗口维护边界多 | `::umq_poll`/`::umq_post`/`::umq_get_cq_event`/`::umq_ack_interrupt`/`::umq_rearm_interrupt`、`UmqSocket`/`ProbeManager`(单例需注意清理)、`LibcApi::shutdown` | 新候选: refill 阈值 32、`GET_PER_ACK=32`、`rx_queue_avail_num_==0 && poll_num==0` |
| P2 | `umq_data_tx_ops.cpp` | 491 行 4.7%;`PostSend` 的 umq_post 错误分流(EAGAIN/ETIMEDOUT/EMLINK/ENOBUFS/EFLOWCTL)是核心边界 | `::umq_post`/`::umq_buf_alloc`/`::umq_get_cq_event`、`TxCqePoller`(单例)、`UmqTpWaitQueue`、`UmqTxHelper::PollUmqTx` | 新候选: solicited/unsignaled 阈值、`TX_SGE_MAX`/`io_buf_size` 切分、`bad_qbuf==tx_buf_list` 全败恢复 |
| P2 | `umq_transport_pool.cpp` | 229 行全零;依赖最重(epoll runner + timerfd + UMQ pool API),放最后 | `::umq_transport_pool_resource_*`、`::umq_interrupt_fd_get`、`timerfd_create`/`timerfd_settime`、`LibcApi::close`、`EpollRunnerBase` | 新候选: `tp_idx==UINT32_MAX`、`rr_num_ %= size` 轮转、port 去重 |
| P3 | `umq_backend.cpp` | 349 行全零;静态初始化流,全局副作用大(UMQ_INITED、LINK_SELECTION_POLICY、sysfs 读取),建议最后攻坚或拆纯函数测 | `::umq_init`/`::umq_dev_add`/`::umq_dev_info_list_get`/`::umq_create` 等全链路 + `SocketConnHelper::GetCurrentProcessSocketId`/`GetSocketIdsViaNumaSysfs` | 新候选: 设备名长度 64 上限、`devCount<=0`、sprintf 截断 |
| 冻结 | `umq_errno_converter.*` | 已达标,测试已存在,不动 | — | 已登记(3 条) |

### 6.2 头文件补测说明

- `umq_buf_converter.h`(30 行,零覆盖): `UmqIovConverter::MemCopy` 的 iov 边界(iov 耗尽、零长度 iov 跳过、`iov_offset_+len >= iov_len` 跨段)与 `UmqBufferConverter::MemCopy` 的长度截断(`m_offset+len >= m_size`)都是现成边界用例。注意通用层 `ubsocket_buf_converter_test` 测的是基类,不含这两个子类。
- `umq_eid_table.h`(98 行,零覆盖): `UmqEidTable`/`EidRegistry`/`RouteListRegistry` 是 `LeakySingleton` + `LockRegistry`,测试需注意 `EidRegistry` 是 LeakySingleton → 用例间用 `UnregisterEid()` 清理(AGENTS.md 已知陷阱)。
- `umq_intrusive_buf_queue.h` 见 P0。
- `umq_qbuf_list.h` 纯宏无需 UT;`umq_epoll_ops.h` 是死代码(见 §6.9),**不列入补测范围**。

### 6.3 其他要点

- **UmqOperation 选择**: 补测新增用例时,建链/初始化上下文(backend/conn helper)用 `CONNECT`;TX 数据通路用 `WRITEV`;RX 数据通路用 `READV`(与现有调用点一致,`ut-gen/modules/umq.md` §op 标注规则)。
- **`UBS_ENABLE_SHARE_JFR` 默认 true**: 测 RX/TX 路径时 SetUp 需显式置 false,否则走 share-JFR 分支(`ut-gen/modules/umq.md` 陷阱 2)。
- **单用例 ≤1s 约束**: `FlushRx`/`FlushTx`/`WarmUp` 含轮询/定时器逻辑,测试用 mock 返回 + 短超时,不要真等。
- **`umq_epoll_ops.h` 现状**: 声明 `UmqEventPollOps : EventPollOps`,但 `EventPollOps` 基类在当前源码树中不存在(全树 grep 无声明),文件无任何引用方(上次改动 commit `af71118e`,2026-05-30 同步重构分支)。判断为重构遗留死代码,UT 规划中应排除(或单独向维护者确认是否删除)。
- **重复注册**: 新建测试 target 只挂在 `unit_test/umq/CMakeLists.txt`,不要复刻 `ubsocket_umq_setting_multi_level_test` 的顶层重复注册模式。
- **冻结红线**: `umq_errno_converter.*` 永不修改(AGENTS.md),测试已存在且达标,本轮不产生任务。

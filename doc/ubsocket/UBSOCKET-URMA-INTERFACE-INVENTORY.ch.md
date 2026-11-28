# URMA 接口使用清单（errno 转换输入表）

> 用途：errno 转换层（`src/ubsocket/csrc/core/urma/urma_errno_converter.h`）语义修正的输入材料。
> 本表登记 **csrc 当前实际调用** 的 urma 接口（`UrmaApi::` 静态封装 + `UrmaJetty::Post*` 包装）及其**出错返回值 / errno / 出错原因**，不含 `dl_urma_api.h` 中声明但未使用的接口。
> 错误语义已补充完成（v2，含 udma 实现细节）；同一序号对应同一接口的多个错误分支。
>
> **转换规则（单层三入口，见 [`ADR-0003`](../adr/0003-errno-conversion.md)）**：
> - status 型接口：传 `urma_status_t` 返回值给 `Convert(ret, group)`——`URMA_SUCCESS`(0)→0；已知 `URMA_E*` 即同名 errno 别名（`urma_opcode.h` 定义），由显式 switch 映射到同名 errno（与 group 无关）；`URMA_FAIL`(0x1000)/未知 status/负值 → 按组兜底。
> - 指针型 NULL / int 型 -1：调用后立即捕获的 errno 传给 `ConvertErrno(errno, group)`——`>0` 原样透传；`0`（驱动未设置，调用前 `errno = 0`）/负值 → 按组兜底（如 `get_device_list` 未设 errno 时兜 `ENODEV` 而非 `EIO`）。**该入口入参是 errno，`URMA_FAIL` 不会出现**。
> - **无有效错误信息**（`URMA_FAIL`/未知 status/`0`/负值）按 `UrmaApiGroup` 兜底：生命周期与设备发现 → `ENODEV`，其余组（Context/资源/数据通路/完成队列）→ `EIO`。**不需要逐接口可靠值集合（may-set 清单）**。
> - CR 状态：见[第 4 节](#四-cr-状态参考与忠实映射convertcrstatus)。
> - 本表的 `errno` 列记录 SDK 实际设置/未设置的**行为事实**（供排查与接线），不是映射规则。

**无信息兜底分组（`UrmaApiGroup`，见 [`ADR-0003`](../adr/0003-errno-conversion.md)）**：

| UrmaApiGroup | 覆盖本表章节 | 兜底 errno |
| --- | --- | --- |
| `UAG_LIFECYCLE` | §1.1 生命周期与日志 | `ENODEV` |
| `UAG_DEVICE` | §1.2 设备发现 | `ENODEV` |
| `UAG_CONTEXT` | §1.2 Context | `EIO` |
| `UAG_RESOURCE` | §1.3 Jetty、§1.4 JFC/JFCE/JFS/JFR、§1.5 Segment | `EIO` |
| `UAG_DATA_PATH` | §1.6 数据通路 Post | `EIO` |
| `UAG_COMPLETION` | §1.7 完成队列 | `EIO` |

**相关文档**：转换规则见 [`UBSOCKET-BRPC-ERRNO-MAPPING.ch.md`](UBSOCKET-BRPC-ERRNO-MAPPING.ch.md)（设计 + 映射 + 验收）；对外接口 POSIX 合规由各调用点手写 errno + 转换层共同保证。

---

## 一、接口清单（含错误语义）

### 1.1 生命周期与日志（Init / Log）

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | `urma_init` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EEXIST | N/A | 重复初始化（g_init_flag>0），日志URMA_LOG_WARN "urma_init has been called before." |
| 1 | `urma_init` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL | 可能由底层realpath/dlopen/calloc设置，非URMA显式设置 | urma_open_drivers()返回-1（dladdr/自身路径解析/目录扫描过程失败），日志"None of the providers registered."；非零个provider加载成功 |
| 2 | `urma_uninit` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL | 未显式设置（provider uninit可能修改） | 某个provider的uninit失败（URMA_LOG_WARN "Provider uninit failed"）；未初始化时直接返回SUCCESS |
| 3 | `urma_register_log_func` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | 入参func为NULL |
| 4 | `urma_log_set_level` | `void` | —（无返回值） | 无返回值 | N/A | level>=URMA_VLOG_LEVEL_MAX时直接return，仅忽略设置 |

### 1.2 设备发现与 Context（Device / Context）

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 5 | `urma_get_device_list` | `urma_device_t **` | 非NULL指针 | NULL | EINVAL | num_devices为NULL |
| 5 | `urma_get_device_list` | `urma_device_t **` | 非NULL指针 | NULL | ENODEV | 查询到的设备数量为0 |
| 5 | `urma_get_device_list` | `urma_device_t **` | 非NULL指针 | NULL | ENOMEM | get_urma_device_list中calloc失败 |
| 5 | `urma_get_device_list` | `urma_device_t **` | 非NULL指针 | NULL | ENOEXEC | tmp_num==0或前后查询设备数量不一致（预期不出现） |
| 6 | `urma_free_device_list` | `void` | —（无返回值） | 无返回值 | N/A | 入参NULL时直接return |
| 7 | `urma_get_eid_list` | `urma_eid_info_t *` | 非NULL指针 | NULL | EINVAL | dev/dev->sysfs_dev/cnt为NULL，或dev_cap.max_eid_cnt==0 |
| 7 | `urma_get_eid_list` | `urma_eid_info_t *` | 非NULL指针 | NULL | ENOMEM | calloc申请eid_list失败 |
| 7 | `urma_get_eid_list` | `urma_eid_info_t *` | 非NULL指针 | NULL | EIO | urma_read_eid_list返回的cnt为0（内核FE无EID信息） |
| 8 | `urma_free_eid_list` | `void` | —（无返回值） | 无返回值 | N/A | 入参NULL时直接return |
| 9 | `urma_get_device_by_name` | `urma_device_t *` | 非NULL指针 | NULL | EINVAL | dev_name为NULL或长度>=URMA_MAX_NAME |
| 9 | `urma_get_device_by_name` | `urma_device_t *` | 非NULL指针 | NULL | ENODEV/ENOMEM/ENOEXEC/EINVAL（继承urma_get_device_list） | 内部调用urma_get_device_list失败 |
| 9 | `urma_get_device_by_name` | `urma_device_t *` | 非NULL指针 | NULL | ENODEV | 遍历设备列表未找到name匹配的设备 |
| 10 | `urma_query_device` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | EINVAL | dev/dev->sysfs_dev/dev_attr为NULL |
| 10 | `urma_query_device` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL | 路径构造失败不设置errno（保持原值，不可依赖）；仅open/ioctl失败时由libc/内核设置 | urma_query_device_attr返回非0（打开cdev失败或ioctl查询属性失败） |
| 11 | `urma_create_context` | `urma_context_t *` | 非NULL指针 | NULL | EINVAL | dev/dev->ops/create_context为NULL |
| 11 | `urma_create_context` | `urma_context_t *` | 非NULL指针 | NULL | EIO | urma_query_eid失败（sysfs eid信息读取失败） |
| 11 | `urma_create_context` | `urma_context_t *` | 非NULL指针 | NULL | EIO | urma_open_cdev打开字符设备失败 |
| 11 | `urma_create_context` | `urma_context_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/pthread_mutex/ioctl失败时由libc/内核设置 | ops->create_context返回NULL，日志[DRV_ERR]Failed to create urma context |
| 12 | `urma_delete_context` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | ctx/ctx->dev/ctx->dev->ops/delete_context为NULL |
| 12 | `urma_delete_context` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EAGAIN | N/A | ctx->ref.atomic_cnt>1，上下文仍被使用 |
| 12 | `urma_delete_context` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 未设置（仅内部参数校验时置EINVAL） | ops->delete_context仅在urma_cmd_delete_context失败时返回URMA_FAIL；该函数正常返回0后free上下文 |

### 1.3 Jetty 资源（Create / Bind / Import / Delete）

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 13 | `urma_create_jetty` | `urma_jetty_t *` | 非NULL指针 | NULL | EINVAL | ctx/jetty_cfg/ctx->dev为NULL，或jfc/jfr/trans_mode/order_type/jetty_grp/dev_cap校验失败 |
| 13 | `urma_create_jetty` | `urma_jetty_t *` | 非NULL指针 | NULL | EPERM | urma_add_jetty_to_jetty_grp加入jetty group失败 |
| 13 | `urma_create_jetty` | `urma_jetty_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/mmap/ioctl失败时由libc/内核设置 | ops->create_jetty返回NULL，日志[DRV_ERR]create_jetty failed |
| 14 | `urma_delete_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jetty为NULL，或jetty已deactivated(is_actived==false)；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 14 | `urma_delete_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOPERM | N/A | RC模式且存在remote_jetty，需先unbind |
| 14 | `urma_delete_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL | N/A | 从jetty group删除失败(urma_delete_jetty_to_jetty_grp!=0) |
| 14 | `urma_delete_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_delete_jetty/内部unbind） | udma实现仅返回URMA_FAIL或SUCCESS：unbind失败或urma_cmd_delete_jetty失败时返回URMA_FAIL |
| 15 | `urma_import_jetty` | `urma_target_jetty_t *` | 非NULL指针 | NULL | EINVAL | ctx/dev/sysfs_dev/ops/rjetty为NULL，或trans_mode/order_type/tp_type校验失败 |
| 15 | `urma_import_jetty` | `urma_target_jetty_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/ioctl失败时由libc/内核设置 | ops->import_jetty(udma走import_jetty_ex)返回NULL：type/jetty_grp校验、calloc失败、urma_cmd_import_jetty_ex(ioctl)失败；日志[DRV_ERR] |
| 16 | `urma_unimport_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | tjetty为NULL；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 16 | `urma_unimport_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_unimport_jetty） | udma实现仅返回URMA_FAIL或SUCCESS：RC且tpn仍有效 或 urma_cmd_unimport_jetty失败时返回URMA_FAIL |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jetty/tjetty为NULL，或ctx/dev/sysfs_dev/ops为NULL |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOPERM | N/A | 本地或远端jetty非RC模式 |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOPERM | N/A | 两侧order_type不匹配 |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOPERM | N/A | jetty->jfs_cfg.priority > URMA_MAX_PRIORITY |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL(22) | 由底层ioctl/内核设置（urma_cmd_bind_jetty_ex） | udma compat→bind_jetty_ex：trans_mode/tpn非法返回EINVAL |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EEXIST(17) | 由底层ioctl/内核设置（urma_cmd_bind_jetty_ex） | udma compat→bind_jetty_ex：已绑定返回EEXIST |
| 17 | `urma_bind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_bind_jetty_ex） | udma compat→bind_jetty_ex：命令失败返回FAIL |
| 18 | `urma_unbind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jetty为NULL或jetty->remote_jetty为NULL；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 18 | `urma_unbind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOPERM | N/A | jetty非RC模式 |
| 18 | `urma_unbind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL(22) | 由底层ioctl/内核设置（urma_cmd_unbind_jetty） | udma实现：tjetty为空或非RC返回URMA_EINVAL |
| 18 | `urma_unbind_jetty` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_unbind_jetty） | udma实现：命令失败返回URMA_FAIL |

### 1.4 JFC / JFCE / JFS / JFR 资源

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 19 | `urma_create_jfce` | `urma_jfce_t *` | 非NULL指针 | NULL | EINVAL | ctx为NULL |
| 19 | `urma_create_jfce` | `urma_jfce_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/ioctl失败时由libc/内核设置 | ops->create_jfce返回NULL：calloc失败，或urma_cmd_create_jfce内部ioctl失败（errno由内核设置），日志[DRV_ERR]Failed to create jfce |
| 20 | `urma_delete_jfce` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jfce为NULL；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 20 | `urma_delete_jfce` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL | N/A | jfce->ref.atomic_cnt>1，仍被至少一个jfc引用 |
| 20 | `urma_delete_jfce` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL(22) | N/A | udma实现仅当jfce->fd<0返回URMA_EINVAL，否则close后返回URMA_SUCCESS（无ioctl、无FAIL分支） |
| 21 | `urma_create_jfc` | `urma_jfc_t *` | 非NULL指针 | NULL | EINVAL | ctx/jfc_cfg为NULL，或depth==0或depth>max_jfc_depth |
| 21 | `urma_create_jfc` | `urma_jfc_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/mmap/ioctl失败时由libc/内核设置 | ops->create_jfc返回NULL，日志[DRV_ERR]Failed to create jfc |
| 22 | `urma_delete_jfc` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jfc为NULL，或jfc已deactivated(is_actived==false)；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 22 | `urma_delete_jfc` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_delete_jfc） | udma实现仅返回URMA_FAIL或SUCCESS：urma_cmd_delete_jfc失败时返回URMA_FAIL |
| 23 | `urma_create_jfs` | `urma_jfs_t *` | 非NULL指针 | NULL | EINVAL | ctx/jfs_cfg/jfs_cfg->jfc为NULL |
| 23 | `urma_create_jfs` | `urma_jfs_t *` | 非NULL指针 | NULL | EINVAL | trans_mode非法或order_type与trans_mode不匹配/转换失败 |
| 23 | `urma_create_jfs` | `urma_jfs_t *` | 非NULL指针 | NULL | EINVAL | depth==0/超max_jfs_depth，inline_data超max，max_sge/max_rsge超上限 |
| 23 | `urma_create_jfs` | `urma_jfs_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/mmap/ioctl失败时由libc/内核设置 | ops->create_jfs返回NULL（含udma不支持RC等前置校验），日志[DRV_ERR]Failed to create jfs |
| 24 | `urma_delete_jfs` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jfs为NULL，或jfs已deactivated(is_actived==false)；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 24 | `urma_delete_jfs` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_delete_jfs） | udma实现仅返回URMA_FAIL或SUCCESS：urma_cmd_delete_jfs失败时返回URMA_FAIL |
| 25 | `urma_create_jfr` | `urma_jfr_t *` | 非NULL指针 | NULL | EINVAL | ctx/jfr_cfg/jfr_cfg->jfc为NULL |
| 25 | `urma_create_jfr` | `urma_jfr_t *` | 非NULL指针 | NULL | EINVAL | trans_mode非法或order_type不匹配/转换失败 |
| 25 | `urma_create_jfr` | `urma_jfr_t *` | 非NULL指针 | NULL | EINVAL | depth==0/超max_jfr_depth，或max_sge>max_jfr_sge |
| 25 | `urma_create_jfr` | `urma_jfr_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/mmap/ioctl失败时由libc/内核设置 | ops->create_jfr返回NULL（含udma前置参数校验），日志[DRV_ERR]Failed to create jfr |
| 26 | `urma_delete_jfr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | jfr为NULL，或jfr已deactivated(is_actived==false)；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 26 | `urma_delete_jfr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_delete_jfr） | udma实现仅返回URMA_FAIL或SUCCESS：urma_cmd_delete_jfr失败时返回URMA_FAIL |

### 1.5 Segment 注册 / 导入（Memory Region）

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 27 | `urma_register_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | EINVAL | ctx/seg_cfg为NULL或seg_cfg->va==0 |
| 27 | `urma_register_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | EINVAL | urma_check_seg_cfg校验失败（access/token_id/token_policy等） |
| 27 | `urma_register_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/UMMU/ioctl失败时由libc/驱动/内核设置 | UB设备自动urma_alloc_token_id失败 |
| 27 | `urma_register_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | 前置校验失败不设置errno（保持原值，不可依赖）；仅calloc/UMMU/ioctl失败时由libc/驱动/内核设置 | ops->register_seg返回NULL，日志[DRV_ERR]register seg failed |
| 28 | `urma_unregister_seg` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | target_seg/target_seg->urma_ctx/target_seg->urma_ctx->dev为NULL；或ctx/dev/sysfs_dev/ops/op无效（URMA_CHECK_OP_INVALID_RETURN_STATUS，不设errno） |
| 28 | `urma_unregister_seg` | `urma_status_t` | URMA_SUCCESS(0) | URMA_FAIL(0x1000) | 由底层ioctl/内核设置（urma_cmd_unregister_seg） | udma实现仅返回URMA_FAIL或SUCCESS：urma_cmd_unregister_seg失败时返回URMA_FAIL |
| 29 | `urma_import_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | EINVAL | ctx/seg为NULL |
| 29 | `urma_import_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | EINVAL | token_policy!=URMA_TOKEN_NONE但token_value为NULL |
| 29 | `urma_import_seg` | `urma_target_seg_t *` | 非NULL指针 | NULL | 未显式设置（calloc失败时libc置ENOMEM） | ops->import_seg返回NULL：token_policy非法(>PLAIN_TEXT)直接返回；calloc申请tseg失败返回NULL；日志[DRV_ERR]Failed to import seg |

### 1.6 数据通路 Post（WR 提交）

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 30 | `urma_post_jetty_send_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | dp_ops/post_jetty_send_wr为NULL，或wr/bad_wr/jetty/dev无效 |
| 30 | `urma_post_jetty_send_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL(22) | 未设置 | sge数/opcode非法或解析wr失败返回URMA_EINVAL(22) |
| 30 | `urma_post_jetty_send_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOMEM(12) | 未设置 | JFS overflow返回URMA_ENOMEM(12) |
| 31 | `urma_post_jetty_recv_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | dp_ops/post_jetty_recv_wr为NULL，或wr/bad_wr/jetty/dev无效 |
| 31 | `urma_post_jetty_recv_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL(22) | 未设置 | udma实现：wr->src.num_sge>max_sge返回URMA_EINVAL(22) |
| 31 | `urma_post_jetty_recv_wr` | `urma_status_t` | URMA_SUCCESS(0) | URMA_ENOMEM(12) | 未设置 | udma实现：JFR工作队列满返回URMA_ENOMEM(12) |

### 1.7 完成队列（Poll / Wait / Ack / Rearm）

> `poll_jfc`/`wait_jfc` 为 int 型（返回 CQE/事件个数，-1 为错误指示，非 status 码）。

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 32 | `urma_poll_jfc` | `int` | ≥0（返回的CQE个数） | -1 | 未设置 | dp_ops/poll_jfc为NULL，或cr为NULL、cr_cnt<0、urma_dev为NULL |
| 32 | `urma_poll_jfc` | `int` | ≥0（返回的CQE个数） | -1（-UDMA_INTER_ERR） | 未设置 | JFC_POLL_ERR(CQE解析失败)返回-UDMA_INTER_ERR(=-1)；JFC_EMPTY仅表示无CQE，返回已poll个数(≥0)，非错误；不设置errno |
| 33 | `urma_wait_jfc` | `int` | ≥0（返回的事件个数） | -1 | 未设置 | dp_ops/wait_jfc为NULL，或jfc_cnt==0、jfc为NULL、urma_dev为NULL |
| 33 | `urma_wait_jfc` | `int` | ≥0（返回的事件个数） | -1 | 由底层ioctl/内核设置 | ops->wait_jfc(内部ioctl)失败返回-1；time_out==0且errno==EAGAIN时内部返回0(非错误) |
| 34 | `urma_ack_jfc` | `void` | —（无返回值） | 无返回值 | N/A | jfc/nevents为NULL或jfc_cnt==0，或dp_ops/ack_jfc/urma_dev无效，仅打日志return |
| 35 | `urma_rearm_jfc` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | dp_ops/rearm_jfc为NULL或urma_dev为NULL |
| 35 | `urma_rearm_jfc` | `urma_status_t` | URMA_SUCCESS(0) | URMA_SUCCESS（udma无失败分支） | N/A | udma_u_rearm_jfc仅写CQ arm doorbell后固定返回URMA_SUCCESS，无失败分支；core透传 |

### 1.8 性能打点（Profiling）

> 打点失败不影响主流程。

| 序号 | urma 接口 | 返回值类型 | 成功返回值 | 出错返回值 | errno | 出错原因 |
| --- | --- | --- | --- | --- | --- | --- |
| 36 | `urma_start_perf` | `urma_status_t` | URMA_SUCCESS(0) | 无错误分支 | N/A | 内部初始化/重置上下文均不返回失败，始终返回URMA_SUCCESS |
| 37 | `urma_stop_perf` | `urma_status_t` | URMA_SUCCESS(0) | 无错误分支 | N/A | 仅原子关闭perf开关，始终返回URMA_SUCCESS |
| 38 | `urma_get_perf_info` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | perf_buf或length为NULL |
| 38 | `urma_get_perf_info` | `urma_status_t` | URMA_SUCCESS(0) | URMA_EINVAL | N/A | *length小于所需输出长度(buffer_used+1) |

## 二、调用点索引（接口 → 实际调用点）

> 供核对与定位代码；以接口为准。

### 生命周期与日志（Init / Log）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_init` | `urma_backend.cpp:242` `UrmaBackend::LoadUrmaApi` |
| `urma_uninit` | `urma_backend.cpp:269` `UrmaBackend::UnLoadUrmaApi` |
| `urma_register_log_func` | `urma_backend.cpp:249` |
| `urma_log_set_level` | `urma_backend.cpp:255/450` |

### 设备发现与 Context（Device / Context）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_get_device_list` | `urma_wrapper.cpp:40` |
| `urma_free_device_list` | `urma_wrapper.cpp:62/91` |
| `urma_get_eid_list` | `urma_wrapper.cpp:70/255` |
| `urma_free_eid_list` | `urma_wrapper.cpp:84/271/281` |
| `urma_get_device_by_name` | `urma_wrapper.cpp:240` |
| `urma_query_device` | `urma_wrapper.cpp:55` |
| `urma_create_context` | `urma_wrapper.cpp:247` |
| `urma_delete_context` | `urma_wrapper.cpp:257/272/284` |

### Jetty 资源（Create / Bind / Import / Delete）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_create_jetty` | `urma_wrapper.cpp:603` |
| `urma_delete_jetty` | `urma_wrapper.cpp:611/883` |
| `urma_import_jetty` | `urma_wrapper.cpp:917` |
| `urma_unimport_jetty` | `urma_wrapper.cpp:875/933` |
| `urma_bind_jetty` | `urma_wrapper.cpp:931` |
| `urma_unbind_jetty` | `urma_wrapper.cpp:867` |

### JFC / JFCE / JFS / JFR 资源

| urma 接口 | 调用点 |
| --- | --- |
| `urma_create_jfce` | `urma_wrapper.cpp:369/398` |
| `urma_delete_jfce` | `urma_wrapper.cpp:378/411/417/426/434` |
| `urma_create_jfc` | `urma_wrapper.cpp:409` |
| `urma_delete_jfc` | `urma_wrapper.cpp:418/427/435/453/487` |
| `urma_create_jfs` | `urma_wrapper.cpp:521` |
| `urma_delete_jfs` | `urma_wrapper.cpp:529/823` |
| `urma_create_jfr` | `urma_wrapper.cpp:556` |
| `urma_delete_jfr` | `urma_wrapper.cpp:564/844` |

### Segment 注册 / 导入（Memory Region）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_register_seg` | `urma_io_buf_pool.cpp:305`、`urma_poller_agg.cpp:262` |
| `urma_unregister_seg` | `urma_io_buf_pool.cpp:332`、`urma_poller_agg.cpp:352` |
| `urma_import_seg` | `urma_io_buf_pool.cpp:210/267` |

### 数据通路 Post（WR 提交）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_post_jetty_send_wr` | 经 `UrmaJetty::PostSendWr` → `core/urma/tx_rx/urma_data_rx_ops.cpp:658`、`urma_poller_agg.cpp:339`；经 `PostWriteImm` → `core/urma/tx_rx/urma_data_tx_ops.cpp:316/435`、`core/urma/tx_rx/urma_data_rx_ops.cpp:605`、`urma_socket.cpp:290` |
| `urma_post_jetty_recv_wr` | 经 `UrmaJetty::PostRecvWr` → `urma_socket.cpp:873`、`urma_poller_agg.cpp:302` |

### 完成队列（Poll / Wait / Ack / Rearm）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_poll_jfc` | `urma_poller_agg.cpp:474`、`urma_wrapper.cpp:790` |
| `urma_wait_jfc` | `urma_poller.cpp:113`、`urma_poller_agg.cpp:93/424` |
| `urma_ack_jfc` | `urma_poller_agg.cpp:101/431` |
| `urma_rearm_jfc` | `urma_poller_agg.cpp:462`、`urma_wrapper.cpp:416/486` |

### 性能打点（Profiling）

| urma 接口 | 调用点 |
| --- | --- |
| `urma_start_perf` | `profiling/ubsocket_prof.cpp:45/71` |
| `urma_stop_perf` | `profiling/ubsocket_prof.cpp:57` |
| `urma_get_perf_info` | `profiling/ubsocket_prof.cpp:65`、`profiling/statistics/statistics.cpp:72` |

---

## 三、错误状态集合参考（urma_opcode.h）

> `urma_status_t` 多数宏取同名 Linux errno 数值。

| urma_status_t 宏 | 数值 | 说明 |
| --- | ---: | --- |
| `URMA_SUCCESS` | 0 | 成功 |
| `URMA_EAGAIN` | `EAGAIN`(11) | 资源暂时不可用 |
| `URMA_ENOMEM` | `ENOMEM`(12) | 内存不足 |
| `URMA_ENOPERM` | `EPERM`(1) | 操作不允许 |
| `URMA_ETIMEOUT` | `ETIMEDOUT`(110) | 操作超时 |
| `URMA_EINVAL` | `EINVAL`(22) | 参数无效 |
| `URMA_EEXIST` | `EEXIST`(17) | 已存在 |
| `URMA_EINPROGRESS` | `EINPROGRESS`(115) | 操作进行中 |
| `URMA_FAIL` | `0x1000`(4096) | 通用失败（自定义值，非 Linux errno） |

---

## 四、CR 状态参考与忠实映射（`ConvertCrStatus`）

> `urma_cr_status_t` 是完成记录（CQE）状态，不是接口返回状态；由 poller 线程 `UrmaBackend::HandleErrorCqe` 内部消费（标 BROKEN / 链路切换 / 日志），**当前不向用户直接上报 errno**。`ConvertCrStatus` 入口保留忠实表但**暂不接线**（ADR-0003）。

### 4.1 `urma_cr_status_t` 定义（`urma_opcode.h`）

| 枚举值 | 数值 | 说明 |
| --- | ---: | --- |
| `URMA_CR_SUCCESS` | 0 | 成功 |
| `URMA_CR_UNSUPPORTED_OPCODE_ERR` | 1 | WR 操作码不支持 |
| `URMA_CR_LOC_LEN_ERR` | 2 | 本地数据过长 |
| `URMA_CR_LOC_OPERATION_ERR` | 3 | 本地操作错误 |
| `URMA_CR_LOC_ACCESS_ERR` | 4 | 本地内存访问错误 |
| `URMA_CR_REM_RESP_LEN_ERR` | 5 | 远端响应长度错误 |
| `URMA_CR_REM_UNSUPPORTED_REQ_ERR` | 6 | 远端不支持请求 |
| `URMA_CR_REM_OPERATION_ERR` | 7 | 目标 jetty 无法完成操作 |
| `URMA_CR_REM_ACCESS_ABORT_ERR` | 8 | 远端访问内存错误或中止操作 |
| `URMA_CR_ACK_TIMEOUT_ERR` | 9 | 重传超过最大次数（ACK 超时） |
| `URMA_CR_RNR_RETRY_CNT_EXC_ERR` | 10 | RNR 重试超限（远端 jfr 无 buffer） |
| `URMA_CR_WR_FLUSH_ERR` | 11 | Jetty 错误态，硬件已处理 WR |
| `URMA_CR_WR_SUSPEND_DONE` | 12 | 硬件构造 fake CQE，user_ctx 无效 |
| `URMA_CR_WR_FLUSH_ERR_DONE` | 13 | 硬件构造 fake CQE，user_ctx 无效 |
| `URMA_CR_WR_UNHANDLED` | 14 | flush jetty/jfs 返回，硬件未处理 WR |
| `URMA_CR_LOC_DATA_POISON` | 15 | 本地数据中毒 |
| `URMA_CR_REM_DATA_POISON` | 16 | 远端数据中毒 |

### 4.2 忠实映射（`ConvertCrStatus`）

> CR 状态是独立枚举域，不能透传，逐状态显式查表；未列出的状态兜底 `EIO`。

| `urma_cr_status_t` | 映射 errno | 备注 |
| --- | --- | --- |
| `URMA_CR_SUCCESS` | 0 | 成功 |
| `URMA_CR_RNR_RETRY_CNT_EXC_ERR` | `EAGAIN` | 远端 jfr 无 buffer，可重试 |
| `URMA_CR_ACK_TIMEOUT_ERR` | `ETIMEDOUT` | 重传超时 |
| `URMA_CR_LOC_ACCESS_ERR` | `EACCES` | 内存访问错误 |
| `URMA_CR_REM_ACCESS_ABORT_ERR` | `EACCES` | 远端访问中止 |
| `URMA_CR_LOC_LEN_ERR` | `EMSGSIZE` | 数据过长 |
| `URMA_CR_REM_RESP_LEN_ERR` | `EMSGSIZE` | 响应长度错误 |
| `URMA_CR_LOC_OPERATION_ERR` | `EIO` | 本地操作错误 |
| `URMA_CR_REM_OPERATION_ERR` | `EIO` | 远端操作错误 |
| `URMA_CR_WR_FLUSH_ERR` | `ENETRESET` | Jetty 错误态 flush |
| `URMA_CR_WR_FLUSH_ERR_DONE` | `ENETRESET` | flush 完成 |
| `URMA_CR_LOC_DATA_POISON` | `EIO` | 本地数据中毒 |
| `URMA_CR_REM_DATA_POISON` | `EIO` | 远端数据中毒 |
| 其余（`UNSUPPORTED_OPCODE` / `REM_UNSUPPORTED_REQ` / `WR_SUSPEND_DONE` / `WR_UNHANDLED` / 未知） | `EIO` | 未列/未知 CR 状态兜底 |

# URMA errno 映射参考（设计 + 验收）

> 代码实现：`src/ubsocket/csrc/core/urma/urma_errno_converter.h`（header-only，`ALWAYS_INLINE`）
> URMA 错误码定义：`src/ubsocket/csrc/under_api/urma/urma_opcode.h`（`urma_status_t` / `urma_cr_status_t`）
> UT 覆盖：`src/ubsocket/unit_test/core/urma/urma_errno_converter_test.cpp`
> 决策：`doc/adr/0003-errno-conversion.md`
> 接口索引：`doc/ubsocket/UBSOCKET-URMA-INTERFACE-INVENTORY.ch.md`

设计要点：`urma_opcode.h` 将 `URMA_E*` 显式定义为同名 Linux errno 的别名（`URMA_EAGAIN=EAGAIN`...），status 域与 errno 域数值同构；因此已知错误码只需**显式查表映射**，**仅无有效错误信息时**按接口职责分组兜底。转换层为单层、三个入口（无独立"对外合法化"第二层）。

***

## 人工验收查验清单

1. **`Convert` 显式 switch 完整**：确认覆盖 `URMA_SUCCESS`(→0)、`URMA_EAGAIN`(→EAGAIN)、`URMA_ENOMEM`(→ENOMEM)、`URMA_ENOPERM`(→EPERM)、`URMA_ETIMEOUT`(→ETIMEDOUT)、`URMA_EINVAL`(→EINVAL)、`URMA_EEXIST`(→EEXIST)、`URMA_EINPROGRESS`(→EINPROGRESS)，无遗漏。
2. **`Convert` 无信息兜底**：`URMA_FAIL`(0x1000，非 errno 哨兵)/未知 status/负值走 `default` → `Fallback(group)`。
3. **`Convert` 成功值**：`URMA_SUCCESS` → 0；与 group 无关。
4. **`ConvertErrno` 透传**：`cur_errno > 0` 原样返回（驱动已设置的合法 errno）。
5. **`ConvertErrno` 无信息兜底**：`0`（驱动未设置）/负值 → `Fallback(group)`；入参是 errno，`URMA_FAIL` 不会出现。
6. **`UrmaApiGroup` 两档兜底**：生命周期/设备发现 → `ENODEV`；Context/资源/数据通路/完成队列 → `EIO`。
7. **`ConvertCrStatus` 逐项**：RNR→EAGAIN、ACK 超时→ETIMEDOUT、访问错误→EACCES、长度错误→EMSGSIZE、操作错误→EIO、flush→ENETRESET、数据中毒→EIO。
8. **`ConvertCrStatus` 兜底**：未显式列出的 CR 状态一律 `EIO`。
9. **CR 不接线**：`ConvertCrStatus` 生产零调用（CR 仅 poller 内部消费）。
10. **纯函数、无状态**：三个入口均无全局/单例依赖，无日志、无锁、无系统调用；映射结果仅由入参决定。

***

## 一、三个转换入口

| 入口 | 签名 | 输入来源 | 规则 |
| --- | --- | --- | --- |
| `Convert` | `int Convert(urma_status_t status, UrmaApiGroup group)` | status 型接口返回值 | 显式 switch：`URMA_SUCCESS`→0；已知 `URMA_E*`→同名 errno；`URMA_FAIL`/未知/负值→`Fallback(group)` |
| `ConvertErrno` | `int ConvertErrno(int cur_errno, UrmaApiGroup group)` | 指针型 NULL / int 型 -1 后**立即**捕获的 errno | `>0` 透传；`0`（驱动未设置）/负值→`Fallback(group)`；仅在失败路径调用 |
| `ConvertCrStatus` | `int ConvertCrStatus(urma_cr_status_t cr_status)` | CR 完成状态 | 忠实查表；独立枚举域，与 errno 数值冲突不能透传 |

***

## 二、urma_status_t → errno（`Convert`）

### 2.1 urma_status_t 定义（urma_opcode.h）

`urma_status_t` 为 `int` 别名，多数宏直接取同名 Linux errno 数值：

| 宏定义 | 值 | 说明 |
| --- | --- | --- |
| URMA_SUCCESS | 0 | 成功 |
| URMA_EAGAIN | EAGAIN(11) | 资源暂时不可用 |
| URMA_ENOMEM | ENOMEM(12) | 内存不足 |
| URMA_ENOPERM | EPERM(1) | 操作不允许 |
| URMA_ETIMEOUT | ETIMEDOUT(110) | 操作超时 |
| URMA_EINVAL | EINVAL(22) | 参数无效 |
| URMA_EEXIST | EEXIST(17) | 已存在 |
| URMA_EINPROGRESS | EINPROGRESS(115) | 操作进行中 |
| URMA_FAIL | 0x1000(4096) | 通用失败（自定义值，非 errno） |

### 2.2 映射（显式 switch）

实现见 `urma_errno_converter.h`（header-only，显式 switch 列出每个已知 status→errno）：

| urma_status_t | 映射 errno | 说明 |
| --- | --- | --- |
| URMA_SUCCESS | 0 | 成功 |
| URMA_EAGAIN | EAGAIN | 数值相同，显式映射 |
| URMA_ENOMEM | ENOMEM | 数值相同，显式映射 |
| URMA_ENOPERM | EPERM | 数值相同，显式映射 |
| URMA_ETIMEOUT | ETIMEDOUT | 数值相同，显式映射 |
| URMA_EINVAL | EINVAL | 数值相同，显式映射 |
| URMA_EEXIST | EEXIST | 数值相同，显式映射 |
| URMA_EINPROGRESS | EINPROGRESS | 数值相同，显式映射 |
| URMA_FAIL | Fallback(group) | 非 errno 哨兵，按组兜底 |
| 未知值 / 负值 | Fallback(group) | 按组兜底 |

***

## 三、指针型捕获 errno → errno（`ConvertErrno`）

指针型接口返回 NULL 时驱动可能已设置 errno，也可能没有。调用点约定：调用前 `errno = 0`，失败后把捕获的 errno 传入。规则：`>0` 透传；`0`（驱动未设置）/负值按组兜底。实现见 `urma_errno_converter.h`。

**接线约定**：

```cpp
errno = 0;
auto *jetty = UrmaApi::urma_create_jetty(ctx, &cfg);
if (jetty == nullptr) {
    errno = UrmaErrnoConverter::ConvertErrno(errno, UrmaApiGroup::UAG_RESOURCE);
    return -1;  // errno=EINVAL → EINVAL；errno==0（未设置）→ EIO
}
```

> `ConvertErrno` 的入参是 errno；`URMA_FAIL`(0x1000) 是 status 域值，只经 `Convert` 处理。

***

## 四、UrmaApiGroup（无信息兜底分组）

仅在无有效错误信息（`URMA_FAIL`/未知 status/`0`/负值）时使用。分组沿用接口职责分类，兜底值收敛为两种：

| UrmaApiGroup | 覆盖接口（举例） | 兜底 errno |
| --- | --- | --- |
| `UAG_LIFECYCLE` | `urma_init` / `urma_uninit` / `register_log_func` | `ENODEV` |
| `UAG_DEVICE` | `get_device_list` / `get_eid_list` / `get_device_by_name` / `query_device` | `ENODEV` |
| `UAG_CONTEXT` | `create_context` / `delete_context` | `EIO` |
| `UAG_RESOURCE` | Jetty、JFC/JFCE/JFS/JFR、Segment 创建/导入/绑定/销毁 | `EIO` |
| `UAG_DATA_PATH` | `post_jetty_send_wr` / `post_jetty_recv_wr` | `EIO` |
| `UAG_COMPLETION` | `poll_jfc` / `wait_jfc` / `rearm_jfc` | `EIO` |

实现见 `urma_errno_converter.h`（`Fallback`：仅 LIFECYCLE/DEVICE 两档返回 `ENODEV`，其余一律 `EIO`）。

***

## 五、urma_cr_status_t → errno（`ConvertCrStatus`）

### 5.1 urma_cr_status_t 定义（urma_opcode.h）

completion record 状态，从 0 开始的连续枚举：

| 枚举值 | 数值 | 说明 |
| --- | --- | --- |
| URMA_CR_SUCCESS | 0 | 成功 |
| URMA_CR_UNSUPPORTED_OPCODE_ERR | 1 | WR 操作码不支持 |
| URMA_CR_LOC_LEN_ERR | 2 | 本地数据过长 |
| URMA_CR_LOC_OPERATION_ERR | 3 | 本地操作错误 |
| URMA_CR_LOC_ACCESS_ERR | 4 | 本地内存访问错误 |
| URMA_CR_REM_RESP_LEN_ERR | 5 | 远端响应长度错误 |
| URMA_CR_REM_UNSUPPORTED_REQ_ERR | 6 | 远端不支持请求 |
| URMA_CR_REM_OPERATION_ERR | 7 | 目标 jetty 无法完成操作 |
| URMA_CR_REM_ACCESS_ABORT_ERR | 8 | 远端访问内存错误或中止操作 |
| URMA_CR_ACK_TIMEOUT_ERR | 9 | 重传超过最大次数（ACK 超时） |
| URMA_CR_RNR_RETRY_CNT_EXC_ERR | 10 | RNR 重试超限（远端 jfr 无 buffer） |
| URMA_CR_WR_FLUSH_ERR | 11 | Jetty 错误态，硬件已处理 WR |
| URMA_CR_WR_SUSPEND_DONE | 12 | 硬件构造 fake CQE，user_ctx 无效 |
| URMA_CR_WR_FLUSH_ERR_DONE | 13 | 硬件构造 fake CQE，user_ctx 无效 |
| URMA_CR_WR_UNHANDLED | 14 | flush jetty/jfs 返回，硬件未处理 WR |
| URMA_CR_LOC_DATA_POISON | 15 | 本地数据中毒 |
| URMA_CR_REM_DATA_POISON | 16 | 远端数据中毒 |

### 5.2 映射表

非成功状态按语义分组映射；未列出的状态 `default` 兜底 `EIO`：

| urma_cr_status_t | 映射 errno | 备注 |
| --- | --- | --- |
| URMA_CR_SUCCESS | 0 | 成功 |
| URMA_CR_RNR_RETRY_CNT_EXC_ERR | EAGAIN | 远端 jfr 无 buffer，可重试 |
| URMA_CR_ACK_TIMEOUT_ERR | ETIMEDOUT | 重传超时 |
| URMA_CR_LOC_ACCESS_ERR | EACCES | 内存访问错误 |
| URMA_CR_REM_ACCESS_ABORT_ERR | EACCES | 远端访问中止 |
| URMA_CR_LOC_LEN_ERR | EMSGSIZE | 数据过长 |
| URMA_CR_REM_RESP_LEN_ERR | EMSGSIZE | 响应长度错误 |
| URMA_CR_LOC_OPERATION_ERR | EIO | 本地操作错误 |
| URMA_CR_REM_OPERATION_ERR | EIO | 远端操作错误 |
| URMA_CR_WR_FLUSH_ERR | ENETRESET | Jetty 错误态 flush |
| URMA_CR_WR_FLUSH_ERR_DONE | ENETRESET | flush 完成 |
| URMA_CR_LOC_DATA_POISON | EIO | 本地数据中毒 |
| URMA_CR_REM_DATA_POISON | EIO | 远端数据中毒 |
| 其余（UNSUPPORTED_OPCODE / REM_UNSUPPORTED_REQ / WR_SUSPEND_DONE / WR_UNHANDLED / 未知） | EIO | default 兜底 |

> **暂不接线**：`urma_cr_status_t` 只由 poller 线程 `UrmaBackend::HandleErrorCqe` 内部消费（标 BROKEN / 链路切换 / 日志），不直接向用户上报 errno。

***

## 六、设计要点与架构

- **header-only**：`UrmaErrnoConverter` 以 `ALWAYS_INLINE` 实现于 `urma_errno_converter.h`，无独立 .cpp。
- **纯函数无状态**：三个入口均不依赖/修改任何全局或单例状态，映射结果仅由入参决定；UT（`urma_errno_converter_test`）仅链接 GTest，无 mock 依赖。
- **显式映射**：`Convert` 用显式 switch 列出每个已知 status→errno，便于审阅对照；未知 status 不漏成非 errno 值。
- **两档组兜底**：生命周期/设备发现 → `ENODEV`（设备/驱动不可用）；其余 → `EIO`（驱动级操作失败）。
- **位置约束**：转换层位于 `core/urma/`，只由 urma 实现层消费；通用层 `core/ubsocket_*.cpp` 不得引用 urma 头。
- **接线缝**：紧邻 `jetty_->Post*` / `UrmaApi::urma_*` 拿到返回值处；本地校验 errno（`EBADF`/`EINVAL`/已关闭→`ENOTCONN`）不经转换层，由调用点直接设置。

```mermaid
flowchart LR
    STATUS["urma_status_t"] --> CONV["Convert(status, group)"]
    ERRNO["捕获的 errno"] --> CONVE["ConvertErrno(errno, group)"]
    CR["urma_cr_status_t"] --> CRS["ConvertCrStatus(cr)"]
    CONV --> OUT["POSIX errno"]
    CONVE --> OUT
    CRS --> OUT
```

***

## 附录A: Linux errno 检索表 (aarch64)

> 数值来自 Linux `asm-generic/errno-base.h` + `asm-generic/errno.h`（aarch64/x86_64/所有新架构共用同一源文件，编号相同）。仅收录本文档实际出现的 errno 符号。完整列表参见 [errno(3)](https://man7.org/linux/man-pages/man3/errno.3.html)。

| errno 符号 | 数值 | 标准解释 | 本文用途 |
| --- | --: | --- | --- |
| EPERM | 1 | Operation not permitted | URMA_ENOPERM 映射 |
| EIO | 5 | Input/output error | 资源/Context/数据通路/完成队列兜底；操作/数据中毒/flush 未列出状态兜底 |
| EAGAIN | 11 | Resource temporarily unavailable | URMA_EAGAIN 映射；RNR 重试超限 |
| ENOMEM | 12 | Cannot allocate memory | URMA_ENOMEM 映射 |
| EACCES | 13 | Permission denied | 本地/远端内存访问错误 |
| EEXIST | 17 | File exists | URMA_EEXIST 映射 |
| ENODEV | 19 | No such device | 生命周期/设备发现兜底 |
| EINVAL | 22 | Invalid argument | URMA_EINVAL 映射 |
| EMSGSIZE | 90 | Message too long | 本地长度/远端响应长度错误 |
| ENETRESET | 102 | Network connection dropped because of reset | WR flush 错误/完成 |
| ETIMEDOUT | 110 | Connection timed out | URMA_ETIMEOUT 映射；ACK 超时 |
| EINPROGRESS | 115 | Operation now in progress | URMA_EINPROGRESS 映射 |

# errno 转换：单层三入口（urma 状态→POSIX errno）

2026-11-05 定稿：errno 转换采用**单层**，位于 `core/urma/urma_errno_converter.h`，三个入口按输入来源区分，不再有"对外合法化"第二层，也不再按接口语义逐条判断（无 may-set 清单、无可靠值集合）。

**核心事实**：`urma_opcode.h` 将 `urma_status_t` 的 `URMA_E*` 显式定义为同名 Linux errno 的别名（`URMA_EAGAIN=EAGAIN`、`URMA_EINVAL=EINVAL` ...，`typedef int urma_status_t`），status 域与 errno 域数值同构；唯一非 errno 值 `URMA_FAIL=0x1000`。

**三个入口**：

| 入口 | 输入 | 规则 |
| --- | --- | --- |
| `Convert(urma_status_t status, UrmaApiGroup group)` | status 型接口返回值 | 显式 switch：`URMA_SUCCESS`→0；已知 `URMA_E*`→同名 errno；`URMA_FAIL`/未知/负值→按组兜底 |
| `ConvertErrno(int cur_errno, UrmaApiGroup group)` | 指针型 NULL / int 型 -1 后立即捕获的 errno | `>0` 透传；`0`（驱动未设置）/负值→按组兜底；仅在失败路径调用 |
| `ConvertCrStatus(urma_cr_status_t cr_status)` | CR 完成状态 | 忠实查表（独立枚举域 0..16，与 errno 冲突不能透传）；暂不接线（仅 poller 内部消费） |

**无信息兜底（`UrmaApiGroup`）**：无有效错误信息（`URMA_FAIL`/未知 status/`0`/负值）按组兜底——生命周期与设备发现 → `ENODEV`，其余（Context/资源/数据通路/完成队列）→ `EIO`。分组沿用接口职责分类，只作调用点静态常量，不做逐接口判断。

**指针型接线约定**：调用前 `errno = 0`，失败后 `errno = ConvertErrno(errno, group)`——驱动设置 errno 则透传，`errno==0`（驱动未设置）按组兜底。

**Status**: accepted

**Consequences**:
- 转换层只保证"每个 urma 错误都有 errno 且值为合法 errno"；对外接口 POSIX 合规由各调用点手写 errno（本地校验 `EBADF`/`EINVAL`/已关闭→`ENOTCONN`）+ 转换层共同保证。
- 接线缝：紧邻 `jetty_->Post*` / `UrmaApi::urma_*` 拿到返回值处；本地校验 errno 不经转换层。
- INVENTORY（`doc/ubsocket/UBSOCKET-URMA-INTERFACE-INVENTORY.ch.md`）只记录 SDK 错误分支行为事实（出错返回值/errno/原因），是接线与排查输入，不承担转换规则。

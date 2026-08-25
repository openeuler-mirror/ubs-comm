# IO-BUF 模块测试附录 (csrc/iobuf/)

与 `ut-gen/SKILL.md` 配合使用。零拷贝内存管理: Block ABI 对齐 + UMQ qbuf pool 回调。

## 模块范围(2026-08-24 实测)

- `ubsocket_iobuf.h` — Block/BlockRef/BlockCache 结构体(与 brpc `IOBuf::Block` 手工对齐的 ABI 契约)
- `ubsocket_zcopy_adapter.{h,cpp}` — **`ubsocket_zcopy_adapter.cpp` 仅 19 行**,只剩全局变量 `g_zcopy_allocator` 定义(旧文档称 242 行/零拷贝实现——已被整体重构,当前实现语义见 `CONTEXT.md` §Block 零拷贝)
- `csrc/` 顶层另有 `ubsocket_iobuf.h` 关联的 UMQ qbuf pool 回调(`blockmem_allocate/deallocate` → `UmqZeroCopyAllocator` → `umq_buf_alloc/umq_buf_free`)

## 现状与空白点

- **当前没有任何 iobuf 测试**——`iobuf_zcopy_adapter_test` 已随 commit `61db74c0` 删除;本模块是全仓空白点,优先补
- 零拷贝链路涉及 ABI 对齐(reinterpret_cast 互转,无编译期校验)与 brpc 回调契约,`brpc/` 已从源码树移除——测试应聚焦: `ubsocket_iobuf.h` 的 struct 布局/大小、`UmqZeroCopyAllocator` 对 `umq_buf_alloc/free` 的调用、`g_zcopy_allocator` 生命周期

## 特有陷阱

1. **ABI 无编译期校验** — Block 结构体与 brpc 版本靠手工维护;测试可锁住 `sizeof`/字段偏移(若发现与上层库不符是产品 bug,不是测试问题)
2. **`RecordAndSetBrpcAllocator` 修改指针指向的值** — 若测试涉及 allocator 回调注册,断言前保存旧值(`alloc_addr_origin_` 语义),别直接比较已被改写的变量(旧文档陷阱,当前代码如已重构需先 grep 验证)
3. **qbuf 生命周期** — 测试 mock `umq_buf_alloc/umq_buf_free` 时注意 `buf_data` headroom 语义(placement-new Block 于 `buf_data - sizeof(Block)`),构造 mock buffer 时留出 headroom

## 边界清单

(占位——本模块无 .cpp 认领任务;如顺带覆盖 `.h` 中边界敏感 inline 代码,在此登记实例。规则见 `ut-gen/SKILL.md` §2 质量加固目标;iobuf 层候选: `Block` ABI 的 `sizeof`/字段偏移锁定、headroom 恰等于 `sizeof(Block)` 的零拷贝边界)。

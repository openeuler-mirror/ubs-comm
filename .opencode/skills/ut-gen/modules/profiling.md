# Profiling 模块测试附录 (csrc/profiling/)

与 `ut-gen/SKILL.md` 配合使用。性能追踪与统计(打点、tracepoint、统计导出)。

## 模块范围(2026-08-24 实测)——四层结构

- 顶层: `ubsocket_prof.{h,cpp}`
- `impl/`(17 个文件): `ubsocket_prof_tracer.{h,cpp}`、`ubsocket_prof_tracer_ext.{h,cpp}`、`ubsocket_prof_tracepoint.{h,cpp}`、`ubsocket_prof_tracepoint_combiner.{h,cpp}`、`ubsocket_prof_tracepoint_combiner_ext.{h,cpp}`、`ubsocket_prof_tracepoint_dumper.{h,cpp}`、`ubsocket_prof_tracepoint_dumper_ext.{h,cpp}`、`ubsocket_prof_tracepoint_ext.h`、`ubsocket_prof_tracepoint_group.h`、`ubsocket_prof_tracepoint_group_ext.h`
- `probe/`: `probe_manager.h`(纯头,259 行)
- `statistics/`(11 个文件): `cli_message.h`、`rx_stat_block.h`、`rx_stat_defs.h`、`stat_exporter.{h,cpp}`、`stat_exporter_defs.h`、`statistics.{h,cpp}`、`statistics_statsmgr.h`、`tx_stat_block.h`、`tx_stat_defs.h`、`ubsocket_print_stats_mgr.h`
- `trace/`: `ubsocket_trace.{h,cpp}`

## 现状(2026-08-24 实测)

- **旧"84.2% 已达标"结论失效**——四层结构下新增文件大量 0% 覆盖: `probe/probe_manager.h` 0%(259 行)、`statistics/statistics.cpp` 0%、`statistics/stat_exporter.cpp` 0%(170 行)、`impl/ubsocket_prof_tracer_ext.cpp` 0%(144 行)、`trace/ubsocket_trace.cpp` 0%;仅 `ubsocket_prof.cpp` 49.1%
- 模块目标与全仓一致: 行 ≥80% / 分支 ≥50%(ADR-0003),无豁免

## 现有测试

`unit_test/profiling/ubsocket_profiling_test.cpp` → target `profiling_test`。

**构建形态(轻量模板)**: 不链 `ubsocket_static`,只链 `GTest::gtest_main + mockcpp`,8 个 profiling 实现 `.cpp` + `csrc/common/ubsocket_global_setting.cpp` 直接编入 source(见 `unit_test/profiling/CMakeLists.txt`)。此形态适合"单模块、依赖少"的测试;依赖多时仍用 §6 顶层模板链 `ubsocket_static`。

## 特有陷阱

1. **`ProfilingTPId` 枚举新增值必须追加在 `UBSOCKET_PROF_COUNT` 之前** — 保持已有类型号不变,否则打点语义错乱
2. **`ProbeManager` 是 LeakySingleton 类** — 测试需 `ProbeManager::GetInstance().Stop()` 清理(§单例清理三件套)
3. **poller 线程 trace 爆炸** — `TxCqePoller` 周期调用 `PollUmqTxInternal` 会写 SplitTrace;生产代码已走 `DrainTxCqe(trace=nullptr)` 独立路径。测试涉及 poller 时同样避免触发打点路径,或验证 trace 计数而非内容
4. **本地变量命名冲突** — 中段新增变量需检查后续同名变量(`conflicting declaration`),用独立命名(`poll_ret` 而非 `ret`)
5. **头文件签名与 .cpp 不一致** — 打点参数变更后必须同步 `.h` 与 `.cpp`(Bazel/GCC release 报 `no declaration matches`)

## 打点设计参考

性能打点分析与子阶段诊断见 `docs/ubsocket/performance/UBSOCKET-PERF-TRACEPOINT-ANALYSIS.ch.md`(FinalizeIo p99 长尾、NotifyReadable 批处理等)——写 profiling 测试前先读,避免踩已修复的坑。

## 边界清单

(占位——本模块首次认领时填写) 列出文件内**边界敏感类判定点**的具体实例(规则见 `ut-gen/SKILL.md` §2 质量加固目标;profiling 层候选: trace 缓冲满/空、`RPC_ADPT_FD_MAX` 固定环形队列边界、统计导出阈值、`ProfilingTPId` 枚举边界 `UBSOCKET_PROF_COUNT`)。评审按此清单核对边界值 + 相邻值用例;认领时发现的新边界判定点先登记再写用例。

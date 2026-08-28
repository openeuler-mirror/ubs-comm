# UBSocket csrc 覆盖率数据源

> **唯一权威**: 本文是 ubsocket 覆盖率数字的唯一来源——所有行/函数/分支百分比只在本文件出现一次。
> 写 UT 的规则见 `.opencode/skills/ut-gen/SKILL.md`(含 `modules/` 分支附录);分工与认领见 `UBSOCKET-CLAIMING.md`(协调页);政策见仓根 `docs/adr/0001-coverage-policy-per-module-80-50-no-cap.md`。
> **禁止手改数字**: 本文件所有数字由覆盖率重跑生成。数字过期 → 按 §10 刷新,不手改;认领状态、进度、人员分工属于协调页,不写在本文件。

## 1. 快照信息

| 项 | 值 |
|----|----|
| 快照日期 | 2026-08-28 |
| 最近刷新人 | AI(opencode) — `ubsocket_trace.{h,cpp}` 分支覆盖修复 |
| 生成方式 | `make coverage`(见 §10) |
| 工具链 | gtest 1.12.1 / mockcpp v2.7 / lcov 2.5 |
| 测试现状 | 34 个 target / 865 个 case,34/34 通过 |
| 报告文件数 | 128(50 `.cpp` + 78 `.h`) |
| 快照日期 | 2026-08-27 |
| 最近刷新人 | yankai |
| 生成方式 | `build/build_umq_and_ubsocket.sh`(USE_URMA_STUB=on UMQ_BUILD=on UBSOCKET_UT=on UBSOCKET_COVERAGE=on,见 §10) |
| 工具链 | gtest 1.12.1 / mockcpp v2.7 / lcov 1.16 |
| 测试现状 | 47 个 target / 1540 个 case,47/47 通过 |
| 报告文件数 | 121(47 `.cpp` + 74 `.h`) |

## 2. 全局指标

| 行 | 函数 | 分支 |
|----|------|------|
| 49.9%(6824/13686) | 67.7%(1084/1602) | 37.5%(5650/15050) |

## 3. 覆盖率政策(口径)

- 每个模块目标: 行 ≥80% / 分支 ≥50%,越高越好(`docs/adr/0001-coverage-policy-per-module-80-50-no-cap.md`)
- 软性强制: 当前不设 CI 门禁;全仓行覆盖到 ~60% 时重新讨论是否收紧
- 认领、分工、验收均以 §4 模块汇总 + §5 逐文件表为准;数字变化只来自 §10 重跑

## 4. 模块汇总

| 模块 | 文件数 | 行% | 函数% | 分支% |
|------|-------|-----|-------|-------|
| common | 29 | 94.9 | 89.3 | 70.0 |
| core | 24 | 48.5 | 68.0 | 29.2 |
| core/umq | 33 | 58.5 | 69.4 | 41.1 |
| iobuf | 2 | 53.1 | 66.7 | 29.5 |
| profiling | 28 | 15.9 | 25.2 | 9.3 |
| top-level | 5 | 1.9 | 4.3 | 1.9 |
| **全仓** | **121** | **49.9** | **67.7** | **37.5** |
注: iobuf 唯一的 `.cpp`(`ubsocket_zcopy_adapter.cpp`)无可执行行未纳入(见 §7),两行数据全部来自 `.h`。

## 5. 逐文件明细(.cpp,51 个)
## 5. 逐文件明细(.cpp,47 个)

> 认领与分工的输入表。文件路径相对 `csrc/<模块>/`;行数 = 可执行行(LF);百分比 = 行 / 函数 / 分支。`0.0` 即零覆盖。
> 刷新: 用 §10 命令 B 的输出整表替换本节。

| 模块 | 文件 | 行数 | 行% | 函数% | 分支% |
|------|------|-----|-----|-------|-------|
| common | ubsocket_global_setting.cpp | 177 | 42.4 | 40.0 | 36.4 |
| common | ubsocket_link_trace.cpp | 10 | 0.0 | 0.0 | 0.0 |
| common | ubsocket_lock.cpp | 143 | 47.6 | 61.9 | 19.1 |
| common | ubsocket_port_cooldown.cpp | 17 | 100.0 | 100.0 | 61.1 |
| common | ubsocket_signal_handler.cpp | 4 | 100.0 | 100.0 | 56.2 |
| common | ubsocket_thread_pool.cpp | 86 | 87.2 | 100.0 | 49.2 |
| core | ubsocket_bigdata.cpp | 1422 | 3.2 | 17.0 | 0.9 |
| core | ubsocket_core_types.cpp | 21 | 90.5 | 100.0 | 43.9 |
| core | ubsocket_data_rx.cpp | 103 | 0.0 | 0.0 | 0.0 |
| core | ubsocket_data_tx.cpp | 74 | 0.0 | 0.0 | 0.0 |
| core | ubsocket_event_epoll.cpp | 550 | 0.0 | 0.0 | 0.0 |
| core | ubsocket_socket.cpp | 114 | 0.0 | 0.0 | 0.0 |
| core | ubsocket_socket_acceptor.cpp | 199 | 1.5 | 6.2 | 0.6 |
| core | ubsocket_socket_connector.cpp | 47 | 0.0 | 0.0 | 0.0 |
| core | ubsocket_socket_helper.cpp | 267 | 19.1 | 20.0 | 7.3 |
| core | ubsocket_tx_cqe_poller.cpp | 392 | 56.6 | 62.5 | 33.6 |
| core | ubsocket_wakeup_event.cpp | 48 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_backend.cpp | 349 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_buffer_receive_queue.cpp | 208 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_conn_helper.cpp | 159 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_data_rx_ops.cpp | 286 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_data_tx_ops.cpp | 491 | 4.7 | 18.2 | 2.0 |
| core/umq | umq_errno_converter.cpp | 73 | 82.2 | 100.0 | 88.2 |
| core/umq | umq_setting.cpp | 209 | 14.4 | 43.8 | 5.3 |
| core/umq | umq_share_jfr_epoll_runner_ops.cpp | 371 | 25.9 | 66.7 | 10.1 |
| core/umq | umq_socket.cpp | 498 | 15.7 | 36.1 | 5.7 |
| core/umq | umq_socket_acceptor.cpp | 324 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_socket_connector.cpp | 402 | 28.4 | 50.0 | 13.8 |
| core/umq | umq_tp_event_epoll_runner_ops.cpp | 19 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_tp_tx_epoll_runner_ops.cpp | 148 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_tp_wait_queue.cpp | 66 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_transport_pool.cpp | 229 | 0.0 | 0.0 | 0.0 |
| core/umq | umq_tx_helper.cpp | 314 | 5.4 | 20.0 | 3.7 |
| profiling | ubsocket_prof_tracepoint_combiner.cpp | 50 | 52.0 | 60.0 | 24.4 |
| profiling | ubsocket_prof_tracepoint_combiner_ext.cpp | 53 | 90.6 | 100.0 | 58.9 |
| profiling | ubsocket_prof_tracepoint_dumper.cpp | 9 | 77.8 | 100.0 | 25.0 |
| profiling | ubsocket_prof_tracepoint_dumper_ext.cpp | 9 | 77.8 | 100.0 | 25.0 |
| profiling | ubsocket_prof_tracer.cpp | 99 | 64.6 | 71.4 | 28.7 |
| profiling | ubsocket_prof_tracer_ext.cpp | 144 | 92.4 | 100.0 | 64.9 |
| profiling | stat_exporter.cpp | 170 | 99.4 | 100.0 | 67.1 |
| profiling | statistics.cpp | 48 | 97.9 | 100.0 | 69.7 |
| profiling | ubsocket_trace.cpp | 44 | 100.0 | 100.0 | 66.7 |
| profiling | ubsocket_prof.cpp | 55 | 49.1 | 60.0 | 21.1 |
| common | common/ubsocket_global_setting.cpp | 177 | 99.4 | 100.0 | 98.7 |
| common | common/ubsocket_lock.cpp | 149 | 92.6 | 100.0 | 71.4 |
| common | common/ubsocket_thread_pool.cpp | 86 | 94.2 | 90.0 | 61.2 |
| common | common/ubsocket_port_cooldown.cpp | 17 | 100.0 | 100.0 | 61.1 |
| common | common/ubsocket_link_trace.cpp | 10 | 100.0 | 100.0 | 87.5 |
| common | common/ubsocket_signal_handler.cpp | 4 | 100.0 | 100.0 | 100.0 |
| core | core/ubsocket_bigdata.cpp | 1484 | 3.6 | 15.5 | 1.4 |
| core | core/ubsocket_event_epoll.cpp | 559 | 98.4 | 75.6 | 64.5 |
| core | core/ubsocket_socket_helper.cpp | 439 | 26.7 | 46.4 | 13.3 |
| core | core/ubsocket_tx_cqe_poller.cpp | 392 | 85.7 | 87.5 | 66.8 |
| core | core/ubsocket_socket_acceptor.cpp | 209 | 93.3 | 93.8 | 62.7 |
| core | core/ubsocket_socket.cpp | 140 | 0.0 | 0.0 | 0.0 |
| core | core/ubsocket_data_rx.cpp | 87 | 98.9 | 100.0 | 68.4 |
| core | core/ubsocket_data_tx.cpp | 74 | 86.5 | 100.0 | 56.8 |
| core | core/ubsocket_wakeup_event.cpp | 48 | 100.0 | 100.0 | 83.3 |
| core | core/ubsocket_socket_connector.cpp | 47 | 97.9 | 100.0 | 58.6 |
| core | core/ubsocket_core_types.cpp | 21 | 100.0 | 100.0 | 47.0 |
| core/umq | core/umq/umq_socket.cpp | 650 | 12.6 | 30.4 | 6.7 |
| core/umq | core/umq/umq_data_tx_ops.cpp | 496 | 94.8 | 100.0 | 61.0 |
| core/umq | core/umq/umq_socket_connector.cpp | 402 | 28.4 | 50.0 | 18.4 |
| core/umq | core/umq/umq_share_jfr_epoll_runner_ops.cpp | 384 | 27.6 | 77.8 | 13.9 |
| core/umq | core/umq/umq_backend.cpp | 349 | 0.0 | 0.0 | 0.0 |
| core/umq | core/umq/umq_socket_acceptor.cpp | 325 | 18.2 | 21.4 | 11.7 |
| core/umq | core/umq/umq_tx_helper.cpp | 314 | 97.1 | 100.0 | 78.6 |
| core/umq | core/umq/umq_data_rx_ops.cpp | 290 | 100.0 | 100.0 | 62.1 |
| core/umq | core/umq/umq_transport_pool.cpp | 229 | 97.4 | 100.0 | 69.3 |
| core/umq | core/umq/umq_setting.cpp | 209 | 97.6 | 100.0 | 97.9 |
| core/umq | core/umq/umq_buffer_receive_queue.cpp | 208 | 92.8 | 100.0 | 81.1 |
| core/umq | core/umq/umq_conn_helper.cpp | 159 | 100.0 | 100.0 | 60.0 |
| core/umq | core/umq/umq_tp_tx_epoll_runner_ops.cpp | 148 | 99.3 | 100.0 | 70.4 |
| core/umq | core/umq/umq_errno_converter.cpp | 73 | 83.6 | 100.0 | 89.7 |
| core/umq | core/umq/umq_tp_wait_queue.cpp | 66 | 97.0 | 100.0 | 78.8 |
| core/umq | core/umq/umq_tp_event_epoll_runner_ops.cpp | 19 | 100.0 | 100.0 | 68.8 |
| profiling | profiling/statistics/stat_exporter.cpp | 172 | 0.0 | 0.0 | 0.0 |
| profiling | profiling/impl/ubsocket_prof_tracer_ext.cpp | 150 | 0.0 | 0.0 | 0.0 |
| profiling | profiling/impl/ubsocket_prof_tracer.cpp | 99 | 82.8 | 100.0 | 76.1 |
| profiling | profiling/ubsocket_prof.cpp | 55 | 61.8 | 100.0 | 32.1 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp | 40 | 0.0 | 0.0 | 0.0 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_combiner.cpp | 44 | 86.4 | 80.0 | 63.6 |
| profiling | profiling/statistics/statistics.cpp | 48 | 0.0 | 0.0 | 0.0 |
| profiling | profiling/trace/ubsocket_trace.cpp | 44 | 0.0 | 0.0 | 0.0 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_dumper.cpp | 9 | 77.8 | 100.0 | 50.0 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp | 9 | 0.0 | 0.0 | 0.0 |
| top-level | ubsocket_sock.cpp | 180 | 5.6 | 7.4 | 4.6 |
| top-level | ubsocket.cpp | 169 | 0.0 | 0.0 | 0.0 |
| top-level | ubsocket_data.cpp | 101 | 0.0 | 0.0 | 0.0 |
| top-level | ubsocket_epoll.cpp | 68 | 0.0 | 0.0 | 0.0 |
| top-level | ubsocket_sock.cpp | 180 | 5.6 | 7.4 | 4.1 |
| under_api | dl_api.cpp | 25 | 0.0 | 0.0 | 0.0 |
| under_api | dl_libc_api.cpp | 124 | 0.0 | 0.0 | 0.0 |
| under_api | dl_urma_api.cpp | 267 | 0.0 | 0.0 | 0.0 |

## 6. 零覆盖 .h(12 个,共 1372 行)

> 仅列零覆盖的 `.h`;部分覆盖的 `.h` 在 `coverage_report/index.html` 查。文件路径相对 `csrc/<模块>/`。
> 刷新: 用 §10 命令 C 的输出整表替换本节。

| 模块 | 文件 | 行数 |
|------|------|-----|
| common | ubsocket_link_trace.h | 11 |
| common | ubsocket_profiling.h | 20 |
| core | ubsocket_bigdata_order.h | 51 |
| core | ubsocket_wakeup_event.h | 5 |
| core/umq | umq_buf_converter.h | 30 |
| core/umq | umq_buffer_receive_queue.h | 4 |
| core/umq | umq_intrusive_buf_queue.h | 47 |
| core/umq | umq_socket_acceptor.h | 5 |
| core/umq | umq_tp_event_epoll_runner_ops.h | 8 |
| core/umq | umq_tp_tx_epoll_runner_ops.h | 18 |
| core/umq | umq_tp_wait_queue.h | 14 |
| core/umq | umq_transport_pool.h | 7 |
| core | core/ubsocket_bigdata_order.h | 51 |
| core/umq | core/umq/umq_eid_table.h | 98 |
| profiling | profiling/statistics/statistics.h | 667 |
| profiling | profiling/statistics/ubsocket_print_stats_mgr.h | 198 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_ext.h | 108 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_dumper_ext.h | 158 |
| profiling | profiling/statistics/cli_message.h | 39 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_group_ext.h | 24 |
| profiling | profiling/impl/ubsocket_prof_tracer_ext.h | 15 |
| profiling | profiling/statistics/stat_exporter.h | 5 |
| profiling | profiling/impl/ubsocket_prof_tracepoint_combiner_ext.h | 1 |
| top-level | ubsocket_struct_helper.h | 8 |

## 7. 未纳入报告的文件(11 个)

> 报告覆盖 csrc 下所有含可执行行且参与当前构建的文件;以下文件不在报告中,不产生 UT 任务,覆盖率口径不含它们。

| 文件 | 原因 |
|------|------|
| `cli/` ×4(`cli_client.cpp`、`cli_args_parser.cpp`、`terminal_display.cpp` 等) | `UBSOCKET_BUILD_CLI` 默认 `OFF`,未参与构建 |
| `core/urma/` ×4(`urma_backend.cpp`、`urma_setting.cpp`、`urma_socket.cpp`、`urma_wrapper.cpp`) | `BUILD_URMA_DLOPEN_BACKEND=OFF`,未参与构建 |
| `under_api/dl_umq_api.cpp` | 实现整体在 `#ifdef UMQ_DLOPEN_BACKEND_ENABLED` 内,adapter 后端(默认)下为空翻译单元 |
| `iobuf/ubsocket_zcopy_adapter.cpp` | 19 行,仅 `g_zcopy_allocator` 全局变量定义,无可执行行 |
| `ubsocket_cntl.cpp` | 11 行,仅 include + 声明,无可执行行 |

## 8. 数据口径

- 报告源: `src/ubsocket/build/coverage_filtered.info`;过滤规则(CMakeLists `coverage` target 实际值): `*/_deps/*` `*/usr/include/*` `/opt/*` `*/3rdparty/*` `*/unit_test/*` `*/tools/*` `*/csrc/under_api/*`
- lcov 1.16 只支持 `--ignore-errors gcov`(旧配置的 `unused,range` 不支持,会报 unknown argument)
- 必须含 `--initial --capture` 步骤,否则零覆盖文件不纳入
- 模块划分与 `ut-gen/modules/` 分支一致;`top-level` = `csrc/` 根目录的 entry 文件

## 9. 报告产出物

| 产物 | 路径 | 用途 |
|------|------|------|
| HTML 报告 | `src/ubsocket/build/coverage_report/index.html` | 文件级 + 行级可视化 |
| 总览 TXT | `src/ubsocket/build/coverage_summary.txt` | 全局 3 行数字 |
| 详细 TXT | `src/ubsocket/build/coverage_detailed.txt` | 每文件行/函数/分支率 |
| tracefile | `src/ubsocket/build/coverage_filtered.info` | lcov 原始数据,本文件数字的来源 |

## 10. 刷新(全员可执行)

> 没有专职协调人——任何人都可以刷新本文件: 认领前(看起点)、合入前(看增量)、阶段结束(全员同步)、里程碑达成(确认数字)时各刷一次即可。

1. **重跑**:
   ```bash
   # 方式一(推荐,脚本自含环境变量)
   UMQ_BUILD=on UBSOCKET_UT=on UBSOCKET_COVERAGE=on bash build/build_umq_and_ubsocket.sh
   # 方式二(build 目录已配置 coverage target 时)
   cd src/ubsocket/build && make coverage
   ```
2. **重新生成表格**: 在 `src/ubsocket/build` 下执行以下命令,输出为 markdown 表行,直接粘贴替换对应章节整表(表头保留)
   - §2 全局指标: 读 `coverage_summary.txt` 三行数字
   - §4 模块汇总(命令 A):
     ```bash
     awk '
     /^SF:/ { file = substr($0, 4); if (match(file, /\/csrc\//)) { rel = substr(file, RSTART + 6) } else { rel = file }
       skip = (rel in seen); seen[rel] = 1; lf = lh = fnf = fnh = brf = brh = 0; next }
     /^LF:/ { sub(/^LF:/, "", $0); lf = $0; next }
     /^LH:/ { sub(/^LH:/, "", $0); lh = $0; next }
     /^FNF:/ { sub(/^FNF:/, "", $0); fnf = $0; next }
     /^FNH:/ { sub(/^FNH:/, "", $0); fnh = $0; next }
     /^BRF:/ { sub(/^BRF:/, "", $0); brf = $0; next }
     /^BRH:/ { sub(/^BRH:/, "", $0); brh = $0; next }
     /^end_of_record/ { if (skip) next
       mod = (rel ~ /^core\/umq\//) ? "core/umq" : (rel ~ /^common\//) ? "common" : (rel ~ /^core\//) ? "core" : (rel ~ /^profiling\//) ? "profiling" : (rel ~ /^iobuf\//) ? "iobuf" : (rel ~ /^under_api\//) ? "under_api" : "top-level"
       cnt[mod]++; LF[mod] += lf; LH[mod] += lh; FNF[mod] += fnf; FNH[mod] += fnh; BRF[mod] += brf; BRH[mod] += brh; next }
     END { for (m in cnt) { printf "| %s | %d | %.1f | %.1f | %.1f |\n", m, cnt[m], 100 * LH[m] / LF[m], 100 * FNH[m] / FNF[m], 100 * BRH[m] / BRF[m]
            tcnt += cnt[m]; tLF += LF[m]; tLH += LH[m]; tFNF += FNF[m]; tFNH += FNH[m]; tBRF += BRF[m]; tBRH += BRH[m] }
          printf "| **全仓** | **%d** | **%.1f** | **%.1f** | **%.1f** |\n", tcnt, 100 * tLH / tLF, 100 * tFNH / tFNF, 100 * tBRH / tBRF }' coverage_filtered.info | sort -u
     ```
   - §5 逐文件 .cpp(命令 B):
     ```bash
     awk '
     /^SF:/ { file = substr($0, 4); if (match(file, /\/csrc\//)) { rel = substr(file, RSTART + 6) } else { rel = file }
       skip = (rel in seen); seen[rel] = 1; lf = lh = fnf = fnh = brf = brh = 0; next }
     /^LF:/ { sub(/^LF:/, "", $0); lf = $0; next }
     /^LH:/ { sub(/^LH:/, "", $0); lh = $0; next }
     /^FNF:/ { sub(/^FNF:/, "", $0); fnf = $0; next }
     /^FNH:/ { sub(/^FNH:/, "", $0); fnh = $0; next }
     /^BRF:/ { sub(/^BRF:/, "", $0); brf = $0; next }
     /^BRH:/ { sub(/^BRH:/, "", $0); brh = $0; next }
     /^end_of_record/ { if (skip || rel !~ /\.cpp$/) next
       pct = (lf > 0) ? sprintf("%.1f", 100 * lh / lf) : "0.0"
       fpct = (fnf > 0) ? sprintf("%.1f", 100 * fnh / fnf) : "0.0"
       bpct = (brf > 0) ? sprintf("%.1f", 100 * brh / brf) : "0.0"
       mod = (rel ~ /^core\/umq\//) ? "core/umq" : (rel ~ /^common\//) ? "common" : (rel ~ /^core\//) ? "core" : (rel ~ /^profiling\//) ? "profiling" : (rel ~ /^under_api\//) ? "under_api" : "top-level"
       printf "| %s | %s | %d | %s | %s | %s |\n", mod, rel, lf, pct, fpct, bpct; next }' coverage_filtered.info | sort -t'|' -k2,2 -k4,4rn
     ```
   - §6 零覆盖 .h(命令 C):
     ```bash
     awk '
     /^SF:/ { file = substr($0, 4); if (match(file, /\/csrc\//)) { rel = substr(file, RSTART + 6) } else { rel = file }
       skip = (rel in seen); seen[rel] = 1; lf = lh = 0; next }
     /^LF:/ { sub(/^LF:/, "", $0); lf = $0; next }
     /^LH:/ { sub(/^LH:/, "", $0); lh = $0; next }
     /^end_of_record/ { if (skip || rel !~ /\.h$/ || lf == 0 || lh != 0) next
       mod = (rel ~ /^core\/umq\//) ? "core/umq" : (rel ~ /^common\//) ? "common" : (rel ~ /^core\//) ? "core" : (rel ~ /^profiling\//) ? "profiling" : (rel ~ /^iobuf\//) ? "iobuf" : (rel ~ /^under_api\//) ? "under_api" : "top-level"
       printf "| %s | %s | %d |\n", mod, rel, lf; next }' coverage_filtered.info | sort -t'|' -k2,2 -k4,4rn
     ```
3. **替换并提交**: 更新 §1 快照日期与最近刷新人、§2/§4/§5/§6 → `git pull` 后提交。同一天多人刷新以最后提交为准
4. **禁止**: 手改数字;把数字复制到其它文档(认领表只存状态,见协调页)

# 发布检查清单（T110）—— v1.0.0 发布候选（2026-12-23）

对照 `spec.md §6` 成功指标（SC-01..SC-05）与发布产物逐项核对。

## 成功指标

| 编号 | 内容 | 状态 | 证据 / 缺口 |
|---|---|---|---|
| SC-01 | US-01..US-08 验收场景由自动化测试覆盖并通过 | ✅（US-06 注记） | US-01/02/03/04/05/07/08 各有自动化测试（`it.net_server`/`it.net_client`/`it.pipeline_echo`/`unit.pipeline`/`unit.connection`/`it.unified_handler`/`it.http_router`/`it.rpc` 等，共 69 套件 dev+tsan 全绿）；US-06 协程：`unit.coroutine` 覆盖 `Task/SleepFor/RequestAsync`（无连接级协程回显示例，属 v1 声明的非目标） |
| SC-02 | QAS-01..QAS-12 有对应测试/基准/脚本并纳入 CI 或发布前检查 | ✅（QAS-01 吞吐边界见注） | QAS-01：100k 并发空闲连接建立 1,641 B/连接 + `bench_soak` 570s 保持 RSS/fd 零增长 + 单连接 P99 64.3µs + soak 探测 P99 458µs + 100k 活跃连接回显 417k msg/s（单驱动，10s）与 1.25M msg/s（8 驱动+4 IO 线程，570s，0 错误）；QAS-02：10k/100k 空闲连接 ≈1.6KiB/连接 ≤4KiB；QAS-03/04/05/06：fault/integration 套件（慢客户端/连接风暴/优雅关闭/风暴）；QAS-07：指标 A/B 5 对噪声内、空迭代 15%；QAS-08：随机冒烟 + 协议 fuzz 冒烟；QAS-09：epoll/io_uring 共享 Poller 契约测试；QAS-10：quickstart 演练 128s（≤30min）；QAS-11：`bench_soak` + `soak.lifecycle`；QAS-12：`unit.hot_path_alloc` 6 项稳态零分配断言。**注记**：100k 吞吐为 14 逻辑核 WSL 同进程回环（8 驱动线程 + 4 IO 线程，570s）；火焰图 3 个代表性负载（`docs/performance/flamegraphs/`） |
| SC-03 | `tasks.md` Phase 0–11 完成，Phase 12 产出候选 | ✅（环境项注记） | 111/112 已完成（99.1%）；未勾选 1 条：T102 nightly 首次调度实跑（工作流已配 3×10 分钟 fuzz + 语料 artifact）；T005 CI 已远端实跑 7/7 jobs 全绿（run 51335428838；文档提交 38a28be run 51336352043 亦全绿）；T049 libFuzzer 已用 Clang 18.1.3 实跑（3 目标各 120s、0 crash）、T022/T095/T106/T108 已完成；协议族 T201–T231 全部完成 |
| SC-04 | io_uring 后端可插拔验证完成（ADR-0002 决策输入） | ✅ | `IoUringPoller`（就绪复用 Poller 后端，原生 syscall，无 liburing）通过 `poller_contract.h` 契约测试（`unit.io_uring_poller` 6 用例，含 EventLoop 集成）；`bench_io_uring` 对比：pingpong +137%、单 loop TCP 回显 -39% → **默认保持 epoll**（ADR-0002 已更新）；原生异步读写/多 shot poll 为后续候选 |
| SC-05 | 示例插件（自定义协议 + Prometheus 导出器）可作为二次开发模板 | ✅ | `examples/custom_codec_plugin`（约 150 行，核心 0 改动）+ `examples/prometheus_exporter`（curl 实测）；`docs/plugin-guide.md` 配套 |

## 发布前检查命令（WSL）

```bash
bash tools/wsl_build.sh dev      # 69 套件（ASAN/UBSAN + -Werror）
bash tools/wsl_build.sh tsan     # 69 套件（TSAN）
python3 tools/dependency_check.py
python3 tools/gen_metrics.py --strict   # 30/30 指标接线
bash tools/format_check.sh && bash tools/tidy_check.sh
python3 tools/abi_check.py --check --libs-dir build/bench   # 10 库 696 个 netio:: 符号
# 可选构建：TLS（-DNETIO_WITH_TLS=ON：unit.tls_transport 13 用例 + it.net_server_tls 3 用例）、
#           ZLIB（-DNETIO_WITH_ZLIB=ON：WebSocket 3 套件）、动态插件（-DNETIO_ENABLE_DYN_PLUGIN=ON）
bash tools/wsl_build.sh bench
./build/bench/benchmarks/bench_echo --connections 16 --message-size 64 --duration 2 \
    --report /tmp/echo.json
python3 tools/bench_compare.py /tmp/echo.json benchmarks/baseline.json
ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --connections 100000 --spread-sources 1 \
    --duration 570 --sample-interval 30 --ping-connections 16 --report /tmp/soak.json
ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --mode throughput --connections 100000 \
    --spread-sources 1 --duration 10 --window 4 --report /tmp/throughput.json
ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --mode throughput --connections 100000 \
    --spread-sources 1 --duration 570 --window 4 --driver-threads 8 --server-io-threads 4 \
    --report /tmp/throughput10m.json
bash tools/gen_api_docs.sh       # 需 doxygen（已本地实跑：1.18.0，产物 docs/api/html 已入 .gitignore）
python3 tools/gen_flamegraph.py /tmp/echo.svg -- ./build/bench/benchmarks/bench_echo --connections 16 --duration 5   # 需 perf
```

## 产物清单

- 源码/库：`include/netio/` 9 层公开头文件 + `src/` 实现；13 个 CMake 目标（含可选 `netio_tls`、`netio_rpc`）；
  `cmake/netioConfig.cmake.in` 安装导出（`find_package(netio CONFIG REQUIRED)`）
- 文档：`README.md`、`CHANGELOG.md`（`[1.0.0]` 候选定版）、`docs/protocols.md`、`docs/api-guide.md`、`docs/metrics.md`、
  `docs/coding-style.md`、`docs/plugin-guide.md`、`docs/performance/README.md`（含 T095 soak）、
  `docs/release/api-stability.md`、`constitution-compliance.md`、`release-checklist.md`、
  `quickstart-rehearsal.md`、`iteration-reviews.md`、`dependency-policy.md`、`sbom.json`、`abi_baseline.json`；
  `docs/Doxyfile` + `tools/gen_api_docs.sh`；`specs/001-netio-core/`（SDD 文档包，含 `quickstart.md`）
- 示例：`examples/echo`、`examples/prometheus_exporter`、`examples/production_template`、`examples/custom_codec_plugin`、
  `examples/http_server`、`examples/rpc_server`、`examples/tls_echo`（TLS 可选模块）
- 基准（12 个）：`bench_echo`、`bench_threadpool`、`bench_timer`（`--impl compare` heap/wheel）、`bench_loop_pingpong`、`bench_memory`、`bench_metrics_overhead`、
  `bench_backpressure`、`bench_protocol_codec`、`bench_udp`、`bench_tls`、`bench_io_uring`、`bench_soak`；
  `benchmarks/baseline.json`、`tools/bench_compare.py`
- 门禁脚本与 CI：`tools/{dependency_check,gen_metrics,format_check,tidy_check,abi_check,gen_sbom,gen_api_docs}.py|sh`、
  `tools/ci_local.sh`、`tools/wsl_build.sh`、`.github/workflows/{ci,nightly}.yml`（lint/build-test/optional-builds/tsan/docs/bench/nightly）
- 测试：69 套件（unit/integration/fault/soak）+ 可选模块 3 组 + `tests/fuzz/`（libFuzzer 目标 + 种子库）+ `tests/contract/`

## 版本与发布决策

- 版本：**1.0.0 发布候选**（`base/version.h` 与 CMake 同步；SBOM 版本 1.0.0）；API/ABI 稳定性承诺见 `docs/release/api-stability.md`。
- 已知开放项（不阻塞内部发布候选，对外公开发布前需处理）：
  1. ~~许可证~~ ✅ 2026-12-23：确定为 **Apache-2.0**（`LICENSE` + `NOTICE` 已补，SBOM 更新为 `Apache-2.0`，CMake 安装随 `doc/netio` 分发）；
  2. ~~远程 CI 环境~~ ✅ 2026-12-23：仓库推送至 https://github.com/colabory/netio，`ci` 工作流 run 51335428838 7/7 jobs 全绿（含 ABI/TLS/ZLIB/动态插件/tsan/docs/bench）；T049 libFuzzer 本地实跑 0 crash；T102 nightly 工作流已更新（3×10 分钟 + 语料 artifact），待首次 cron（03:17 UTC）或手动触发确认；
  3. ~~Doxygen 本地生成~~ ✅ 2026-12-23：conda-forge doxygen 1.18.0 实跑 `tools/gen_api_docs.sh`，生成 `docs/api/html`（687 文件，8.7 MB，已入 `.gitignore`）；3 条 Doxygen 1.18 中文 markdown 解析的良性 `<tt>` 警告，0 错误；
  4. **性能范围**：100k 并发回显吞吐已测（`bench_soak --mode throughput`：单驱动 417k msg/s/10s；8 驱动+4 IO 线程 **1.25M msg/s / 570s**，0 错误；边界为 14 逻辑核 WSL 同进程回环，非 16 核独立客户端进程）；火焰图已完成 3 个代表性负载（TCP/UDP/10k 吞吐，用户态采样、少量样本）；
  5. **v1 非目标**：原生异步 io_uring 读写、Windows/macOS 适配、HTTP 压缩/HTTP2、RPC IDL/压缩、连接级协程 awaitable、TLS 跨进程会话存储。

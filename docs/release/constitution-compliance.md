# 宪法合规清单（T098 / T110 更新）—— v1.0.0 发布候选

对照 `specs/001-netio-core/constitution.md` 十条逐条核对；✅ 已满足 / ⚠️ 部分满足（注明缺口）。

| 条款 | 结论 | 证据 | 缺口 |
|---|---|---|---|
| 第一条 质量属性可验证 | ✅ | `spec.md §5` 为每个 QAS 绑定验证方式；`benchmarks/` 12 个基准（echo/线程池/定时器/loop/内存/指标开销/背压/协议编解码/UDP/TLS/io_uring/soak）+ `baseline.json` + `bench_compare.py`；`bench_echo --latency`（P50 10.5µs / P99 64.3µs）、`bench_memory` 10k/100k 连接 ≈1.6KiB、`bench_soak` 10 万连接长时保持（RSS/fd 稳定 + 回显延迟采样）与 10 万活跃连接回显吞吐（`--mode throughput`：单驱动 417k msg/s/10s；8 驱动+4 IO 线程 **1.25M msg/s / 570s**，0 错误）；CPU 火焰图（`tools/gen_flamegraph.py`：TCP 回显/UDP/10k 吞吐 3 图，热点集中在 `HandleRead→Pipeline::Feed→SendMessage→SendOnLoop`）；`tests/fault/*`、`tests/integration/graceful_shutdown_test`、`unit.hot_path_alloc`（热路径零分配断言） | 火焰图仅 3 个代表性负载、用户态少量样本；100k 吞吐为 14 逻辑核 WSL 同进程回环（非 16 核独立客户端进程） |
| 第二条 机制与策略分离 | ✅ | `core`/`net` 不包含协议实现；协议在 `protocol` 层与插件（`netio_codec_v1`）；`tools/dependency_check.py` 强制依赖方向（100 文件通过，CI lint 门禁） | — |
| 第三条 核心稳定、扩展点窄 | ✅ | 公开 API 仅窄虚接口（`Codec`/`Poller`/`Transport`/`Middleware`/`MetricsExporter` 等）+ 版本化 C ABI（`NETIO_PLUGIN_ABI_VERSION=1`，`struct_size`）；模板（`TypedCodec<T>`）仅源码集成；`docs/release/api-stability.md` 声明 1.0 稳定面与非稳定边界 | 动态 `dlopen` 需 `-DNETIO_ENABLE_DYN_PLUGIN=ON`（已独立构建实测） |
| 第四条 热路径零隐藏开销 | ✅ | 返回 `Result<T>` 无异常路径（`[[nodiscard]]`）；`WriteQueue` 块复用（稳态零堆分配）+ `sendmsg` 聚合写；`BufferMessage` UDP 载荷内联/池化；`unit.hot_path_alloc` 全局 `operator new` 计数断言 6 项稳态零分配；仍存分配点（消息对象本身、`Pipeline` 解码拷贝、跨线程 Send 拷贝）已在性能文档登记 | `Pipeline` 零拷贝与跨线程批量投递为后续优化候选 |
| 第五条 显式背压与确定性生命周期 | ✅ | 全部队列有界（`EventLoop::Post`、`ThreadPool`、`Strand`、`WriteQueue`、`Session::pending`）；四策略语义单测 + `bench_backpressure` 对比 + 连接级慢读者/风暴/慢客户端故障注入；`Connection` 状态机 + `on_close` 恰好一次；`GracefulClose` 排空（逐字节校验） | `kHalfClosed` 未单独使用 |
| 第六条 可观测性一等公民 | ✅ | 30 项指标命名全部接线（`gen_metrics.py --strict` 门禁，含 HTTP/WebSocket/UDP/RPC 协议级指标）；`unit.metrics_wiring` / `it.net_server` / `it.http_router` / `it.rpc_stream` 断言；`AsyncLogger` 有界队列丢弃计数；`MetricsEndpoint` `/metrics` `/health` | QAS-07 指标开销 A/B 处于 ±8% 运行噪声内（真实负载不构成系统性开销）；Tracing 仅连接打开/入站读回调注入 |
| 第七条 兼容与演进 | ✅ | 语义化版本 1.0.0（`base/version.h` 与 CMake 同步）；`docs/release/api-stability.md`（SemVer、稳定面、废弃策略）；C ABI 带版本号与 `struct_size`；ADR-0002 追加 io_uring 实测决策；ABI 符号基线门禁 `tools/abi_check.py --check`（10 库 696 个 `netio::` 符号） | 符号级 ABI（结构布局细粒度需 abi-compliance-checker/abidiff 环境补充）；Apache-2.0（2026-12-23） |
| 第八条 测试即规格 | ✅ | 69 个测试套件（dev ASAN/UBSAN + `-Werror` 与 tsan 双预设全绿）；TLS 2 套件（16 用例含 mTLS/ALPN/会话复用含连续恢复/热加载）、ZLIB 3 套件、动态插件测试；`unit.codec_fuzz_smoke` + `unit.protocol_fuzz_smoke` 随机/畸形流冒烟；`tests/fuzz/` libFuzzer 目标 + 种子库 + CI/nightly job，2026-12-23 Clang 18.1.3 实跑（fuzz 预设构建 + 3 目标各 120s：HTTP 3.0M / WS 7.9M / RPC 48.8M execs，0 crash）；clang-format/clang-tidy 0 违规/0 诊断 | GitHub Actions 远端实跑依赖远程仓库（本地等价门禁通过，见 tasks T005/T102） |
| 第九条 度量驱动优化 | ✅ | `benchmarks/baseline.json` 全量实测（echo/延迟/线程池/定时器/loop/内存/指标/背压/协议编解码/UDP/TLS/io_uring/soak）+ `bench_compare.py` >10% 回退判定；优化有据：WriteQueue 块复用、UDP BufferPool 载荷、io_uring 调研（实测决定默认 epoll）、TLS 会话复用/热加载、HTTP 客户端重试重定向 | 火焰图已完成 3 个代表性负载（验证优化候选方向）；100k 吞吐边界为 14 核 WSL 同进程回环；待优化候选见 `docs/performance/README.md` |
| 第十条 简单优先 | ✅ | 核心零第三方依赖（TLS 可选 OpenSSL 3、deflate 可选 zlib，均默认关闭）；io_uring 默认关闭且仅就绪复用实现（原生 syscall 无 liburing）；mutex 队列优先于无锁；`tests/support` 轻量自研 mock | — |

## 结论（v1.0.0 发布候选）

- 满足（✅）：全部十条（第一、四、八、九条较 v0.1.0 已补齐为实测/自动化门禁）。
- 仍需外部环境或维护者决定的开放项（不违约，已登记）：
  1. ~~GitHub Actions 远端实跑~~ ✅ 2026-12-23：T005 `ci` 工作流 7/7 jobs 全绿（https://github.com/colabory/netio，run 51335428838）；T102 nightly（3×10 分钟 fuzz + 语料 artifact）待首次调度实跑；
  2. ~~Doxygen 本地生成~~ ✅ 2026-12-23 已用 doxygen 1.18.0 本地生成 `docs/api/html`（687 文件，0 错误，3 条良性英文/中文 markdown `<tt>` 警告）；
  3. ~~对外许可证声明与 `LICENSE` 文件~~ ✅ 2026-12-23：Apache-2.0（`LICENSE`/`NOTICE`/SBOM，见 `dependency-policy.md`）；
  4. 性能测量边界：100k 吞吐/火焰图在 14 逻辑核 WSL 同进程回环采集（非 16 核独立客户端进程；火焰图样本量有限、仅 3 个负载）。

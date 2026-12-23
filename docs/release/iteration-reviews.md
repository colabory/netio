# 迭代评审记录（T019/T029/T041/T051/T059/T067/T077/T087/T099/T111/T112）

> 说明：本项目为单人开发基线，以下评审为**自评审记录**：每个检查点汇总当时的验证证据、发现的缺陷与修复、未关闭风险与决策。逐条明细见 `specs/001-netio-core/tasks.md` 对应任务备注。

## 迭代 0 评审（T019，2026-12-21）

- **范围**：T001–T018（骨架、error、内存层、core 基础、契约/CI 骨架）
- **证据**：`unit.error/buffer_view/buffer_pool/buffer/object_pool/clock/timer/mock_poller/socket` 通过（dev+tsan）
- **发现与修复**：
  - GCC 下 `BufferPool(const Options& = {})` 嵌套聚合默认实参不合法 → 拆为默认构造 + 显式构造；
  - WSL2 新内核 ASLR 下 TSan 报 `unexpected memory mapping` → `wsl_build.sh` 对 tsan 预设改用 `setarch -R`；
  - 依赖检查放宽 `obs` 为横切层（与 `base` 同等）。
- **决策**：约束基线 v0.2（20 项问卷按建议值冻结，第 14 项待确认）。

## 迭代 1a 评审（T029）：事件循环与定时器

- **证据**：`unit.epoll_poller/channel/event_loop/event_loop_group`；`bench_loop_pingpong`（6.30M iter/s，avg 159ns）；`bench_timer`（100k 定时器 total 2.36M/s）
- **发现与修复**：
  - TSAN 捕获 `EventLoop::running()` 跨线程读普通 `bool` 的数据竞争 → 改 `std::atomic<bool>`；
  - 偶发超时定位为 `EventLoopGroup::RunOnAll` 的 `remaining` 在 Post 之后才赋值（任务提前递减下溢）→ 先初始化计数再 Post，投递失败在锁内递减。
- **决策**：本阶段保持最小堆定时器（10 万规模吞吐充分），分层时间轮（T022）按需演进。

## 迭代 1b 评审（T041）：传输与连接

- **证据**：`unit.tcp_transport/acceptor/connector/write_queue/connection`；`it.echo`（32 客户端回显）；`fault.slow_client`；`it.graceful_shutdown`（4×3MiB 排空）
- **发现与修复**：
  - ASAN 捕获 UAF：`Connector::Cleanup`/`TcpTransport::Close` 在 Channel 回调栈内同步 `channel_.reset()`，`HandleEvent` 返回后访问已释放对象 → 回调栈内只 `Remove()`，对象析构推迟；
  - 读/写/关闭/背压路径全部单测，GTest `TEST/TEST_F` 混用问题在后续协程测试中出现已修正。
- **未关闭风险**：`WriteQueue::Push` 每帧一次堆分配（记录为优化候选）；状态机 `kHalfClosed` 未单独使用。

## 迭代 1c 评审（T051）：协议 / 管线 / 会话

- **证据**：`unit.length_field_codec/line_codec/protocol_registry/pipeline/session`；`unit.codec_fuzz_smoke`；`it.pipeline_echo`
- **发现**：`LengthFieldCodec` 小端用例期望值写错（adjustment 语义），修正测试；协议错误传播（kError/kFatal）与 Pipeline 中间件短路、逆序出站全部覆盖。
- **决策**：解码器内部采用内部缓冲（先正确后优化）；libFuzzer 目标（T049）因本地无 Clang 延后。

## 迭代 1 风险评审（T059）：并发运行时

- **证据**：`unit.thread_pool/strand`、`it.thread_model`（4×2000 跨线程 Post 全执行；4×5000 跨线程 Send 背压/关闭竞态，on_close 恰好一次）
- **发现与修复**：`read_executor` 读回调经执行器时数据拷贝为自有 `shared_ptr<string>`；TSAN 在跨线程 Send/关闭/Strand/ThreadPool 组合下干净。
- **决策**：ThreadPool 用互斥锁有界队列（非无锁 MPMC），以简单正确优先。

## 迭代 2a 评审（T067）：可观测性

- **证据**：`unit.metrics`、`unit.metrics_wiring`、`unit.async_logger`、`unit.trace`、`it.metrics_endpoint`、`it.net_server`
- **发现**：`std::vector<std::atomic<...>>::resize` 不可用 → `unique_ptr<atomic[]>`；`MetricsEndpoint` Content-Length 断言修正；指标 22/22 接线后 `gen_metrics --strict` 引入 CI lint 门禁。
- **注意**：`write_queue_bytes/depth` Gauge 为“最后写入值”语义（写进 `docs/metrics.md`）。

## 迭代 2b 评审（T077）：插件 ABI 与扩展

- **证据**：`unit.plugin_registry`、`examples/custom_codec_plugin`（Python 客户端 NIOF 帧回显实测）、`examples/prometheus_exporter`（curl `/metrics` 实测）
- **发现与修复**（动态插件开关构建下）：
  - ASAN 主程序加载未插桩 .so → 测试插件共享库继承 `netio_options`；
  - `-Wmissing-declarations` → `extern "C"` 符号先声明后定义；
  - **生命周期缺陷**：`UnloadAll()`（dlclose）后仍有存活 Codec 实例，析构调用已卸载库函数指针崩溃 → 约束写入 `docs/plugin-guide.md`（动态插件实例须先于卸载销毁）。
- **决策**：插件 ABI 收窄为 codec vtable + exporter + log sink（无 transport 注册）。

## 迭代 2c 评审（T087）：客户端与 SDK

- **证据**：`it.net_server`（Builder/多 loop SO_REUSEPORT/最大连接/优雅关闭/指标）、`it.net_client`（重连/Request/心跳）、`it.client_server`、`unit.config/middleware/typed_codec/coroutine`
- **发现**：`Builder::Config` 成员名与 `Config` 类型冲突 → 更名 `ApplyConfig`；`NetClient::Request` 以 8 字节大端 request_id 前缀为关联约定。
- **未解决**：SDK 运行期配置热更新未映射到活跃连接；重连无 jitter。

## 迭代 2 评审（T099）：发布门禁与资源

- **证据**：5 个基准实测入库（`docs/performance/README.md`）；`bench_memory` 10k 空闲连接 ≈2,058 B/连接（≤4KiB 达标）；`soak.lifecycle` 810 次生命周期 fd 回基线；`fault.connection_storm`
- **风险**：10 万连接回环 Echo 与 P99 分布未测；分配计数断言未做；io_uring（T091）未实现。
- **决策**：v0.1.0 定位“内部开发基线”，对外发布前补齐 T049/T050/T072。

## 发布评审与复盘（T111/T112，v0.1.0）

- **发布说明**：见 `CHANGELOG.md`（v0.1.0）。
- **合规**：`constitution-compliance.md`（6 条 ✅、4 条 ⚠️ 缺口已登记）；发布检查 `release-checklist.md`（SC-05 ✅，SC-01/02/03 ⚠️，SC-04 ❌ io_uring）。
- **复盘结论**：
  1. 风险前移被验证有效：TSAN/ASAN 在早期抓到的 4 个真实缺陷（2 竞态 + 2 生命周期）均发生在测试阶段而非集成期；
  2. 基准/内存核算早于完整 SDK 落地，使 QAS-02 有量化数据；
  3. 下一阶段优先级：libFuzzer 目标与 10 万连接基准（T049/T050）→ `abi-compliance-checker`（T072）→ NetClient/NetServer 配置热更新 → io_uring 后端评估（T091）。

## 1.0.0 发布评审（T095/T106/T108，2026-12-23）

- **证据**：
  - 质量门禁：68 套件 dev（ASAN/UBSAN/`-Werror`）与 tsan 全绿；TLS 2 套件（15 用例：SNI/ALPN/mTLS/会话复用/热加载）、ZLIB 3 套件、动态插件测试；clang-format 196 文件 0 违规、clang-tidy 44 TU 0 诊断；ABI 符号基线 10 库 775 符号；依赖方向与 30/30 指标检查通过。
  - 性能：`benchmarks/baseline.json` 全量 12 个基准；`bench_soak` 100,000 连接 × 570s：RSS 164,672 KiB / fd 200,013 全程零增长、320/320 探测成功（P50 41µs / P99 458µs）。
  - 演练：`quickstart-rehearsal.md` 干净目录全流程 128s（≤30 分钟）；捕获并修复版本常数不一致（`unit.clock`）。
  - 发布文档：`api-stability.md`、`release-checklist.md`（SC-01..05 全 ✅ 含注记）、`constitution-compliance.md`（十条 ✅ + 开放项）、`CHANGELOG.md` `[1.0.0]` 定版、`Doxyfile`+`gen_api_docs.sh`+CI docs job。
- **未关闭风险/开放项**：GitHub Actions 远端实跑与 libFuzzer 实跑待远程/Clang 环境；Doxygen 本地未生成；对外许可证未声明；100k 并发回显吞吐压测与火焰图未做；T022 分层时间轮按需演进。
- **决策**：发布 1.0.0 发布候选（内部可发布；对外公开发布前处理许可证与远端 CI 实跑）；后续演进优先级：多 shot/原生异步 io_uring 探索 → libFuzzer 常态化 → Pipeline 零拷贝与跨线程批量投递 → 原生异步 io_uring / 多平台评估。

## T022 分层时间轮补充评审（2026-12-23）

- **证据**：`unit.timer_wheel`（6 用例：共享定时器契约、多层级联+溢出兜底、2h 大跳跃、跨层惰性取消、亚毫秒精度、与最小堆 800 定时器随机对拍）；`bench_timer --impl compare` 100k × 5 中位：add +123%（19.01M vs 8.51M）、pop +4.8%、total +22.5%。
- **实现要点**：事件驱动级联只处理非空窗口（避免逐 tick 扫描）；早期"从 from 逐层遍历边界"方案被对拍测试捕获级联时序缺陷后改为事件驱动；亚毫秒 deadline 由最小堆兜底保持精确到期。
- **决策**：EventLoop 默认仍用最小堆（零回归），`TimerWheel` 作为同契约替代；不单独引入 timerfd（`Poller::Wait` 超时等价）。

## 发布收尾补充评审（2026-12-23）

- **已完成**：
  - Doxygen 1.18.0 本地实跑 `tools/gen_api_docs.sh` → `docs/api/html`（687 文件，0 错误，3 条良性 `<tt>` 警告；`.gitignore` 忽略生成产物）；
  - 许可证确定为 **Apache-2.0**（`LICENSE` 官方全文 + `NOTICE`，SBOM 更新为 `Apache-2.0`，CMake 安装随 `doc/netio` 分发）；
  - 10 万并发回显吞吐：`bench_soak --mode throughput`（单驱动线程 + window=4）100k 连接 × 10s：**417,001 msg/s · 25.45 MB/s**，0 错误，RSS 213,396 KiB，fd 200,013；2k 连接同驱动 ≈380k msg/s 表明结果受客户端驱动线程约束（服务端能力下界）；
  - 门禁：format 201 文件、tidy 45 TU 0 诊断、dev/tsan 69/69、TLS 2 套件、ZLIB 3 套件、依赖 100 文件、30/30 指标、ABI 10 库 785 符号全部通过。
- **未关闭**：火焰图（WSL 无 perf 且 `perf_event_paranoid=2`、无 sudo 权限）；16 核独立多线程客户端 10 分钟 100k 吞吐压测；GitHub Actions 远端实跑与 libFuzzer（需远端仓库/Clang）。

## 火焰图与性能边界补充（2026-12-23）

- 安装 perf（linux-tools-generic 6.8.12）+ 自研 `tools/gen_flamegraph.py`（纯标准库，无外部脚本依赖）生成 3 张火焰图到 `docs/performance/flamegraphs/`；
- 热点结论：TCP/UDP 回显与 10k 并发吞吐均集中在 `HandleRead → Pipeline::Feed（解码拷贝）→ SendMessage → SendOnLoop/sendmsg`；堆分配 exclusive ≤2%，验证了 WriteQueue 块复用与 BufferMessage 内联，也支持「Pipeline 零拷贝」作为下一优化候选；
- 边界：WSL 仅用户态采样（`perf_event_paranoid=2`），样本量 111–364，覆盖 3 个代表性负载；
- 更新 release-checklist / constitution-compliance / README / CHANGELOG 对应开放项（仅剩 16 核独立客户端 10 分钟 100k 压测与远端 CI/Clang 环境项）。

## 100k 并发回显吞吐 10 分钟压测补充（2026-12-23）

- `bench_soak --mode throughput` 新增 `--driver-threads` / `--server-io-threads`：8 驱动线程（各持独立 epoll 分片）+ 服务端 4 IO 线程，14 逻辑核 WSL 同进程回环；
- 结果：100k 连接 × 570s（9.5 分钟）→ 1,253,636 msg/s · 76.52 MB/s（echoes 714,617,988），send/recv errors = 0，live=100,000，RSS 266,488 KiB（≈2.66 KiB/连接），fd 200,019；为单驱动线程（417k msg/s）的 3.0×；
- 边界：14 逻辑核（非 16 核）、客户端/服务端同进程回环、570s 接近 10 分钟；文档同步 release-checklist / constitution-compliance / README / CHANGELOG / performance README。

## libFuzzer 实跑补充评审（T049，2026-12-23）

- 环境：WSL Ubuntu 已装 Clang 18.1.3；`cmake --preset fuzz`（RelWithDebInfo + ASAN/UBSAN + `-fsanitize=fuzzer-no-link`）构建 `fuzz_http`/`fuzz_websocket`/`fuzz_rpc` 成功。
- 运行（以 `tests/fuzz/corpus/` 种子库副本为起点，各 120s，`-print_final_stats=1`）：
  - `fuzz_http`：3,025,103 execs（25.0k/s），新增 3927 单元，peak RSS 569MB，0 crash；
  - `fuzz_websocket`：7,921,843 execs（65.5k/s），新增 6346 单元，peak RSS 587MB，0 crash；
  - `fuzz_rpc`：48,775,409 execs（403k/s），新增 29 单元，peak RSS 514MB，0 crash。
- 结论：T049 完成，进度 110/112（98.2%）；剩余 T005/T102 仅需远端 GitHub 仓库实跑。nightly job 已配置常态 fuzz（`-max_total_time=60`，可按需调高）。

## TLS 恢复握手基准补充评审（2026-12-23）

- 实现：`bench_tls --mode resume`（`--resume-iters`），预热 NewSessionTicket 后测 300 次恢复握手，客户端/服务端两侧校验 `SSL_session_reused`；每轮恢复后客户端排空服务端下发的新票据并单独排除出口径（发现 TLS1.3 票据滚动更新语义：不处理新票据时第二次恢复会退回全新握手，已由新单测 `SessionReuseRepeatedConnections` 固化）；全新握手上下文显式禁用会话复用。
- 结果（Release）：全新握手 981/s（1.02ms）、恢复握手 2,435/s（0.41ms，2.5×）、回显 232,520 msg/s；`bench_compare.py` 纳入 `handshakes_per_sec`/`resumed_handshakes_per_sec`；基线更新 `bench_tls`（含 resume 字段）。
- 门禁：format 201 文件、TLS 单元 13 用例 + 集成 3 用例通过。

## Pipeline 编码路径优化评估（2026-12-23）

- 依据火焰图（`Pipeline::Feed`/`SendMessage`/`SendOnLoop` 热点）评估编码路径：`Pipeline::Encode` 改为按 `Encoder` 契约直接写入调用方 `out`（移除临时 `std::string` + 拷贝，每帧少一次堆分配），所有内置编码器均先校验后追加；
- 度量：`bench_echo` 16 连接×64B×2s，同机交错 A/B 5 对：old 中位 380,281 vs new 379,564 msg/s，median ratio 0.974（范围 0.929–1.118，±8% 噪声内）→ 不计为吞吐提升；
- LengthField 解码「pending_ 为空时直读 input」快路径：实现并通过 69/69 测试，但同样无可测收益且增加分支复杂度，按度量驱动原则回退（仅保留 Encode 简化）；
- 完整零拷贝（引用计数共享缓冲/池化消息对象）需要跨层数据结构调整，继续保持为后续候选。

## GitHub Actions 远端 CI 实跑评审（T005，2026-12-23）

- 仓库初始化并推送到 https://github.com/colabory/netio（commit c7719bc → 74f2bf9 → c07b363）。
- 首轮 run 51329534691：lint/docs/tsan 通过；失败原因均为 GitHub 环境差异并已修复：
  1. Clang `-Werror`（`timer_contract.h` 未使用变量、`async_reply_test.cc` char 位运算符号转换）；
  2. 动态插件：仅构建 `netio_dynamic_plugin_test` 目标时未产出插件 `.so` → 加 `add_dependencies`；
  3. `unit.hot_path_alloc`：CI 用 GTest 1.14（nothrow 分配）暴露全局 operator new/delete 只覆盖普通重载导致的 ASAN alloc-dealloc-mismatch → 覆盖完整分配族（普通/数组/nothrow/aligned + 对应 delete）；本地用 Ubuntu googletest 1.14 复现并验证；
  4. ABI：不同工具链 lambda 闭包/typeinfo-name 弱符号漂移 → `abi_check.py` 过滤 `{lambda` 与 `typeinfo name`（基线 785→696），工作流固定 `ubuntu-24.04`、`actions/checkout@v5`；
  5. bench 比较在共享 runner 噪声下失败 → 改为 advisory 警告；CI 安装系统 `googletest` 避免 FetchContent；ctest 失败输出 `::error::` 注解便于公开检索。
- 二轮 run 51335428838（c07b363）：**7/7 jobs 全绿**（lint / build-test g++ / build-test clang++ / optional-builds / tsan / docs / bench+ABI）。
- 进度 111/112（99.1%）；T102 nightly 已配置每目标 10 分钟 fuzz + 语料 artifact，待首次 cron（03:17 UTC）或手动触发确认。

## TLS 证书热加载基准补充（2026-12-23）

- `bench_tls` 新增 `--mode reload`（200–300 次新连接握手期间每 25 次调用 `TlsContext::ReloadCertificates`，同时维护一条全程存活的长连接并做加密回显验证）；
- 结果（Release，WSL）：新连接握手 300/300 成功，12/12 次重载后存量长连接回显成功；重载期间握手速率 303–359/s vs 同机普通全新握手 392–447/s（同量级，周期重载+回显开销 ≈-20%）；
- 边界：仅重载同一有效证书文件（未压测失败回滚路径的热路径）；WSL 运行噪声较大，数值按区间记录；更新性能文档 T230/README/CHANGELOG。

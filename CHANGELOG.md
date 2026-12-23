# Changelog

## 发布收尾（2026-12-23，1.0.0 候选）

- **TLS 证书热加载基准**：`bench_tls` 新增 `--mode reload`（`--reload-iters` / `--reload-every`，`--mode all` 默认包含）——保持一条长连接，周期调用 `TlsContext::ReloadCertificates` 同时测量新连接握手并验证存量连接加密回显不中断；实测 300/300 新连接握手成功、12/12 重载后存量回显成功，热加载期间握手速率与普通全新握手同量级（≈-20%，WSL 噪声）；JSON 新增 `reload_ok/reloads/reload_echoes_ok/reload_avg_ms/reload_handshakes_per_sec`；性能文档与 T230 记录同步
- **GitHub 远端 CI 首次实跑与修复（T005）**：仓库推送至 https://github.com/colabory/netio 并触发 `ci` 工作流——首轮 lint/docs/tsan 通过，其余失败项修复：Clang `-Werror` 下 `timer_contract.h` 未使用变量与 `async_reply_test.cc` 符号转换告警；`netio_dynamic_plugin_test` 补 `add_dependencies`（仅构建测试目标时同时产出插件 .so）；工作流固定 `ubuntu-24.04` 与 `actions/checkout@v5`；`abi_check.py` 过滤 `{lambda` 闭包与 `typeinfo name` 编译器相关符号（基线 785→696）避免跨工具链误报；build-test 增加 ctest 失败注解（`::error::`）便于诊断
- **CI 全绿（T005 完成）**：run [51335428838](https://github.com/colabory/netio/actions/runs/51335428838)（commit c07b363）与 run [51336352043](https://github.com/colabory/netio/actions/runs/51336352043)（commit 38a28be）均 7/7 jobs 通过（lint、build-test g++/clang++、optional-builds TLS+ZLIB+动态插件、tsan、docs、bench 含 ABI）；`nightly.yml` 按 T102 更新为每目标 10 分钟 fuzz + 语料 artifact 归档
- **CI 第二轮修复**：`unit.hot_path_alloc` 补全全局 `operator new/delete` 家族（nothrow / aligned / 数组重载），修复 GoogleTest 1.14（Ubuntu 包）下 `alloc-dealloc-mismatch`；工作流测试依赖改装系统 `googletest`（避免 FetchContent 克隆）；`bench` 的基线比较改为 advisory 警告（共享 runner 噪声）
- **Pipeline 编码路径简化**：`Pipeline::Encode` 按 `Encoder`「失败不修改 out」契约直接编码到调用方缓冲区（移除临时 `std::string` 与一次拷贝，每帧少一次堆分配）；`bench_echo` 交错 A/B 5 对中位 -2.6%（噪声内），不宣称吞吐提升；LengthField 解码快路径实验无收益已回退；完整 Pipeline 零拷贝列为后续候选
- **TLS 会话恢复握手基准**：`bench_tls` 新增 `--mode resume`（预热缓存票据 → 测量恢复握手，双侧校验 `SSL_session_reused`，每次恢复后客户端排空新票据且不计入手握耗时；`--mode all` 默认包含）；全新握手上下文显式禁用会话复用。Release 实测：全新握手 **981/s（1.02ms）**、恢复握手 **2,435/s（0.41ms，2.5×）**、回显 232,520 msg/s；`unit.tls_transport` 新增 `SessionReuseRepeatedConnections`（连续 3 次恢复，13 用例）；基线 `benchmarks/baseline.json::bench_tls` 更新（含 `resumed_handshakes_per_sec`），`bench_compare.py` 纳入握手速率指标
- **libFuzzer 实跑（T049）**：本地 Clang 18.1.3 + `cmake --preset fuzz` 构建成功；3 个目标以种子库为起点各跑 120s（ASAN/UBSAN 插桩）：`fuzz_http` 3,025,103 execs / 新增 3927 单元 / peak RSS 569MB、`fuzz_websocket` 7,921,843 execs / 新增 6346 单元 / 587MB、`fuzz_rpc` 48,775,409 execs / 新增 29 单元 / 514MB，**0 crash / 0 timeout / 0 OOM**；进度 110/112（98.2%），tasks T049 勾选
- **许可证**：确定为 **Apache-2.0**——新增 `LICENSE`（官方全文）与 `NOTICE`；CMake 安装将 `LICENSE`/`NOTICE` 安装到 `${CMAKE_INSTALL_DATADIR}/doc/netio`；`tools/gen_sbom.py` 输出 `Apache-2.0` 并重新生成 `docs/release/sbom.json`；README 增加「许可证」小节，dependency-policy/release-checklist/constitution-compliance 同步
- **Doxygen API 文档本地生成**：安装 doxygen 1.18.0 后实跑 `tools/gen_api_docs.sh` → `docs/api/html`（687 文件 / 8.7 MB，已加入 `.gitignore`）；Doxyfile 清理过时选项 `CLASS_DIAGRAMS`、`INPUT` 纳入 `api-stability.md` 与 SDD 索引/任务文档以消除 3 条无法解析引用警告（剩余 3 条 Doxygen 1.18 中文 markdown 的良性 `<tt>` 警告，0 错误）
- **发布清单/合规文档**：开放项 Doxygen 本地生成标记完成
- **CPU 火焰图**：新增自研 `tools/gen_flamegraph.py`（纯标准库：`perf record --call-graph dwarf` → `perf script` 解析 → 折叠栈 → 简化 SVG + inclusive/exclusive 热点表）；安装 perf（linux-tools-generic 6.8.12，WSL 下自动回退 `/usr/lib/linux-tools-*/perf`）生成 3 张图：`docs/performance/flamegraphs/{echo_16conn,udp_echo,soak_throughput_10k}.svg`——TCP 回显热点 `HandleRead` 54.9% / `Pipeline::Feed` 40.4% / `SendMessage` 23.1%，UDP 热点 `HandleRead` 44.1% / `SendTo` 27.9%，10k 吞吐 `HandleRead` 61.0% / `Pipeline::Feed` 52.3%；堆分配 <2%，与零分配断言互证
- **100k 并发回显吞吐 10 分钟压测**：`bench_soak` 新增 `--driver-threads T`（多驱动线程 epoll 分片）与 `--server-io-threads M`；配置 8 驱动 + 4 IO 线程（14 逻辑核 WSL）：100k 连接 × 570s → **1,253,636 msg/s · 76.52 MB/s**（echoes 714,617,988），0 错误、0 掉线，RSS 266,488 KiB（≈2.66 KiB/连接），fd 200,019；基线 `benchmarks/baseline.json::bench_soak_throughput_100k_10min`
- **10 万并发回显吞吐压测**：`bench_soak --mode throughput`（单驱动线程 epoll + 每连接 window=4 流水线；`--window` 可调）——100k 活跃连接 10s：**417,001 msg/s · 25.45 MB/s**，0 发送/接收错误，RSS 213,396 KiB（≈2.13 KiB/连接，含客户端+服务端），fd 200,013；基线 `benchmarks/baseline.json::bench_soak_throughput_100k`；文档记录边界：吞吐受客户端单驱动线程约束（2k 连接同驱动 ≈380k msg/s，为服务端能力下界）；火焰图因 WSL 无 perf/sudo 未做

## 分层时间轮（T022，2026-12-23，1.0.0 候选补充）

### 新增

- **`TimerWheel`**（`core/timer_wheel.h/.cc`）：5 层 × 64 槽分层时间轮（槽宽 1/64/4096/262144/16777216 ms，覆盖约 12.4 天）+ 最小堆兜底（近端/同毫秒/超 12.4 天/亚毫秒精确到期）+ 惰性取消 O(1) + 事件驱动非空窗口级联；与 `TimerScheduler` 完全一致的公开接口与调度语义（周期防突发、按 deadline 升序弹出）
- **共享定时器契约**：`tests/contract/timer_contract.h`（`unit.timer` 与新增 `unit.timer_wheel` 共用）；`unit.timer_wheel` 另含多层级联+溢出兜底、2 小时大跳跃顺序触发、跨层取消、亚毫秒精度、与最小堆 800 定时器随机对拍
- **基准**：`bench_timer --impl heap|wheel|compare`；100k 定时器 5 次中位：add **8.51M → 19.01M/s（+123%）**、pop 3.06M → 3.21M/s（+4.8%）、total **2.24M → 2.74M/s（+22.5%）**；写入 `benchmarks/baseline.json::bench_timer_wheel` 与 `docs/performance/README.md`
- **ABI**：`netio_core` 新增 `TimerWheel` 公开符号 10 个；`docs/release/abi_baseline.json` 重新生成（10 库 785 个 `netio::` 符号），`abi_check.py --check` 通过
- **文档**：`tasks.md` T022 勾选并记录；`research.md` ADR-0004 实测更新；`docs/api-guide.md`、README、release-checklist/constitution-compliance/quickstart 套件数 69、iteration-reviews 追加

### 边界

- EventLoop 默认仍使用最小堆 `TimerScheduler`（保持行为零回归）；`TimerWheel` 为同契约替代实现（可直接替换）
- 未单独引入 timerfd：EventLoop 以 `Poller::Wait(timeout_ms)`（由 `EarliestDeadline()` 计算）实现下一次到期唤醒，语义等价且兼容 FakeClock/MockPoller 测试；`TimerWheel::EarliestDeadline()` 对轮内定时器返回保守下界（≤实际最早 deadline，最多额外唤醒一次完成级联）
- 亚毫秒 deadline 在轮内按毫秒刻度分桶、经最小堆兜底保持精确到期（不提前触发）

---

## [1.0.0] - 2026-12-23（发布候选）

NetIO 1.0.0 发布候选：多 Reactor C++17 网络框架底座，覆盖 TCP/UDP/TLS/HTTP/1.1/WebSocket/RPC 六类协议、
统一 Handler 层、可观测性/背压/插件/工程化门禁；核心零第三方依赖（TLS 需可选 OpenSSL 3，WebSocket
permessage-deflate 需可选 zlib），Linux/WSL2 验证。

### 特性总览

- **核心**：`EventLoop`（epoll，可选 `IoUringPoller` 就绪复用后端，默认关闭）+ `EventLoopGroup` + `Channel` +
  最小堆 `TimerScheduler`；`Connection`（状态机、`WriteQueue` 块复用/背压策略、跨线程 Send、优雅关闭、读执行器）；
  `BufferPool`/`ObjectPool`/内联 `Buffer`（≤256B 零堆分配，热路径零分配断言 `unit.hot_path_alloc`）
- **协议族与统一 Handler**：`RequestContext` + `AppHandler` 贯通 TCP/TLS/HTTP/WebSocket/RPC/UDP；
  UDP（`recvmmsg`/`sendmmsg`、`BufferMessage` 载荷）、TLS（SNI/ALPN/mTLS、证书热加载、会话复用）、
  HTTP/1.1（服务端 codec + `HttpRouter` + chunked 流式 + HEAD + 应用级 `HttpClient` 重试/重定向）、
  WebSocket（RFC6455 自实现，子协议、permessage-deflate 可选、双向 close 握手）、
  RPC（`netio_rpc`：上限/过载/错误码透传/指标/执行器/异步/拦截器/强类型/连接池/流式 `RegisterStream`+`CallStream`）
- **SDK 与运行时**：`NetServer`（Builder、信号优雅关闭、多 loop SO_REUSEPORT、传输/编解码工厂、`MessageTimeout`）、
  `NetClient`（重连、`Request`/`RequestStream`）、`UdpServer(Group)`、`HttpRouter`、`HttpClient`、
  `ThreadPool`/`Strand`/中间件（限流/指标/日志）、C++20 协程适配层（可选）
- **可观测性与插件**：`MetricsRegistry`（30 项指标全部接线 + `/metrics`/`/health`）、`AsyncLogger`、`TraceContext`；
  C ABI 插件（`manifest_v1`/`host_api_v1`/`netio_codec_v1`，静态加载 + 可选动态 `dlopen`）
- **工程化**：clang-format/clang-tidy 门禁（0 违规/0 诊断）、本地 CI 等价脚本 `tools/ci_local.sh`、ABI 符号基线检查
  （10 库 775 个 `netio::` 符号）、libFuzzer 目标与种子库、`ci.yml`/`nightly.yml`、CMake package 导出
- **基准（WSL2 Release，详见 `docs/performance/README.md` 与 `benchmarks/baseline.json`）**：
  `bench_echo` 16 连接×64B ≈351k msg/s、P50 10.5µs / P99 64.3µs（单连接顺序 RTT）、
  10k/100k 空闲连接 ≈1.6KiB/连接、`bench_backpressure` 四策略对比、
  协议编解码（LengthField/HTTP/WS/RPC + deflate）、UDP（≈640k/1.01M datagrams/s）、
  TLS（握手 ≈1,010/s、回显 ≈249k msg/s）、epoll vs io_uring（pingpong +137% / 单 loop 回显 -39%）、
  `bench_soak` 10 万连接长时浸泡（见 `docs/performance/README.md` 的 soak 小节）
- **发布文档**：`docs/release/api-stability.md`（API/ABI 稳定性声明与 SemVer 策略）、
  `docs/release/release-checklist.md`（SC-01..SC-05）、`docs/Doxygen`（Doxyfile + `tools/gen_api_docs.sh` + CI docs job）、
  `docs/protocols.md`、`docs/api-guide.md`、`docs/performance/README.md`、`specs/001-netio-core/quickstart.md`

### 1.0 明确边界（非缺陷）

- 平台：Linux/WSL2；Windows/macOS 为 v1 非目标；`IoUringPoller` 仅就绪通知（无原生异步读写/多 shot poll），默认关闭
- 协议：HTTP 不支持压缩/HTTP2（`HttpClient` 仅 `http://`、无连接池）；WebSocket deflate 需 `-DNETIO_WITH_ZLIB=ON`；
  RPC 无 IDL/代码生成/压缩，异步/流式 handler 不经过拦截器；UDP 无重传/拥塞控制与 multicast 专用 API
- TLS：会话缓存为进程内按 `TlsContext` 实例；HTTPS/HTTP 客户端未内置（可经传输工厂叠加）
- 工程环境：GitHub Actions 未在远端仓库实跑（本地 WSL 验证为准）；libFuzzer 需 Clang 环境（目标与种子库已备）；
  Doxygen 本地生成需安装 doxygen（CI docs job 已配置）；分层时间轮（T022）按需演进；许可证尚未声明（对外公开发布前由维护者确定）
- 大规模：100k 并发空闲连接建立与长时保持已实测；100k 并发回显吞吐压测未做

---

## 协议边界补齐（Batch 4：T228–T231，2026-12-23）

### 新增

- **RPC 流式（T228）**：响应 `status=2` 为非终止流分块（流以 `status=0` 空体或 `status=1` 错误结束）；服务端 `RpcRouter::RegisterStream(method, StreamHandler)` + `RpcStreamWriter{Send/Finish/Fail/valid}`（线程安全、任意线程可写；handler 丢弃 writer 时析构自动以 `kInvalidState` 结束避免客户端悬挂；并发槽/指标在终态释放与记录）；客户端 `RpcClient::CallStream(method, body, on_chunk, on_done, timeout)`（兼容普通单响应方法；on_done 恰好一次：Ok / 远端 ErrorCode / 超时 / 断开）；底层 `Session::RequestStream`/`HandleResponseOrChunk` 与 `NetClient::RequestStream(msg, is_final, cb, timeout)` 支持同一 request_id 多响应。同步 `RpcRouter::Handle` 对流式方法返回 `kUnsupported`。测试：`unit.session` 2 用例、`unit.rpc_router` 1 用例、`it.rpc_stream`（分块顺序/远端错误流/自动终态/未知方法/普通方法兼容/并发两流/总超时）
- **应用级 HTTP 客户端重试/重定向（T229）**：`sdk/http_client.h/.cc` `HttpClient`（同步 `Execute/Get/Post` → `HttpClientResult{response, final_url, redirects, retries, total_retries}`）：`HttpUrl`/`ParseHttpUrl`/`ResolveHttpUrl`（绝对 / 协议相对 / 绝对路径 / `?query` / 相对路径含 `.`/`..` 归一化）；传输级失败重试（默认仅幂等方法，`retry_non_idempotent` 开关，`n × retry_backoff` 退避）；301/302/303/307/308 跟随（303 与 301/302-POST 改 GET 清 body，307/308 保持；`max_redirects` 上限）。测试：`unit.http_url`、`it.http_client_app`（12 场景）
- **TLS 证书热加载与会话复用（T230）**：`TlsContext::ReloadCertificates(cert, key)`（新 `SSL_CTX` 构建校验后原子切换；旧上下文保留至析构，既有连接不受影响；失败保持旧配置）；`TlsContext::Options::enable_session_reuse`（默认 true）：服务端会话缓存 + 票据（TLS1.3 关闭时显式 `set_num_tickets(0)`）、客户端按 `server_name` 缓存并 `SSL_set_session` 恢复（TLS1.2 握手完成获取；TLS1.3 由 new-session 回调在票据到达时缓存）；`TlsTransport::session_reused()`、`TlsContext::cached_session_count()`；`TlsTransport::Close()` 握手完成后尽力 `SSL_shutdown`（保证 TLS1.3 票据可复用）；修正 `ApplyToSsl` 在 `SSL_set_connect_state` 之后调用（否则会话被清理）。测试：`unit.tls_transport` 新增 3 用例（跨连接会话复用、双方关闭开关、热加载热切换 + 旧连接继续 + 非法加载回退）
- **SDK 工厂级 mTLS/ALPN 与示例（T231）**：`it.net_server_tls` 新增 mTLS（有效/不受信客户端证书）与 ALPN（服务端偏好 `netio-v1`）经 `TransportFactory` 的集成用例（3/3）；新增 `examples/tls_echo/`（`netio_tls_echo_server` / `netio_tls_echo_client`，`--mtls --ca`、`--alpn`、`--ca --server-name`、`--insecure`、`--cert --key`、`--disable-session-reuse`），冒烟：普通 TLS+ALPN 回显、mTLS 回显、无证书客户端被拒（rc=2）
- **文档**：`docs/protocols.md`（矩阵更新 + 2.1c/2.5 增补/2.6b/测试表）、`docs/api-guide.md`、`README.md`（示例表/测试数 68/边界）、`docs/performance/README.md`、`specs/001-netio-core/tasks.md`（附录 T228–T231）

### 边界

- 流式 RPC：拦截器不适用；`on_done` 错误的 detail 不携带动态文本；跨线程 writer 须在 `GracefulShutdown` 前排空
- `HttpClient`：仅 `http://`（https 返回 `kUnsupported`）、无连接池/keep-alive 复用、同步阻塞 API；重试仅针对传输级失败（不重试 5xx）
- TLS 会话缓存为进程内、按 `TlsContext` 实例与 `server_name` 维度；无跨进程外部会话存储；未纳入 `bench_tls` 基准
- `examples/tls_echo` 需 `-DNETIO_WITH_TLS=ON` 且开启 examples 构建

---

## T091 io_uring 可选后端与 ADR-0002 决策（Batch 3，2026-12-23）

### 新增/变更

- **`IoUringPoller`**（`core/io_uring_poller.h/.cc`，Linux）：基于原生 `io_uring_setup`/`io_uring_enter` 系统调用的就绪复用 `Poller` 后端（无 liburing 依赖）：`POLL_ADD`/`ASYNC_CANCEL` 管 fd 就绪（每次事件后在下一次 `Wait` 时重装，level-triggered 语义对齐 epoll）、eventfd 唤醒、timerfd 超时；`IsSupported()` 探测可用性，失败时 `initialized()==false` 且方法返回 `kSystemError(init_errno)`；通过 `EventLoop(std::make_unique<IoUringPoller>(), ...)` 注入即可整栈使用。默认仍为 `EpollPoller`（io_uring 默认关闭）
- **测试**：`unit.io_uring_poller`（6 用例）——复用 `tests/contract/poller_contract.h` 契约测试矩阵（与 epoll 同一契约，QAS-09）+ 超时返回 0 事件 + 跨线程 `Wakeup` 解除 `Wait(-1)` + EventLoop 注入集成（Channel 读 / Timer / Post）；不支持 io_uring 的内核环境自动 `GTEST_SKIP`
- **基准**：`bench_io_uring`（epoll vs io_uring：空 loop pingpong + 单 loop TCP 回显）→ 实测 pingpong **4.28M → 10.15M iter/s（+137%）**、单 loop TCP 回显 **1.75M → 1.06M msgs/s（-39%）**；结论：默认保持 epoll（ADR-0002 已更新于 `specs/001-netio-core/research.md`）
- **文档**：`specs/001-netio-core/tasks.md` T091 勾选并记录证据；`docs/release/release-checklist.md` **SC-04 ✅**（SC-02 证据同步）；`docs/performance/README.md`、`docs/api-guide.md`、`README.md` 更新

### 边界

- 仅就绪通知（readiness）：不含 io_uring 原生异步读写（SQE Read/Write/Send/Recv）与多 shot poll；单 loop 回显因每批事件重装 SQE 慢于 epoll（后续优化候选）
- 未接入 `NetServer`/`NetClient`/`EventLoopGroup` 的后端选择配置（当前通过注入 `EventLoop` 使用）；非 Linux 平台返回 `kUnsupported`
- `bench_io_uring` 为单线程镜像回环微基准，WSL 调度下 pingpong 增益波动较大（+50%～+640%），回显结论稳定（-34%～-46%）

---

## 性能补齐（Batch 2：T094 / T050 剩余 / WriteQueue 块复用 / BufferPool 接入 UDP 载荷，2026-12-22）

### 新增/变更

- **WriteQueue 块复用（分配优化）**：内部存储由 `std::deque<std::string>` 改为 `vector<std::string> + head_` 索引并附带**有界回收缓存**（单块 ≤16KiB、每队列 ≤64KiB / 64 块，`Clear()` 释放）；稳态 push→consume 循环零堆分配；空队列不再预分配 deque 块，空闲连接内存由 ≈2,058 B/连接降至 **≈1,625 B/连接**；新增 `unit.hot_path_alloc`（全局 `operator new` 计数断言 6 项热路径零分配）
- **BufferPool 接入 UDP 载荷**：新增 `BufferMessage`（`protocol/codec.h`，载荷由 `Buffer` 承载：≤256B 内联零堆分配，更大经 `BufferPool` 分尺寸等级）；`UdpServer`/`UdpServerGroup` 每个数据报投递 `BufferMessage`；`RequestContext::Reply` 同时接受 `ByteMessage` 与 `BufferMessage`；新增 `unit.buffer_message`；UDP 集成测试同步更新
- **T094 背压策略基准** `bench_backpressure`：WriteQueue 四策略（Reject/DropOldest/Throttle/CloseSlow）带宽/丢弃/峰值对比 + Connection 级慢读者行为（reject 第 899 帧被拒、drop_oldest 峰值稳定 1MiB、throttle 写侧无上限需应用限速、close_slow 触达 hwm 后约 50ms 以 `kSlowClient` 关闭）；支持水位/超时参数扫描
- **T050 剩余补齐**：`bench_echo --latency 1`（单连接顺序 RTT 分位：P50 10.5µs / P99 64.3µs / P999 259µs）；`bench_memory --spread-sources 1` 支持多回环源 IP（127.x.y.z）+ 建连节流，实测 **100,000 并发空闲连接**（1,641 B/连接，绕过单源临时端口上限）；`unit.hot_path_alloc` 热路径分配计数断言
- **新协议基准**：`bench_protocol_codec`（LengthField / HTTP 服务端+客户端 / WebSocket 编解码 / RPC / 可选 zlib permessage-deflate；解码为稳态连续解码并带正确性校验）；`bench_udp`（统一 Handler 回显 + `SendBatch`）；`bench_tls`（`-DNETIO_WITH_TLS=ON`：握手速率 1,010/s、回显吞吐 249k msg/s）
- **基线更新**：`benchmarks/baseline.json` 刷新全部实测值并新增背压/协议编解码/UDP/TLS/P99/100k 内存条目；`docs/performance/README.md` 重写；`specs/001-netio-core/tasks.md`（T050/T088/T094/T095/T107 证据更新）

### 边界

- 插件消息对象本身（`std::unique_ptr<Message>`）仍为一次堆分配；`Pipeline` 解码拷贝、跨线程 `Send` 拷贝未优化
- 100k 为并发**空闲**连接建立与内存实测；10 万并发回显流量与 10 分钟 soak 曲线未做（T095）；P99 口径为单连接顺序 RTT
- permessage-deflate 无上下文接管：每消息独立 zlib 初始化，1KiB 消息编码约 42–46µs（建议仅对 ≥1KiB 可压缩消息启用）
- TLS 基准无会话复用配置（Batch 4 计划）；io_uring（T091）未实现
- `bench_memory` 100k 在 WSL 突发建连下偶发因监听 backlog（1024）SYN 溢出使 accepted < requested（内置 64 条/ms 节流；基线记录的是完整 100,000 接受的一次运行）

---

## 工程化与 CI 门禁（T003/T005/T049/T072/T102 配套，2026-12-22）

### 新增/变更

- **clang-format 门禁**：全仓库 179 个 C++ 源文件经 clang-format 18.1.8（`.clang-format`）归一（121 个文件格式化）；新增 `tools/format_check.sh`
- **clang-tidy 门禁**：修正 `.clang-tidy` 非法配置值（`camelCase`/`snake_case` → `aNy_CasE`/`lower_case`），逐项关闭与项目风格/C ABI 冲突的风格类检查（理由写入 `docs/coding-style.md §8`）；修复真实告警（tls `is_server_` 未使用、session 未使用 lambda 捕获、`<signal.h>`→`<csignal>`、`pthread_kill` NOLINT 说明、`HttpRouter` 对 const Result 的无效 move、`rpc_router` 多余上下文拷贝、`config` 字符串拼接、chunked 十六进制解析位宽转换、`http/websocket` Options 位宽默认值、冗余 inline/成员初始化等）；新增 `tools/tidy_check.sh`（`src/` 42 TU，`--warnings-as-errors=*` 0 诊断）
- **本地 CI 等价门禁**：`tools/ci_local.sh [--quick]`（lint → dev+tidy+ctest → tsan → TLS/ZLIB/DYN 可选构建）；本地 `--quick` 实跑通过
- **ABI 符号检查**：`tools/abi_check.py`（`nm` 提取 Release 静态库全局符号对照基线 `docs/release/abi_baseline.json`，10 库 1145 个全局符号；2026-12-22 收敛为仅统计 `netio::` 命名空间符号、10 库 775 符号（过滤 STL 模板实例弱符号）；符号消失=失败，新增=提示）——作为 abi-compliance-checker 的本地可执行替代；接入 `ci.yml` bench job
- **libFuzzer 目标**：`tests/fuzz/{fuzz_http,fuzz_websocket,fuzz_rpc}.cc` + `tests/fuzz/CMakeLists.txt` + 种子库 `tests/fuzz/corpus/{http,websocket,rpc}`；fuzz 预设非 Clang 报明确错误；g++ 语法检查通过；nightly 增加 libfuzzer job（待 Clang/CI 实跑）
- **CI/nightly 工作流更新**：`ci.yml` 新增 clang 工具 pip 安装 + format/tidy 脚本、optional-builds（TLS/ZLIB/动态插件）、bench ABI 检查；`nightly.yml` 新增 protocol fuzz smoke 重复与 libfuzzer job

### 边界

- T005/T102 的 GitHub Actions 实跑与 T049 的 libFuzzer 构建/运行依赖远程仓库或本地 Clang 环境（本机无 Clang，conda-forge 不可达），已列明未实跑项

---

## 协议族 P2 收尾（T222–T226，v0.1.0 基线之上）

### 新增

- **WebSocket permessage-deflate**（T222，可选 zlib：`-DNETIO_WITH_ZLIB=ON`，核心默认零依赖）：双向 `Options::enable_permessage_deflate` 协商（无上下文接管）；数据帧 RSV1 压缩（≥24B 且变小时压缩）/解压（含分片消息整体解压）；控制帧不压缩；未提议/未编译时拒绝扩展回显
- **WebSocket 完整双向 close 握手**（T223）：`Codec::WaitsForPeerClose()`；服务端 `GracefulShutdown` 发出 Close 1001 后等待对端 Close/EOF（解码器静默消费对端 Close），`Builder::CloseHandshakeTimeout(ms)`（默认 500ms，0=不等待）超时强制关闭
- **HTTP HEAD 语义**（T224）：服务端/客户端 codec 通过请求方法 FIFO 判定（服务端保留 Content-Length 省略响应体、流式无体；客户端 HEAD 响应按无体处理不错位）；`HttpRouter` 未注册 HEAD 时回退 GET 处理器
- **RPC 连接池**（T225）：`RpcClientPool`（N 连接轮询分发、跳过未连接、`connect_wait`、`Start/Stop`、支持 TLS/codec 工厂）
- **UDP 批量发送**（T226）：`UdpEndpoint::SendBatch`（Linux `sendmmsg`，64 条/批分块，部分发送返回实际条数）
- **测试**：62 套件（dev/tsan 全绿）；扩充 WebSocket（deflate 协商/往返/未启用/拒绝未提议扩展/关闭握手消费/超时路径）、HTTP codec/client（HEAD）、RPC（连接池）、UDP（SendBatch）用例；`-DNETIO_WITH_ZLIB=ON` 独立构建下 WebSocket 3 套件通过

### 边界

- permessage-deflate 需开启 `NETIO_WITH_ZLIB`；HTTP 不支持压缩/HTTP2、客户端无应用级重试/重定向；RPC 无 IDL/代码生成/流式/压缩，连接池无请求级重试/幂等；UDP BufferPool 未接入载荷

---

## 协议族 P2（T216–T221，v0.1.0 基线之上）

### 新增

- **HTTP 客户端**（T216）：`protocol/http_codec.h` `HttpClientCodec`（协议名 `http_client`）——请求编码（自动 Host/Content-Length/Connection）；响应解码（Content-Length/chunked/204/304、忽略 1xx 中间响应、管线化）；`NetClient::SendMessage(MessagePtr)` 通用消息发送
- **WebSocket 客户端与子协议协商**（T217）：`WebSocketClientCodec`（协议名 `websocket_client`）——`WsClientHandshakeRequest`、随机 key、101/Accept 校验、子协议严格校验、客户端掩码帧、服务端帧禁掩码、错误 → 掩码 Close 帧、`selected_subprotocol()`；服务端 `Options::subprotocol` 协商并在 101 回显；`NetClient::Options::codec_factory`
- **UDP 批量接收**（T218）：`UdpEndpoint::Options{batch_size=8, datagram_slot_size=65535}`，Linux `recvmmsg` 批量读 + 预分配 arena/mmsghdr，`MSG_TRUNC` 截断检测并计入 dropped
- **TLS SNI/ALPN/mTLS**（T219）：`TlsContext::Options{server_name, alpn_protocols, require_client_cert}`；`TlsTransport::selected_alpn()`；测试夹具 `tests/support/tls/sni_cert.pem`（SAN=netio.test）
- **协议畸形流 fuzz 冒烟**（T220）：`unit.protocol_fuzz_smoke`（HTTP/WS 客户端与服务端 codec + RPC 编解码/路由，确定性 xorshift 变异/随机流，缓冲上界与状态不变量断言）
- **RPC 强类型适配**（T221）：`MakeRpcHandler<Req, Resp>(decode, handler, encode)`
- **测试**：共 62 套件（dev/tsan 全绿）；新增 `it.http_client`、`it.websocket_client`、`unit.protocol_fuzz_smoke`，扩充 HTTP/WS codec/UDP/TLS/RPC 用例

### 边界

- 不支持 permessage-deflate（WebSocket）与 HTTP 压缩（保持零外部依赖）；HTTP 客户端不处理 HEAD 响应体判定、无重试/重定向；UDP 发送侧仍单包 `sendto`、BufferPool 未接入 UDP 载荷；RPC 无 IDL/代码生成/流式/压缩/连接池

---

## 协议族 P1（T210–T215，v0.1.0 基线之上）

### 新增

- **HTTP 路由与流式**：`sdk/http_router.h`（`HttpRouter`：`:name`/`*` 模式、405+Allow、`SetNotFound`、处理器含 `RequestContext`、`HttpAlreadyReplied()` 标记、HTTP 指标）；`HttpStreamWriter` + `HttpStreamStart/Chunk/End`（chunked 流式响应编码）；`HttpRequest::path()/query()`、`ParseQueryString`、`UrlDecode`；`http`/`websocket` 注册为 `ProtocolRegistry` 内置协议
- **协议级指标**：`netio_http_requests_total{method,status}`、`netio_http_request_duration_seconds`（`MakeHttpHandler`/`HttpRouter`）、`netio_ws_messages_total{type}`（`MakeWebSocketHandler`）——共 30 项全部接线
- **异步回复与连接上下文**：`RequestContext::ReplyAsync`（跨线程延迟回复）；`ConnectionHandle`（`Post/Send/Close` 安全句柄，服务端推送）；`Connection::SetUserContext<T>/GetUserContext<T>`；`NetServer::Builder::OnConnect`
- **RPC 执行器与扩展**：`RpcRouterOptions::executor`（同步 handler 在 `ThreadPool` 执行并自动回 loop 回复）、`max_inflight_per_method`、`RegisterAsync`（异步处理器）、`AddInterceptor`（拦截器链，可短路/改写）；`NetClient` 对超时后晚到响应静默丢弃（有界 4096 id）
- **示例**：`examples/http_server`（路由+流式+指标）、`examples/rpc_server`（执行器+拦截器+指标）
- **修复（信号触发关闭竞态）**：`NetServer::Impl::Shutdown` 原先在关闭耗时指标统计之前就置位 `shutdown_done` 并唤醒 `Wait()`，信号线程由 `SIGTERM` 触发关闭时主线程可能先析构 `NetServer`（ASAN 复现 SEGV）；现改为在锁内最后置位并唤醒、信号线程可 `join`/自 `detach` 回收。新增 `NetServer::BlockSignalMaskInCurrentThread()`：在 `Start()` 前创建自有线程（如 `ThreadPool`）的程序须先调用，否则这些线程未继承信号阻塞掩码会被默认 `SIGTERM` 终止。回归测试 `NetServerTest.SignalTriggeredShutdownWakesWaitAndDestroysSafely`（dev/tsan 均通过）
- **测试**：共 59 套件（dev/tsan 全绿）；新增 `it.http_router`、`it.async_reply`，扩充 HTTP/RPC/协议注册表/NetServer 信号用例

### 边界

- 异步 RPC handler 不经过拦截器；无 IDL/protobuf；使用 `ReplyAsync`/`ConnectionHandle`/RPC 执行器的线程池须在 `GracefulShutdown` 前停止/排空

---

## 协议族 P0 加固（T206–T209，v0.1.0 基线之上）

### 新增

- **协议错误响应钩子**：`Decoder::ErrorResponse`（默认空 = 直接断开）+ `Pipeline::ErrorResponse`；`NetServer` 解码失败时写出协议级错误再优雅关闭；`Codec::CloseNotifyMessage()` + `Pipeline::CloseNotifyMessage()` 用于优雅关闭通知
- **HTTP**：chunked 请求体（多块/扩展/trailer；存在时忽略 Content-Length）；400/413/501 错误响应（`Pipeline` 自动写出）；`Builder::MessageTimeout(ms)` 半条消息超时（防 slowloris，`CloseReason::kIdleTimeout`）；`Connection::CloseWithReason`
- **WebSocket**：`Sec-WebSocket-Version: 13` 校验（不支持回 426）；文本/分片消息与 Close 原因严格 UTF-8 校验（Close 1007）；Close 帧长度/状态码校验（Close 1002）；协议错误/帧过大按 RFC6455 发 Close 1002/1007/1009；`GracefulShutdown` 发送 Close 1001
- **UDP**：接入 `netio_udp_datagrams_received_total/sent_total/dropped_total` 指标；`UdpEndpoint::SetReusePort`；新增 `UdpServerGroup`（多 loop + SO_REUSEPORT）
- **RPC**：`RpcRouterOptions{max_method_bytes, max_body_bytes, max_inflight}`（超限/过载以错误响应返回，连接可用）；错误码透传（status=1 响应体 `[u32 error_code][detail]`，`RpcClient` 精确还原服务端 `ErrorCode`）；指标 `netio_rpc_calls_total{method,status}` / `netio_rpc_latency_seconds`
- **测试**：共 57 套件（dev/tsan 全绿）；新增 `it.udp_group`，扩充 HTTP/WS/RPC/UDP 单元与集成用例（chunked、错误响应、MessageTimeout、426/1007/1001、上限/过载/指标）

### 边界

- WebSocket 未实现服务端先发 Close 后等待对端 Close 帧的完整双向 close 握手；UDP 仍无批量 IO/BufferPool；RPC 仍为同步 handler

---

## 协议族补全（T201–T205，v0.1.0 基线之上）

### 新增

- **统一 Handler 层**（`sdk/app_handler.h`）：`RequestContext`（`connection/has_peer/peer/protocol/keep_alive/Reply/Close`）+ `AppHandler`；`NetServer::Builder::On(AppHandler)`（WS 升级自动 101、HTTP 响应 keep-alive 自动对齐与 `Connection: close` 自动 GracefulClose）、`NetClient::SetHandler(AppHandler)`、`UdpServer::Start(AppHandler)`、`MakeHttpHandler` / `MakeWebSocketHandler`
- **UDP**：`Socket::CreateUdp/SendTo/RecvFrom`、`net/udp_endpoint.h`（`UdpEndpoint`）、`sdk/udp_server.h`（`UdpServer`）
- **TLS 接入 SDK**：`ServerOptions::transport_factory` / `Builder::TransportFactory(...)`、`NetClient::Options::transport_factory`；`it.net_server_tls`（`NETIO_WITH_TLS=ON`）
- **HTTP/1.1**：`protocol/http_codec.h`（`HttpRequest/HttpResponse/HttpRequestMessage/HttpResponseMessage/HttpServerCodec`）
- **WebSocket**（RFC6455 服务端，自实现 SHA1/Base64）：`protocol/websocket_codec.h`（`WebSocketAcceptKey`、`WsUpgradeMessage/WsAcceptResponse/WsMessage`、`WebSocketServerCodec`）
- **RPC**（`netio_rpc` 目标）：`rpc/rpc_router.h`（`RpcRouter`、`RpcClient`、静态载荷编解码）
- **测试**：+9 套件（`unit.udp_endpoint`、`it.udp_unified`、`unit.http_codec`、`it.http_server`、`unit.websocket_codec`、`it.websocket_echo`、`unit.rpc_router`、`it.rpc`、`it.unified_handler`）+ TLS 开关套件 `it.net_server_tls`；总计 56 套件（dev/tsan 全绿）
- **工具/文档**：`tools/dependency_check.py` 新增 `tls(3)`、`rpc(8)` 层映射并允许 `rpc` 依赖 `sdk`；新增 `docs/protocols.md`；README/api-guide 更新

### 边界

- HTTP/WebSocket 均为服务端 codec（无 HTTP 客户端运行时、无 chunked/压缩/HTTP2、无 permessage-deflate/子协议协商）
- UDP 无重传/拥塞控制/multicast 专用 API；RPC 处理器同步执行、无 IDL/protobuf、远端错误固定 `kProtocolError`

---

## v0.1.0（内部开发基线）

首个贯通各层的版本：事件循环 → 传输/连接 → 协议/管线 → 运行时 → 可观测性 → 插件 → SDK → 示例与基准。
对应 SDD 文档包：`specs/001-netio-core/`（tasks.md 逐条记录完成状态与未做项）。

### 新增

- **base**：`ErrorCode/Result<T>`（无异常、`[[nodiscard]]`）、注入式时钟 `Clock/FakeClock`、版本常量、`NonCopyable`、分层配置 `Config`（文件/环境变量/显式 Set + `Watch/Update` 热更新）
- **memory**：`BufferView`、`Buffer`（256B 内联 + 池扩容 + 移动语义）、`BufferPool`（4 尺寸等级/上限/调试哨兵/指标）、`ObjectPool<T>`
- **core**：`Poller` 抽象 + `EpollPoller`（eventfd 唤醒）、`Channel`（Tie 生命周期保护）、`TimerScheduler`（最小堆，防突发重排）、`EventLoop`（有界跨线程 Post、定时器、loop 延迟直方图/stall 计数、timer_pending）、`EventLoopGroup`（每线程一 loop、SO_REUSEPORT 分发基础）
- **net**：`Socket` RAII、`Transport` 抽象 + `TcpTransport`（`sendmsg(MSG_NOSIGNAL)` 聚合写）、`Acceptor`（SO_REUSEPORT、EMFILE 自动暂停）、`Connector`（超时/取消）、`WriteQueue`（Reject/DropOldest/Throttle/CloseSlow）、`Connection`（状态机、跨线程 Send、GracefulClose、读暂停、idle/CloseSlow 定时器、读执行器、TraceContext 注入、全套指标）
- **protocol**：`Codec/Decoder/Encoder` 窄接口、`LengthFieldCodec`、`LineCodec`、`ProtocolRegistry`（注册/注销/内置协议）、`Pipeline`（入站/出站中间件、错误短路、解码错误指标）、`Session`（请求-响应关联/超时/有界 pending/心跳/空闲）
- **runtime**：`ThreadPool`（有界队列 + 指标 + Trace 传播）、`Strand`（每连接串行、max_batch 让出、Trace 传播）、内置中间件（`RateLimitMiddleware` Token Bucket、`MetricsMiddleware`、`LoggingMiddleware`）
- **obs**：`MetricsRegistry`（Counter/Gauge/Histogram + `ExportPrometheus`）、22 项指标常量（全部接线）、`AsyncLogger`/`StderrLogSink`、`TraceContext/TraceSampler/TraceScope`
- **plugin**：C ABI（`manifest_v1`/`host_api_v1`/`netio_codec_v1`）、`PluginRegistry`（静态加载/ABI 校验/失败回滚/卸载注销/`CollectExports`/`netio_plugin_loaded`）、`docs/plugin-guide.md`
- **sdk**：`NetServer`（Builder + `ApplyConfig` + 多 loop reuseport + 信号优雅关闭 + `RenderMetrics` + 关闭耗时指标）、`NetClient`（自有 loop 线程 + 指数退避重连 + Pipeline 收发）、`MetricsEndpoint`（`/metrics` `/health`）、`TypedCodec<T>`
- **示例**：`examples/echo`、`examples/prometheus_exporter`、`examples/production_template`、`examples/custom_codec_plugin`
- **工具**：`tools/dependency_check.py`（依赖方向）、`tools/gen_metrics.py --strict`（22/22 指标覆盖率，CI 门禁）、`tools/bench_compare.py`、`tools/wsl_build.sh`、`tools/wsl_setup.sh`、`benchmarks/bench_echo` + `bench_threadpool` + `baseline.json`
- **流程/文档**：`specs/001-netio-core/` SDD 包（宪法/规格/方案/ADR/数据模型/契约/任务/上手/约束基线 v0.2）、`docs/coding-style.md`、`docs/plugin-guide.md`、`docs/release/constitution-compliance.md`、`.clang-format` / `.clang-tidy` / `.github/workflows/ci.yml`

### 已验证

- 43 个测试套件，dev（ASAN+UBSAN+`-Werror`）与 tsan 双预设全绿（WSL Ubuntu g++ 13.3）
- 实测基准（WSL Release 回环）：`bench_echo` 16 连接×64B ≈ 350k msg/s；`bench_threadpool` 4 worker ≈ 4.6M tasks/s
- 4 个示例冒烟通过（含 SIGTERM 优雅关闭、`curl /metrics`、自定义协议插件回显）

### 已知限制（详见 tasks.md 与 README“已知边界”）

- 基准未覆盖 10 万连接 / P99 / 分配计数；libFuzzer 目标（需 Clang）未做；`abi-compliance-checker` CI 步骤未接入
- `WriteQueue::Push` 每帧一次堆分配（池化待做）；时间轮优化（T022）未做（最小堆满足语义）
- Tracing 仅连接打开 + 入站读回调 + Post/Submit 跨线程传播；出站与关闭事件未埋点
- 插件动态 `dlopen` 路径默认关闭未验证；`Codec` 未提供 `Unregister` 后的实例失效处理（vtable 生命周期 = 注册表）
- NetClient 未接入 `Session::Request` 与心跳；SDK 运行期配置热更新未映射到活跃连接
- TLS 装饰器、io_uring 后端、协程适配层、Windows/macOS 适配：接口预留，v1 非目标

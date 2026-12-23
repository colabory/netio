# NetIO —— 高性能 C++ 网络编程框架

生产级 C++ 网络编程平台底座：多 Reactor + 线程池、分层解耦、插件化协议/传输、内置背压与可观测性。
当前版本：**1.0.0 发布候选**（`include/netio/base/version.h`；API/ABI 稳定性声明见 [`docs/release/api-stability.md`](docs/release/api-stability.md)）。
设计文档（SDD 包）见 [`specs/001-netio-core/`](specs/001-netio-core/README.md)（宪法 → 规格 → 方案 → 契约 → 任务 → 快速上手）。

## 特性一览

- **事件循环**：`EventLoop`（epoll + eventfd 唤醒 + 最小堆定时器 `TimerScheduler`；另提供同契约的 5×64 分层时间轮 `TimerWheel`，T022 + 有界跨线程任务投递）、`EventLoopGroup`（每线程一 loop）、`Channel`（Tie 生命周期保护）；可选 `IoUringPoller`（Linux io_uring 就绪复用 `Poller` 后端，默认关闭、默认仍用 epoll，可注入 `EventLoop`）
- **传输/连接**：`TcpTransport`（`sendmsg` 聚合写、无 SIGPIPE）、`Acceptor`（SO_REUSEPORT、EMFILE 自动暂停）、`Connector`（超时/取消）、`Connection`（状态机、跨线程 `Send`、`GracefulClose`、`Reject/DropOldest/Throttle/CloseSlow` 背压、idle/CloseSlow 定时器、可替换读执行器）、`UdpEndpoint`（非阻塞数据报端点）
- **协议层**：`Codec` 窄接口、`LengthFieldCodec`（可配偏移/长度字段/大小端/adjustment）、`LineCodec`、`HttpServerCodec`（HTTP/1.1 服务端）、`WebSocketServerCodec`（RFC6455 服务端，自实现 SHA1/Base64，分片合并/控制帧）、`ProtocolRegistry`、`Pipeline`（入站/出站中间件）、`Session`（请求-响应关联、超时、心跳/空闲）、`TypedCodec<T>`（强类型）
- **协议族与统一 Handler**（详见 [`docs/protocols.md`](docs/protocols.md)）：`RequestContext` + `AppHandler` 一个签名贯通 TCP/TLS/HTTP/WebSocket/RPC/UDP；`NetServer::Builder::On(AppHandler)`（WS 握手自动 101、HTTP keep-alive 自动收尾、协议错误响应 400/413/501/426/Close 帧、`MessageTimeout` 慢请求防护、优雅关闭 Close 1001、`OnConnect` 每连接上下文）、`NetClient::SetHandler`、`ReplyAsync` / `ConnectionHandle`（跨线程延迟回复与服务端推送）、`UdpServer` / `UdpServerGroup`（多 loop SO_REUSEPORT）、`HttpRouter`（路由/路径参数/405/流式 chunked 响应/HTTP 指标）、`MakeHttpHandler` / `MakeWebSocketHandler`（协议指标）、`RpcRouter` + `RpcClient`（`netio_rpc`：上限/过载/错误码透传/指标/`ThreadPool` 执行器/`RegisterAsync`/拦截器/每方法并发/晚到响应丢弃/`MakeRpcHandler` 强类型适配）；`HttpClientCodec`/`WebSocketClientCodec` 客户端 codec（`NetClient::SendMessage` + `Options::codec_factory`，支持 WS 子协议协商 + 可选 permessage-deflate `-DNETIO_WITH_ZLIB=ON` + 完整双向 close 握手 `CloseHandshakeTimeout`）；HTTP HEAD 语义（服务端省体/客户端无体/路由 HEAD→GET 回退）；UDP `recvmmsg` 批量接收 + `sendmmsg` 批量发送 + 截断检测 + `BufferMessage`（Buffer/BufferPool 承载载荷，≤256B 内联零堆分配）；HTTP 应用级客户端 `HttpClient`（URL 解析、幂等重试、301/302/303/307/308 重定向）；RPC 流式调用（`RpcRouter::RegisterStream` + `RpcClient::CallStream`）；TLS 证书热加载（`ReloadCertificates`）与会话复用（`enable_session_reuse`/`session_reused()`）；TLS SNI/ALPN/mTLS；RPC `RpcClientPool`；`http`/`websocket`/`http_client`/`websocket_client` 已注册为内置协议名；TLS 经 `TransportFactory` / `Options::transport_factory` 接入 SDK
- **运行时**：`ThreadPool`（有界队列 + `kQueueFull`）、`Strand`（每连接串行、让出式调度）、内置中间件（限流 Token Bucket、消息计数指标、日志）
- **可观测性**：`MetricsRegistry`（Counter/Gauge/Histogram，热路径零分配，Prometheus 文本导出）、30 项指标命名全部接线（含 HTTP/WebSocket/UDP/RPC 协议级指标）、`AsyncLogger`（有界队列 + 批量刷盘 + 丢弃计数）、`TraceContext/TraceSampler/TraceScope`、`MetricsEndpoint`（`/metrics`、`/health`）
- **插件**：C ABI（`manifest_v1` / `host_api_v1` / `netio_codec_v1` vtable），`PluginRegistry`（静态加载、ABI 校验、失败回滚、卸载注销、可选 `dlopen`）
- **SDK**：`NetServer`（Builder + 多 loop SO_REUSEPORT + 信号优雅关闭 + 指标）、`NetClient`（自有 loop 线程 + 指数退避重连 + Pipeline 收发）、`Config` 分层配置（文件 < 环境变量 < Set）、`TypedCodec<T>`、C++20 协程适配层 `coroutine.h`（`Task<T>`/`SleepFor`/`RequestAsync`，独立 C++20 目标）

## 快速开始（WSL Ubuntu）

```bash
# 首次准备（cmake/ninja 软链 + pip 安装 ninja；GTest 使用 conda 自带）
bash tools/wsl_setup.sh

# 配置 + 构建 + 测试（dev = Debug + ASAN/UBSAN + -Werror）
bash tools/wsl_build.sh dev      # 可选: tsan / release

# 直接跑 echo 示例
./build/dev/examples/echo/netio_echo --listen 127.0.0.1:9000 --threads 2
```

> Windows 侧入口：`MSYS_NO_PATHCONV=1 wsl.exe -d Ubuntu -- bash /mnt/c/Users/27108/Desktop/netio/tools/wsl_build.sh dev`

## 示例

| 示例 | 路径 | 说明 |
|---|---|---|
| echo | `examples/echo` | LengthField 回显服务（Builder 最小用法） |
| prometheus_exporter | `examples/prometheus_exporter` | 静态 C ABI 插件注册导出器 + `/metrics` 端点（`curl /metrics`） |
| production_template | `examples/production_template` | 配置文件 + 环境变量覆盖 + NetServer + 控制面端点 + 信号优雅关闭 |
| custom_codec_plugin | `examples/custom_codec_plugin` | C ABI 静态插件注册 `magic_frame` 自定义协议，经 `Protocol("magic_frame")` 直接用于 NetServer（核心 0 改动） |
| http_server | `examples/http_server` | `HttpRouter` 路由（路径参数/通配）+ chunked 流式响应 + 指标 + `MessageTimeout` |
| rpc_server | `examples/rpc_server` | `RpcRouter` + `ThreadPool` 执行器 + 拦截器 + 指标 |
| tls_echo（仅 `-DNETIO_WITH_TLS=ON`） | `examples/tls_echo` | `netio_tls_echo_server` / `netio_tls_echo_client`：TLS 回显，`--mtls --ca`、`--alpn`、`--ca --server-name`、`--insecure`、`--cert --key` |

## 目录结构

```
include/netio/
  base/       error · clock · config · version · noncopyable
  memory/     buffer_view · buffer · buffer_pool · object_pool
  core/       poller · epoll_poller · channel · timer · event_loop · event_loop_group
  net/        socket · transport · tcp_transport · acceptor · connector · write_queue · connection · udp_endpoint
  protocol/   codec · length_field_codec · line_codec · http_codec · websocket_codec · protocol_registry · pipeline · session
  runtime/    thread_pool · strand · middleware
  obs/        metrics · metric_names · logger · trace
  plugin/     plugin(C ABI) · plugin_registry
  sdk/        net_server · net_client · metrics_endpoint · typed_codec · app_handler · connection_handle · http_router · udp_server · coroutine
  tls/        tls_context · tls_transport（可选模块）
  rpc/        rpc_router（可选上层模块 netio_rpc）
src/          与 include 同构的实现
tests/        unit/ integration/ fault/ contract/ support/
examples/     echo/ prometheus_exporter/ production_template/ http_server/ rpc_server/
tools/        dependency_check.py · gen_metrics.py · wsl_build.sh · wsl_setup.sh
docs/         protocols.md · api-guide.md · metrics.md · coding-style.md · plugin-guide.md · performance/ · release/
specs/001-netio-core/    SDD 文档包（宪法/规格/方案/ADR/数据模型/契约/任务/上手）
```

依赖方向（`tools/dependency_check.py` 强制）：`base ← memory ← core ← {net, tls} ← protocol ← runtime ← {obs, plugin} ← sdk ← rpc`；`base`/`obs` 为横切层可被任意层引用。

## 代码要点

```cpp
// NetServer：Builder + 信号优雅关闭
auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:9000")
    .IoThreads(2)
    .Protocol("length_field")
    .OnMessage([](netio::Connection* conn, netio::MessagePtr msg) -> netio::Error {
      auto* b = dynamic_cast<netio::ByteMessage*>(msg.get());
      return netio::SendMessage(conn, std::make_unique<netio::ByteMessage>(b->payload));
    })
    .Build();
server->Start();
server->Wait();  // SIGINT/SIGTERM → 优雅关闭
```

```cpp
// NetClient：自带 loop 线程与重连
netio::NetClient::Options opt;
opt.addr = "127.0.0.1:9000";
netio::NetClient client(opt);
client.SetOnMessage([](netio::MessagePtr msg) { /* ByteMessage / TypedMessage */ });
client.Connect();
client.Send(netio::ByteMessage("hello"));
client.Disconnect();
```

## 测试与门禁

- 69 个测试套件（unit / integration / fault / soak），dev 与 tsan 预设全绿；`-DNETIO_WITH_TLS=ON` 下 `it.net_server_tls`（含 SDK 级 mTLS/ALPN）与 `unit.tls_transport`（13 用例：含 SNI/ALPN/mTLS、会话复用含连续恢复、证书热加载）共 2 项实测通过；`-DNETIO_ENABLE_DYN_PLUGIN=ON` 下 `unit.dynamic_plugin` 实测动态加载通过；`it.unified_handler` 验证同一 `AppHandler` 贯通 TCP/RPC/HTTP/WebSocket/UDP 五协议；`it.udp_group` 验证多 loop SO_REUSEPORT
- 请求/响应 `Session`、`Assert`/`ErrorCode` 无异常路径、`[[nodiscard]]` `Result<T>`
- 协议族新增（T201–T221）15 个套件：`unit.udp_endpoint`、`it.udp_unified`、`it.udp_group`、`unit.http_codec`、`it.http_server`、`unit.websocket_codec`、`it.websocket_echo`、`unit.rpc_router`、`it.rpc`、`it.unified_handler`、`it.http_router`、`it.async_reply`、`it.http_client`、`it.websocket_client`、`unit.protocol_fuzz_smoke`；TLS 开关下另有 `it.net_server_tls`（`unit.tls_transport` 含 SNI/ALPN/mTLS）
- `tools/dependency_check.py`：依赖方向检查
- `tools/gen_metrics.py`：指标命名单一来源（`include/netio/obs/metric_names.h`）接线覆盖率校验（当前 30/30，CI 以 `--strict` 作为门禁）
- 基准（`bench` 预设，Release，详见 `docs/performance/README.md`，2026-12-22 实测）：`bench_echo` 16 连接×64B ≈ **351k msg/s / 22.8 MB/s**，`--latency 1` 顺序 RTT **P50 10.5µs · P99 64.3µs · P999 259µs**；`bench_threadpool` 4 worker ≈ **4.16M tasks/s**；`bench_timer` 100k 定时器 ≈ **add 9.88M/s · pop 4.57M/s**；`bench_loop_pingpong` ≈ **5.78M iter/s · avg 173ns**；`bench_memory` 10k 空闲连接 ≈ **1,625 B/连接**、**100k 连接（多回环源 IP）≈ 1,641 B/连接**（≤4KiB 目标达成）；`bench_backpressure` 四策略对比（T094）；`bench_timer --impl compare`（100k：wheel 插入 19.0M/s vs heap 8.51M/s，+123%；total +22.5%）；`bench_protocol_codec`（LengthField/HTTP/WebSocket/RPC + zlib deflate）；`bench_udp`（统一 Handler 回显 ≈**640k datagrams/s**、`SendBatch` ≈**1.01M datagrams/s**）；`bench_tls`（全新握手 ≈**981/s**、会话恢复握手 ≈**2,435/s**（2.5×）、证书热加载下 300/300 新连接握手与存量长连接回显不中断、回显 ≈**233k msg/s**，`-DNETIO_WITH_TLS=ON`）；`bench_io_uring`（pingpong epoll 4.28M → io_uring **10.15M iter/s**，单 loop TCP 回显 epoll 1.75M → io_uring 1.06M msgs/s，默认保持 epoll）；`bench_soak`（10 万并发连接长时保持：RSS/fd 稳定、子集回显延迟采样；`--mode throughput` 10 万活跃连接回显 **417k msg/s / 25.5 MB/s**（单驱动、10s）与 **1.25M msg/s / 76.5 MB/s**（8 驱动+4 IO 线程、570s，0 错误））；CPU 火焰图（`tools/gen_flamegraph.py`：TCP 回显/UDP/10k 吞吐，产物 `docs/performance/flamegraphs/`）；`bench_echo --metrics` A/B 5 对中位 +2.39% / 最优 -0.46%，处于 ±8% 运行噪声内；基线存 `benchmarks/baseline.json`，`tools/bench_compare.py` 做 >10% 回退判定
- API 文档：`docs/Doxyfile` + `tools/gen_api_docs.sh`（Doxygen 1.18 本地实跑生成 `docs/api/html`，687 文件，已入 `.gitignore`；CI `docs` job 同样配置）；`docs/api-guide.md` 为速查手册
- 代码格式与静态检查（T003 已本地实跑）：`tools/format_check.sh`（clang-format 18.1.8，201 文件 0 违规）、`tools/tidy_check.sh`（clang-tidy 18.1.8 `--warnings-as-errors=*`，src 45 TU 0 诊断）、`tools/abi_check.py --check`（符号级 ABI 对照 `docs/release/abi_baseline.json`，10 库 696 个 `netio::` 符号；忽略 STL 模板实例弱符号）；本地 CI 等价门禁 `tools/ci_local.sh [--quick]`；`tests/fuzz/` 提供 libFuzzer 目标与种子库（`fuzz` 预设需 Clang）；`.github/workflows/{ci,nightly}.yml` 已同步（待远端 GitHub 实跑）

## 进度与已知边界

进度以 [`specs/001-netio-core/tasks.md`](specs/001-netio-core/tasks.md) 为准（逐条勾选并标注未做项）：**111 / 112 条已完成（99.1%）**；另有协议族补全任务 **T201–T226 全部完成**（UDP / TLS-in-SDK / HTTP/1.1 / WebSocket / RPC + 统一 Handler + P0/P1/P2 加固与收尾，详见 `tasks.md` 附录）。剩余 1 条为 nightly 首次调度实跑（T102；T005 GitHub Actions CI 已远端实跑 7/7 jobs 全绿）；协议边界补齐 **T228–T231 全部完成**（RPC 流式 / HTTP 客户端重试重定向 / TLS 热加载与会话复用 / mTLS·ALPN 示例与集成测试）。尚未完成的主要部分：

- 基准已覆盖 P99 延迟分布（单连接顺序 RTT）、热路径零分配断言（`unit.hot_path_alloc`）、10 万并发空闲连接建立与内存、10 万连接长时 soak（`bench_soak`：RSS/fd 稳定 + 子集回显延迟采样；`--mode throughput` 10 万活跃连接回显 417k msg/s / 25.5 MB/s（单驱动、10s）与 1.25M msg/s / 76.5 MB/s（8 驱动+4 IO 线程、570s，0 错误；14 核 WSL 同进程回环）；火焰图已覆盖 TCP 回显/UDP/10k 吞吐 3 个负载——热点集中在 `HandleRead→Pipeline::Feed→SendMessage→SendOnLoop`；已移除 `Pipeline::Encode` 临时缓冲（A/B 噪声内，代码简化），完整 Pipeline 零拷贝（共享缓冲/池化消息）仍为后续候选；100k 吞吐为 14 逻辑核同进程回环）；WriteQueue 块复用与 UDP `BufferMessage`（BufferPool 载荷）已落地；Fuzz libFuzzer 已实跑（T049，Clang 18.1.3，3 目标各 120s：HTTP/WS/RPC 共 5,970 万次执行、0 crash）；`TimerWheel` 分层时间轮（T022）已提供并与最小堆共用契约测试（EventLoop 默认仍为最小堆，可按需替换）
- Tracing 覆盖连接打开、入站读回调、关闭回调，以及 `EventLoop::Post`/`ThreadPool::Submit`/`Strand::Post` 跨线程传播；出站写继承当前作用域；插件动态 `dlopen` 路径默认关闭，已用 `-DNETIO_ENABLE_DYN_PLUGIN=ON` 独立构建实测（注意：动态插件的 Codec 实例须在 `UnloadAll` 前销毁）
- 发布文档：`docs/release/api-stability.md`（API/ABI 稳定性声明与 SemVer 策略）、`docs/release/constitution-compliance.md`（宪法合规清单）、`docs/release/release-checklist.md`（发布检查清单 SC-01..SC-05）、`docs/release/quickstart-rehearsal.md`（quickstart 演练记录）、`docs/metrics.md`（指标字典）、`docs/performance/README.md`（性能记录）、`docs/api-guide.md`（API 总览）、`CHANGELOG.md`（**1.0.0 发布候选**定版）
- 可选构建：`-DNETIO_WITH_TLS=ON`（TLS 装饰器 + SDK 传输工厂，需 OpenSSL 3，`unit.tls_transport`（含 SNI/ALPN/mTLS）/`it.net_server_tls` 已验证）；`-DNETIO_WITH_ZLIB=ON`（WebSocket permessage-deflate，需 zlib，`unit.websocket_codec`/`it.websocket_echo`/`it.websocket_client` 已验证）；`-DNETIO_ENABLE_DYN_PLUGIN=ON`（动态插件，`unit.dynamic_plugin` 已验证）；`cmake --install build/bench --prefix <dir>` 后外部工程可 `find_package(netio CONFIG REQUIRED)` 链接 `netio::netio`（WSL 实测）
- 协议族边界（详见 [`docs/protocols.md`](docs/protocols.md)）：UDP 无重传/拥塞控制与 multicast 专用 API（数据报载荷由 `BufferMessage` 承载：≤256B 内联零分配、更大经 BufferPool；消息对象本身仍一次堆分配）；HTTP/1.1 不支持压缩/HTTP2（`HttpClient` 仅 `http://`、无连接池，每次尝试独立连接）；WebSocket permessage-deflate 需 `-DNETIO_WITH_ZLIB=ON`（核心默认零外部依赖）；RPC 异步/流式 handler 不经过拦截器、无 IDL/压缩、连接池无请求级重试（流式 RPC 已提供：`RegisterStream`/`CallStream`）；TLS 基准已提供（`bench_tls`：握手与回显吞吐；无会话复用配置）；使用 `ReplyAsync`/`ConnectionHandle`/RPC 执行器的线程池须在 `GracefulShutdown` 前排空
- NetClient `Request()` 以“8 字节大端 request_id 前缀”为关联约定（对端响应需原样带回前缀）；未做重连抖动 jitter；SDK 运行期配置热更新未映射到活跃连接
- TLS 装饰器为可选模块（`NETIO_WITH_TLS=ON`，已通过 `TransportFactory` 接入 NetServer/NetClient；`bench_tls` 已覆盖全新/会话恢复握手、证书热加载与回显吞吐基准；`TlsContext` 已提供证书热加载与会话复用配置）；`IoUringPoller` 为可选就绪复用后端（默认关闭、默认仍 epoll，未暴露 NetServer 配置项；原生异步 io_uring 读写、Windows/macOS 适配仍为 v1 非目标）；协程适配层仅有 `Task`/`SleepFor`/`RequestAsync`（无连接级异步 Send/Recv awaitable 与 `coroutine_echo` 示例）
- 构建与测试环境：当前在 WSL Ubuntu（g++ 13.3 + ASAN/UBSAN + TSan）验证；CI 工作流文件已写但未在 GitHub 实跑

## 许可证

[Apache License 2.0](LICENSE)（另见 [NOTICE](NOTICE)）。可选组件：TLS 依赖 OpenSSL 3（Apache-2.0，`-DNETIO_WITH_TLS=ON`）、WebSocket 压缩依赖 zlib（zlib License，`-DNETIO_WITH_ZLIB=ON`）。

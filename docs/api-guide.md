# NetIO API 总览（T105）

> 头文件即契约（全部公开 API 带注释）；本文件按使用频率给出模块入口与最小示例。
> 依赖方向：`base ← memory ← core ← net ← protocol ← runtime ← {obs, plugin} ← sdk`；`tls` 为可选独立模块。

## 1. 速查表

| 我想…… | 用这个（头文件） |
|---|---|
| 启动一个服务 | `netio/sdk/net_server.h` → `NetServer::Builder` |
| 写一个客户端 | `netio/sdk/net_client.h` → `NetClient` |
| 处理编解码/协议 | `netio/protocol/codec.h`、`length_field_codec.h`、`pipeline.h`、`session.h` |
| 直接操作连接/事件循环 | `netio/net/connection.h`、`core/event_loop.h`、`core/event_loop_group.h` |
| 跨线程提交任务 | `core/event_loop.h` `Post`、`runtime/thread_pool.h`、`runtime/strand.h` |
| 指标/日志/追踪 | `obs/metrics.h`、`obs/logger.h`、`obs/trace.h`、`sdk/metrics_endpoint.h` |
| 配置 | `base/config.h` |
| 写插件 | `plugin/plugin.h`、`plugin/plugin_registry.h`（指南：`docs/plugin-guide.md`） |
| TLS | `tls/tls_context.h`、`tls/tls_transport.h`（`-DNETIO_WITH_TLS=ON`） |

## 2. 错误处理（`base/error.h`）

- 所有公开 API 返回 `Result<T>`（`[[nodiscard]]`）或 `Error`，热路径不抛异常。
- `ErrorCode` 分类见 `specs/001-netio-core/data-model.md §5`；`ToString(code)` 为静态字符串。
- 传播：`NETIO_TRY(expr);`；检查：`r.ok() ? r.value() : ...`。

## 3. SDK：NetServer / NetClient

```cpp
// 服务端
auto server = NetServer::Builder()
    .Listen("0.0.0.0:9000")
    .IoThreads(2)                       // 每 loop 一个 SO_REUSEPORT acceptor
    .Protocol("length_field")           // 或 SetCodecFactory([] { return ...; })
    .Backpressure(BackpressurePolicy::kReject, 1 << 20, 256 << 10)
    .AddMiddleware(std::make_shared<MetricsMiddleware>(reg))
    .OnMessage([](Connection* c, MessagePtr msg) -> Error {
      auto* b = dynamic_cast<ByteMessage*>(msg.get());
      return b ? SendMessage(c, std::make_unique<ByteMessage>(b->payload)) : Error{};
    })
    .Build();
server->Start();
server->Wait();                         // SIGINT/SIGTERM → GracefulShutdown
// 指标：server->RenderMetrics()（内置 + 插件导出器）或 server->metrics()->ExportPrometheus()
```

```cpp
// 客户端（自有 loop 线程）
NetClient::Options opt;
opt.addr = "127.0.0.1:9000";
opt.reconnect_min_backoff = std::chrono::milliseconds(200);
opt.heartbeat_interval = std::chrono::milliseconds(5000);
NetClient client(opt);
client.SetOnConnected(...);
client.SetOnDisconnected([](CloseReason r) { ... });
client.SetOnMessage([](MessagePtr m) { ... });
client.Connect();
client.Send(ByteMessage("hello"));
client.Request(ByteMessage("q"), [](Result<MessagePtr> r) { ... },
               std::chrono::milliseconds(1000));   // 8 字节大端 request_id 前缀约定
client.Disconnect();
```

配置驱动：`Config cfg; cfg.LoadFile(...); Builder().ApplyConfig(cfg)`（键见 `examples/production_template/server.conf`）。

信号关闭注意（T215 修复）：`install_signal_handlers` 依赖“所有线程均阻塞 SIGINT/SIGTERM + 信号线程 `sigwait`”。若程序在 `NetServer::Start()` **之前**创建了自己的线程（`ThreadPool`/`Strand` 等），须先在主线程调用 `NetServer::BlockSignalMaskInCurrentThread()`，否则这些线程未继承阻塞掩码，进程级 SIGTERM 会被按默认处置直接终止。

## 4. 连接与传输（`net/`）

- `Connection::Create(loop, unique_ptr<Transport>, Options)`：状态机 `kOpen/kDraining/kClosed`；
  `Send()` 线程安全（跨线程经 `Post`）；`Close/GracefulClose`；`PauseReading/ResumeReading`；
  `SetReadCallback/SetCloseCallback/SetDrainCallback`；`SetContext<T>/GetContext<T>()`；
  选项：写队列策略与水位、idle/CloseSlow 定时器、`read_executor`（Strand/ThreadPool 集成）、`metrics`。
- `Transport` 契约（`net/transport.h`）：`ReadSome/WriteSome(BufferView*)`、事件回调、`ShutdownWrite/Close`、`TieOwner`。`TcpTransport` 为默认实现（`sendmsg` 聚合写）。
- 组件：`Acceptor`（`SetReusePort`、`PauseAccept/ResumeAccept`）、`Connector`（超时/取消）、`Socket`（RAII）、`WriteQueue`（策略枚举）。
- 契约测试：`tests/contract/transport_contract.h`。

## 5. 事件循环（`core/`）

- `EventLoop`：`Run/RunOnce/Stop`；`Post(fn)`（有界，满载 `kQueueFull`，自动传播 TraceContext）；`ScheduleTimer/ScheduleRepeating/CancelTimer`（仅 loop 线程）。
- `EventLoopGroup`：`Start/Stop/Join`、`PickLoop`、`RunOnAll(fn, timeout)`。
- 后端抽象 `Poller`（`EpollPoller` 默认）；`Channel`（`Tie` 生命周期保护）；定时器 `TimerScheduler`（最小堆，EventLoop 默认）与 `TimerWheel`（5×64 分层时间轮 + 最小堆兜底，同契约，T022）。
- 可注入构造：`EventLoop(poller, clock, max_pending, metrics)` 便于单测（`tests/support/mock_poller.h`）；可选 `IoUringPoller`（`core/io_uring_poller.h`，Linux io_uring 就绪复用后端，默认关闭，默认仍为 `EpollPoller`）。

## 6. 协议层（`protocol/`）

- `Codec`（`NewDecoder/NewEncoder`）→ `Decoder::Feed(BufferView)` 返回 `kNeedMore/kFrame/kError/kFatal`（空视图排空）；`Encoder::Encode(msg, std::string*)` 失败不改 out。
- 内置：`LengthFieldCodec`（offset/size/大小端/adjustment/max_frame）、`LineCodec`；`ProtocolRegistry`（`Register/Unregister/Create/Contains`，内置 `length_field`/`line`）。
- `Pipeline`：入站/出站 `Middleware`（`OnRead/OnWrite/OnClose`，`FunctionMiddleware` 适配）、`SetHandler`、`Feed/Encode/Reset`，可选 `MetricsRegistry*` 统计解码错误。
- `Session`：`Request(id, msg, timeout, cb)` / `HandleResponse` / `Cancel` / `FailAll`、`SetIdleTimeout`、`SetHeartbeatInterval`、`Touch`。
- 强类型：`sdk/typed_codec.h` → `TypedCodec<T>(inner, serialize, deserialize)` + `GetTypedValue<T>()`。
- 协程（C++20 独立目标）：`sdk/coroutine.h` → `Task<T>`、`co_await SleepFor(loop, d)`、`co_await RequestAsync(session, id, msg, timeout)`。

## 7. 运行时（`runtime/`）

- `ThreadPool(workers, capacity, metrics)`：`Submit`（满 `kQueueFull`）、`Shutdown`（排空）。
- `Strand::Create(loop, max_batch, capacity)`：每连接串行 FIFO、按批让出；`Post` 线程安全。
- 内置中间件：`RateLimitMiddleware(rate, burst, clock)`、`MetricsMiddleware(registry)`、`LoggingMiddleware(sink)`。
- 连接读执行器组合：`opts.read_executor = [strand](fn){ return strand->Post(std::move(fn)).ok(); };`

## 8. 可观测性（`obs/`）

- 指标：`MetricsRegistry::RegisterCounter/Gauge/Histogram` + `ExportPrometheus()`；名称常量在 `obs/metric_names.h`（`docs/metrics.md` 字典）。
- 日志：`AsyncLogger(sink, opt)`（有界队列/级别热更新/丢弃计数）、`StderrLogSink`。
- 追踪：`NewTrace()/TraceScope/NewChildSpan/TraceSampler`；`Connection::trace_context()`。
- 端点：`MetricsEndpoint(addr, provider)` → `/metrics`、`/health`（最小 HTTP/1.1，`Connection: close`）。

## 9. 插件（`plugin/`）

- C ABI：`netio_plugin_manifest_v1` / `netio_host_api_v1` / `netio_codec_v1`。
- 宿主：`PluginRegistry::Instance().Load(query, init, shutdown)` / `LoadSharedLibrary`（`NETIO_ENABLE_DYN_PLUGIN=ON`）/ `UnloadAll` / `CollectExports`。
- 详细流程见 `docs/plugin-guide.md`；示例 `examples/custom_codec_plugin`、`examples/prometheus_exporter`。

## 10. 可选 TLS 模块（`tls/`，`-DNETIO_WITH_TLS=ON`）

- `TlsContext::CreateServer({cert,key}) / CreateClient({verify_peer, ca_file})`。
- `TlsTransport::Create(ctx, inner_tcp_transport, is_server)` → 实现 `Transport` 契约；握手由 inner 事件驱动；`handshake_state()` 可观察；握手前 `ReadSome/WriteSome` 返回 `kWouldBlock`（Connection 写队列会缓冲并重试）。
- SDK 接入：`NetServer::Builder().TransportFactory(...)` 与 `NetClient::Options::transport_factory`（返回 `std::unique_ptr<Transport>`；nullptr 拒绝连接；为空 = `TcpTransport`）。
- T219：`TlsContext::Options{server_name, alpn_protocols, require_client_cert}`（SNI/主机名校验、ALPN 协商、mTLS）；`TlsTransport::selected_alpn()`。
- T230/T231：`TlsContext::ReloadCertificates(cert, key)`（热加载，原子切换 + 旧上下文保留）、`TlsContext::Options::enable_session_reuse`（默认 true；客户端按 `server_name` 缓存，服务端票据/会话缓存）、`TlsTransport::session_reused()`、`TlsContext::cached_session_count()`；示例 `examples/tls_echo`。
- 测试夹具证书在 `tests/support/tls/`（自签，仅供测试）；`it.net_server_tls` 覆盖 TLS 工厂 + 统一 Handler 回显 + NetClient Send/Request。

## 11. 统一 Handler 与协议族（`sdk/app_handler.h` · `sdk/udp_server.h` · `protocol/http_codec.h` · `protocol/websocket_codec.h` · `rpc/`）

- `RequestContext`（`connection()/has_peer()/peer()/protocol()/keep_alive()/Reply()/Close()`）+ `using AppHandler = std::function<Error(RequestContext&, MessagePtr)>`。
- `NetServer::Builder::On(AppHandler)`（WS 握手自动 101、HTTP keep-alive 自动收尾、请求 `Connection: close` 自动 GracefulClose）；`NetClient::SetHandler(AppHandler)`；`UdpServer::Start(AppHandler)`。
- 糖：`MakeHttpHandler(fn: Result<HttpResponse>(const HttpRequest&))`、`MakeWebSocketHandler(fn: Error(RequestContext&, const WsMessage&))`（自动 ping→pong、close→close+断开）。
- `HttpServerCodec`（HTTP/1.1 服务端）、`WebSocketServerCodec`（RFC6455 服务端，`WebSocketAcceptKey` 公开）、`UdpEndpoint`（低层）、`RpcRouter`（`Register/Unregister/Has/Handle/AsAppHandler/AsFrameHandler` + 静态 `EncodeRpcRequest/DecodeRpcRequest/EncodeRpcResponse/DecodeRpcResponse`）+ `RpcClient(NetClient&)::Call(method, body, cb, timeout)`（`netio_rpc` 目标）。
- 路由与流式（T212）：`HttpRouter`（`Get/Post/Put/Delete/Route`、`:name`/`*`、405+Allow、`SetNotFound`、`AsAppHandler`、HTTP 指标）；`HttpStreamWriter`（`Begin/Write/End`，经 `RequestContext::MakeHttpStream()` 获取）；流式编码消息 `HttpStreamStart/Chunk/End`；`HttpRequest::path()/query()`、`ParseQueryString`、`UrlDecode`。
- 异步与上下文（T210/T211）：`RequestContext::ReplyAsync(MessagePtr)`、`ConnectionHandle`（`Post/Send/Close/valid`）、`Connection::SetUserContext<T>/GetUserContext<T>`、`NetServer::Builder::OnConnect`。
- RPC 进阶（T213/T214/T221）：`RpcRouterOptions{executor, max_inflight_per_method}`、`RegisterAsync`、`AddInterceptor`、`MakeRpcHandler<Req,Resp>`；`NetClient` 对超时后晚到响应静默丢弃。
- P2（T216–T218）：`HttpClientCodec`（`"http_client"`）、`WebSocketClientCodec`（`"websocket_client"`，子协议选项/掩码帧/101 校验，`WsClientHandshakeRequest`）、`NetClient::SendMessage(MessagePtr)`、`NetClient::Options::codec_factory`；`UdpEndpoint::Options{batch_size, datagram_slot_size}`（recvmmsg 批量接收 + MSG_TRUNC 截断丢弃）。
- P2 收尾（T222–T226）：WebSocket permessage-deflate（`Options::enable_permessage_deflate`，需 `-DNETIO_WITH_ZLIB=ON`）；`Codec::WaitsForPeerClose()` + `Builder::CloseHandshakeTimeout(ms)`（完整双向 close 握手）；HTTP HEAD 语义（两端 codec 方法 FIFO + `HttpRouter` HEAD→GET 回退）；`RpcClientPool`；`UdpEndpoint::SendBatch`（sendmmsg）。
- 协议边界补齐（T228–T231）：RPC 流式（`RpcRouter::RegisterStream(method, StreamHandler)`、`RpcStreamWriter{Send/Finish/Fail/valid}`、`RpcClient::CallStream(method, body, on_chunk, on_done, timeout)`；底层 `NetClient::RequestStream` / `Session::RequestStream+HandleResponseOrChunk`）；应用级 HTTP 客户端 `HttpClient`（`Execute/Get/Post`、`HttpUrl`/`ParseHttpUrl`/`ResolveHttpUrl`，重试 + 301/302/303/307/308 重定向）；TLS 证书热加载与会话复用（见上）；mTLS/ALPN SDK 集成测试与 `examples/tls_echo`。
- 完整矩阵、线协议与最小示例见 [`docs/protocols.md`](protocols.md)。

## 12. 稳定性约定

- 版本：`base/version.h`（1.0.0）；语义化版本与 API/ABI 稳定性声明见 `docs/release/api-stability.md`；破坏性 API 变更走主版本 + ADR；C ABI 版本 `NETIO_PLUGIN_ABI_VERSION`。
- 模板（`TypedCodec<T>`、`coroutine.h`）仅源码集成，不跨 ABI。

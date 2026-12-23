# NetIO 指标字典（T066）

- 名称单一来源：`include/netio/obs/metric_names.h`（`tools/gen_metrics.py --strict` 校验接线覆盖 30/30）
- 导出格式：Prometheus 文本（`MetricsRegistry::ExportPrometheus()` / `NetServer::RenderMetrics()` / `MetricsEndpoint` `GET /metrics`）

## 指标清单

| 指标名 | 类型 | 标签 | 含义 | 接线位置 |
|---|---|---|---|---|
| `netio_connections_current` | Gauge | — | 当前活跃连接数 | `Connection::Create` +1 / `CloseOnLoop` -1 |
| `netio_connections_opened_total` | Counter | — | 累计建立连接数 | `Connection::Create` |
| `netio_connections_closed_total` | Counter | `reason` | 按关闭原因累计（`peer_closed`/`local_close`/`error`/`idle_timeout`/`slow_client`/`backpressure_reject` 等 12 种） | `Connection::CloseOnLoop` |
| `netio_bytes_read_total` | Counter | — | 入站字节数 | `Connection::HandleRead` |
| `netio_bytes_written_total` | Counter | — | 出站字节数（实际写出） | `Connection::Flush` |
| `netio_messages_in_total` | Counter | （可选自定义） | 入站消息帧数 | `MetricsMiddleware::OnRead` 或用户中间件 |
| `netio_messages_out_total` | Counter | （可选自定义） | 出站消息帧数 | `MetricsMiddleware::OnWrite` |
| `netio_write_queue_bytes` | Gauge | — | 当前写队列字节数（每连接更新） | `Connection::SendOnLoop` / `Flush` / 关闭归零 |
| `netio_write_queue_depth` | Gauge | — | 写队列块数 | 同上 |
| `netio_backpressure_events_total` | Counter | `policy` | 背压事件（越过写高水位 / Reject 拒绝），`policy` ∈ `reject/drop_oldest/throttle/close_slow` | `Connection::OnWriteQueueHighWatermark` / `SendOnLoop` |
| `netio_slow_client_events_total` | Counter | — | 因 `CloseSlow` 策略断开的慢客户端数 | `Connection::CloseOnLoop`（reason=slow_client） |
| `netio_loop_latency_seconds` | Histogram | — | 单次事件循环迭代耗时（默认延迟桶 10µs~50ms） | `EventLoop::RunOnce` |
| `netio_loop_stall_total` | Counter | — | 单轮迭代 > `kLoopStallWarnMs`(50ms) 的 stall 次数 | `EventLoop::RunOnce` |
| `netio_timer_pending` | Gauge | — | 活跃定时器数 | `EventLoop::Schedule*/CancelTimer/RunExpiredTimers` |
| `netio_decode_errors_total` | Counter | `reason` | 解码错误（`decode_error`/`frame_too_large`/`fatal`） | `Pipeline::Feed`（需构造时传 `MetricsRegistry*`） |
| `netio_errors_total` | Counter | `code` | 因错误关闭连接（`system_error`/`decode_error`/`frame_too_large`） | `Connection::CloseOnLoop` |
| `netio_threadpool_queue_depth` | Gauge | — | 业务线程池队列任务数 | `ThreadPool::Submit` / worker 出队 |
| `netio_threadpool_rejected_total` | Counter | — | 线程池队列满拒绝次数 | `ThreadPool::Submit` |
| `netio_accept_errors_total` | Counter | — | accept 错误次数（含 EMFILE 自动暂停） | `Acceptor::HandleRead`（`SetMetrics` 后生效） |
| `netio_memory_buffer_pool_bytes` | Gauge | `class` | 缓冲池各尺寸等级缓存字节（`1k/4k/16k/64k`） | `BufferPool::SetMetrics` + Alloc/Free |
| `netio_plugin_loaded` | Gauge | — | 当前已加载插件数 | `PluginRegistry::Load` / `UnloadAll` |
| `netio_shutdown_duration_seconds` | Histogram | — | `NetServer::GracefulShutdown` 总耗时 | `NetServer::Impl::Shutdown` |
| `netio_udp_datagrams_received_total` | Counter | — | UDP 收到的数据报数 | `UdpEndpoint::HandleRead` |
| `netio_udp_datagrams_sent_total` | Counter | — | UDP 发送成功的数据报数 | `UdpEndpoint::SendTo` |
| `netio_udp_datagrams_dropped_total` | Counter | — | 无回调/被丢弃的 UDP 数据报数 | `UdpEndpoint::HandleRead` |
| `netio_rpc_calls_total` | Counter | `method`,`status` | RPC 调用数（`status` ∈ `ok`/`error`/`overload`；未知方法 `method="<unknown>"`，非法请求 `method="<invalid>"`） | `RpcRouter::Handle` |
| `netio_rpc_latency_seconds` | Histogram | — | RPC 调用处理耗时（解码→编码响应） | `RpcRouter::Handle` |
| `netio_http_requests_total` | Counter | `method`,`status` | HTTP 请求数（`status` 为状态码字符串或 `stream`；`method` 非常见大写短方法归入 `<other>`） | `MakeHttpHandler`（T212）/ `HttpRouter`（T212） |
| `netio_http_request_duration_seconds` | Histogram | — | HTTP 处理器执行耗时 | `MakeHttpHandler` / `HttpRouter` |
| `netio_ws_messages_total` | Counter | `type` | WebSocket 入站消息数（`type` ∈ `text`/`binary`/`ping`/`pong`/`close`） | `MakeWebSocketHandler`（T212） |

## 使用与注意

- **注册方式**：`NetServer` 默认持有一个自有 `MetricsRegistry` 并传给其 loop 与连接（`Metrics(false)` 可关闭）；`metrics()` 可取回，`RenderMetrics()` 合并内置指标 + 插件导出器。
- **句柄预注册**：核心路径持有注册时返回的 `Counter*/Gauge*/Histogram*` 指针，热路径仅原子操作、无分配；带标签的计数器（如 `closed{reason}`）在首次事件时注册并缓存。
- **卡诺性**：`write_queue_bytes/depth` 是“最后一次写入值”的 Gauge（多连接共享同名指标，显示最近更新连接的队列状态），适用于单连接排查；汇总级监控请结合 `closed_total` 与 `backpressure_events_total`。
- **自定义指标**：通过 `MetricsRegistry::RegisterCounter/Gauge/Histogram(name, labels)` 注册；导出器插件可用 `PluginRegistry::host_api()->register_exporter`。
- **CI 校验**：`python tools/gen_metrics.py --strict`（新增指标必须先在 `metric_names.h` 声明并在源码中使用）。

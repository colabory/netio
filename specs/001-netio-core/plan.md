# NetIO 技术方案（Implementation Plan）

- 特性编号：001-netio-core
- 对应规格：`spec.md` v1.0
- 宪法合规检查：见 §13

---

## 1. 方案摘要

采用 **"多 Reactor（one loop per thread）+ 业务线程池 + 分层解耦 + 插件化传输/协议 + 内置背压与可观测性"** 的演进式架构：

```
                 ┌──────────────────────────────────────────────┐
 二次开发层 SDK  │ NetServer / NetClient / Builder / TypedCodec │
                 └───────────────┬──────────────────────────────┘
                                 │ 源码集成（模板/内联）
                 ┌───────────────▼──────────────────────────────┐
 协议与服务层    │ Pipeline · Session · ProtocolRegistry        │  ← 策略
                 │ Codec(虚接口) · LengthFieldCodec · LineCodec │
                 └───────────────┬──────────────────────────────┘
                                 │
                 ┌───────────────▼──────────────────────────────┐
 核心网络层      │ EventLoopGroup · EventLoop · Channel         │
                 │ TimerWheel · Connection · Acceptor/Connector │
                 │ 有界写队列 · 背压信号 · BufferView            │
                 └───────────────┬──────────────────────────────┘
                                 │ Poller / Transport 抽象
                 ┌───────────────▼──────────────────────────────┐
 传输后端层      │ EpollPoller(默认) · IoUringPoller(可选)       │
                 │ KqueuePoller/IocpPoller(接口保留)             │
                 └───────────────┬──────────────────────────────┘
                                 │
                 ┌───────────────▼──────────────────────────────┐
 基础设施层      │ BufferPool · ObjectPool · ThreadPool · Strand│
                 │ Logger · Metrics · Config · Error · Time     │
                 └──────────────────────────────────────────────┘
 横切：plugin(C ABI) · obs(导出器) · runtime(中间件)
```

**核心运行模型**：默认 `one loop per thread` + 多 Reactor；每连接非阻塞 IO，由所属 EventLoop 驱动；业务计算投递到业务线程池，禁止阻塞 IO 线程；协议/编解码/路由在插件与管线中；背压显式可配置；传输后端可插拔（默认 epoll，io_uring 可选）。

---

## 2. 技术选型

| 维度 | 选型 | 理由 | ADR |
|---|---|---|---|
| 语言标准 | C++17（可选启用 C++20 特性于独立模块） | std::optional/string_view/variant 可用；编译器覆盖广；协程适配层单独模块用 C++20 | ADR-0001 |
| IO 多路复用 | 默认 `epoll`；`io_uring` 为可选后端插件 | 成熟可控；io_uring 仅在有数据收益时启用 | ADR-0002 |
| 线程模型 | IO 线程与业务线程池分离；连接绑定单一 loop | 避免业务阻塞拖垮网络；连接内串行简化状态 | ADR-0003 |
| 定时器 | 分层时间轮（秒/毫秒刻度）+ 最小堆兜底 + `timerfd` 驱动 | 10 万级定时器 O(1) 摊销，低抖动 | ADR-0004 |
| 内存 | 分尺寸缓冲区池 + 对象池 + 每连接按需分配 + `writev` 聚合 | 降分配抖动；空闲连接低占用 | ADR-0005 |
| 背压 | 有界写队列 + 高低水位 + 策略（Reject/DropOldest/Throttle/CloseSlow） | 显式语义、慢客户端隔离 | ADR-0006 |
| 扩展方式 | 源码层窄虚接口 + 模板内部热路径；二进制插件 C ABI | 兼顾稳定与性能 | ADR-0007 |
| 编程模型 | 回调为主；协程可选（C++20 `co_await` 适配层） | 核心简单；协程独立演进 | ADR-0008 |
| 错误模型 | `ErrorCode` 枚举 + `Result<T>`；热路径不抛异常 | 可预测、可观测、无异常开销 | ADR-0009 |
| 构建 | CMake ≥ 3.24 + Presets；可选 Conan/vcpkg | 主流、CI 友好 | ADR-0010 |
| 第三方依赖 | 核心零依赖；可选 `fmt`/`spdlog`（白名单） | 最小依赖、可控供应链 | ADR-0010 |
| 测试 | GoogleTest + Google Benchmark + libFuzzer + ASAN/TSAN/UBSAN | 行业标配 | ADR-0011 |
| 指标 | 自研轻量接口 + 可插拔导出器（Prometheus 示例） | 无热路径分配、无强绑定 | ADR-0012 |

---

## 3. 代码仓库结构

```
netio/
├── CMakeLists.txt
├── CMakePresets.json
├── include/netio/              # 公开头文件（稳定 API）
│   ├── base/       error.h status.h config.h log.h time.h version.h
│   ├── memory/     buffer.h buffer_view.h buffer_pool.h object_pool.h
│   ├── core/       event_loop.h event_loop_group.h channel.h poller.h timer.h
│   ├── net/        transport.h connection.h acceptor.h connector.h socket.h
│   ├── protocol/   codec.h pipeline.h session.h protocol_registry.h
│   ├── runtime/    thread_pool.h strand.h middleware.h
│   ├── obs/        metrics.h trace.h
│   ├── plugin/     plugin.h plugin_registry.h
│   └── sdk/        net_server.h net_client.h typed_codec.h
├── src/                        # 与 include 同构的实现
│   ├── base/ memory/ core/poller/ net/ protocol/ runtime/ obs/ plugin/ sdk/
├── examples/
│   ├── echo/  length_field_echo/  prometheus_exporter/  coroutine_echo/  bench_echo/
├── tests/
│   ├── unit/  integration/  contract/  fault/  fuzz/  soak/
├── benchmarks/                 # bench_echo.cc, baseline.json, alloc_counter.h
├── tools/                      # dependency_check.py, abi_check.sh, gen_metrics.py
├── docs/
│   ├── adr/                    # 0001-language.md ... 0012-metrics.md
│   └── release/
└── specs/001-netio-core/       # 本 SDD 包
```

**依赖方向规则（CI 强制）**：`base ← memory ← core ← net ← protocol ← runtime ← {obs, plugin} ← sdk`。`core`、`net` 禁止包含 `netio/protocol/*` 具体实现头（仅允许前向声明与接口）。

---

## 4. 模块设计

### 4.1 base
- `ErrorCode`：枚举（见 `contracts/error.h`），带 `category()`/`to_string()`。
- `Result<T>`：`T` 或 `Error`；`Result<void>` 特化；提供 `NETIO_TRY` 宏（无异常）。
- `Status`、`Config`（类型安全的键值读取 + 热更新回调）、`Clock`（`steady_clock` 封装，便于测试注入）。

### 4.2 memory
- `BufferView`：非拥有切片 `(const char*, size_t)` + `consume(n)`/`find`。
- `Buffer`：连续缓冲，支持 `small` 内联区（如 256B）避免小包分配。
- `BufferPool`：分尺寸等级（1KiB/4KiB/16KiB/64KiB），线程安全（每线程缓存 + 全局池），可配置高水位，超出则直接 malloc 并在释放时归还。
- `ObjectPool<T>`：内部对象（Connection 节点、定时器节点、任务对象）的 freelist。
- 每连接内存核算见 `data-model.md` §3。

### 4.3 core
- `Poller`（抽象）：`add(fd, events, Channel*)` / `mod` / `del` / `wait(timeout_ms) -> Span<Event>`。
- `EpollPoller`：`epoll_create1(EPOLL_CLOEXEC)` + `epoll_wait` / `epoll_pwait2`（若可用）；事件数组线程本地复用。
- `EventLoop`：拥有 `Poller`、`wakeup_fd`（`eventfd`）、`pending_functors_`、定时器、`thread_id_`；`run()` 主循环顺序：`poll → 处理后端事件 → 处理 pending functors → 处理到期定时器 → 清理`。
- `Channel`：fd 与事件回调绑定，提供 `enable_reading()` / `disable_reading()` / `enable_writing()` / `remove()`；读暂停即 `EPOLLIN` 摘除（读侧背压）。
- `TimerWheel`：分层时间轮（5 层 × 64 槽，每层不同粒度）用于长周期定时器；近端短定时器用最小堆（单一谓词 `earliest()`）；`timerfd` 设置下一次到期。定时器取消为 O(1)（标记 + 惰性删除）。
- `EventLoopGroup`：N 个 loop + 轮询/最少连接选择；支持 `start()`/`stop()`/`join()`。

### 4.4 net
- `Transport`（抽象）：`listen` / `connect` / `async_read(Buffer&, callback)` / `async_write(Span<BufferView>, callback)` / `shutdown(How)` / `close()` / `set_nodelay` 等。
- `TcpTransport`：基于 `Channel` + `Poller` 的 non-blocking socket 实现；写路径 `writev`（IOV_MAX 上限分批）。
- `TlsTransport`（装饰器接口位，v1 列为示例/可选实现）：包装 `TcpTransport`，握手状态机在管线前端。
- `IoUringTransport`（P2，可选）：实现同一 `Transport` 契约；通过 `Config{transport="io_uring"}` 或插件选择。
- `Connection`：持有 `Transport`、`Channel`、写队列、`Pipeline`、`TimerIds`、状态机、`MetricsHandles`、用户上下文；所有状态变更仅在所属 loop 线程执行；跨线程 `send` 经 `loop->post`。
- `Acceptor`：`listen` 后注册到 `EventLoopGroup`（`SO_REUSEPORT` 每 loop 一个或共享 fd 轮询）；fd 耗尽时暂停并告警。
- `Connector`：异步 connect（`EPOLLOUT` + `SO_ERROR` 检查）；超时与重连交由 `NetClient`。

### 4.5 protocol
- `Codec`（抽象）：`Decoder` / `Encoder`；`DecodeResult{ kNeedMore, kFrame, kError }`；解码器持有每连接状态（半包缓存）。
- `LengthFieldCodec`：配置化长度字段（offset/size/endian/length_adjustment/max_frame_size 默认 16MiB）；粘包、半包、超长帧处理符合 US-02。
- `Pipeline`：`add_last(inbound)/add_last(outbound)` 中间件；`fire_read`、`fire_write`、`fire_error`、`fire_closed`。
- `Session`：`request_id` 生成（每连接单调 + 回绕检测）、超时定时器、心跳/空闲检测、按连接串行回调。
- `ProtocolRegistry`：`register_codec(name, factory)`；配置项选择协议。

### 4.6 runtime
- `ThreadPool`：有界 `MpmcQueue<Task>`；`submit(task) -> Result<void>`（满则返回 `QueueFull`）；`PostToLoop` 与 `ThreadPool` 二选一通过 `Executor` 抽象。
- `Strand`：每连接串行调度器——任务入队后若未调度则向所属 loop `post` 一个 drain 任务，单次最多处理 `K`（如 32）个任务让出（防饥饿），处理中产生的新任务继续处理。
- `Middleware`（虚接口）：`on_read(Message&&, Next)` / `on_write`；提供 `FunctionMiddleware` 适配任意可调用对象。

### 4.7 obs
- `MetricsRegistry`：预注册句柄（`Counter*`、`Gauge*`、`Histogram*`），热路径 `counter->inc()` 为一次原子加；标签在注册时固定，运行时零分配。
- 内置指标清单见 §10。
- `TraceContext`：`trace_id`/`span_id` 存于 `Connection` 用户上下文与任务对象；`PostToLoop`/`ThreadPool` 自动传播。
- `Logger`：接口 + 异步 sink（环形缓冲 + 后台刷盘）；热路径允许 `NETIO_LOG_DEBUG` 采样宏。
- 导出器：`PrometheusExporter`（文本格式）作为示例插件；管理端点可选挂载到 `NetServer` 的独立控制面端口。

### 4.8 plugin
- C ABI 见 `contracts/plugin.h`：`netio_plugin_manifest_v1` + `netio_plugin_init(const netio_host_api_v1*, size_t host_size)` + `netio_plugin_shutdown()`。
- `HostApi` 函数指针表：注册 codec 工厂、transport 工厂、metrics 导出器、log sink、注册 loop 后置任务等；表头含 `struct_size` 以实现向前兼容。
- `PluginRegistry`：静态注册（`NETIO_REGISTER_PLUGIN` 编译期宏）与动态加载（`dlopen`，`RTLD_NOW|RTLD_LOCAL`，可选白名单目录）。
- 契约测试：`tests/contract/plugin_contract_test.cc` 通过 C ABI 驱动任意插件做“注册 → 发送帧 → 解码 → 编码 → 关闭”全链路校验。

### 4.9 sdk
- `NetServer`：Builder（`.listen(addr).workers(n).protocol(name).pipeline(...).build()`）；`start()`、`run()`、`graceful_shutdown(timeout)`、`wait()`、`stats()`。
- `NetClient`：`.connect(addr).reconnect(backoff).heartbeat(interval)`；回调式 `send(msg, cb)`；`Request`/`Response` 匹配由 `Session` 提供。
- `TypedCodec<T>`：模板适配任意 `Codec` 为强类型回调；`TypedHandler<T>` 将消息类型分发到注册处理器。
- 生产模板示例在 `examples/echo` 基础上补齐配置/日志/指标/信号处理。

---

## 5. 关键运行时设计

### 5.1 线程模型

| 执行体 | 数量 | 职责 | 禁止 |
|---|---|---|---|
| IO 线程（EventLoop） | 默认 `min(4, cores/2)` 可配 | poll、读写、解码、管线、内联业务、定时器 | 阻塞 syscall、长计算、锁等待 |
| 业务线程池 | 默认 `cores` 可配 | 阻塞/计算型业务、序列化等 | 直接操作 fd |
| 独立线程 | 1（可选） | 日志刷盘、指标导出 | — |

**连接处理器默认在 IO 线程内联执行**（低延迟）；业务通过 `ctx.tasks().submit(...)` 或 `ctx.strand()` 显式切换。跨线程规则：`Connection` 方法线程安全；`Pipeline`/`Codec` 状态仅在 loop 线程访问；`Session` 回调按连接串行。

**调试检测**：Debug 构建下 `EventLoop::run_once` 记录单次回调耗时，超过 `kLoopStallWarnMs`(50ms) 打印告警并计数 `loop_stall_total`。

### 5.2 连接生命周期状态机

```
 INIT ──connect()/accept()──▶ CONNECTING ──ok──▶ OPEN
                                  │ err             │
                                  ▼                 ├─ shutdown(Write) ─▶ HALF_CLOSED
                               CLOSED ◀── peer FIN ─┤                        │
                                                    └─ close() ─▶ DRAINING ───┤
                                                                  │ flush/timeout
                                                                  ▼
                                                               CLOSED (on_close 恰好一次)
```

- `CLOSED` 转移先执行：`Channel::remove()` → 定时器取消 → 管线 `fire_closed` → 释放缓冲/句柄 → 计数归零。
- `on_close(ErrorCode reason)` 保证只调用一次（`closed_` 原子/loop 线程标志守卫）。

### 5.3 读路径

```
epoll_wait(EPOLLIN) → Channel → Connection::handle_read()
  → Transport::read_some(Buffer&)  (recv 到池化块，最多 kReadChunk=64KiB/次)
  → Pipeline::fire_read(BufferView)
      → Decoder::feed(view) 循环出帧
      → Middleware 链 → Session/Handler
  → 读侧水位检查：未消费字节 > read_high_watermark → disable_reading()
  → 消费完毕后 < read_low_watermark → enable_reading()
```

**读侧不做“每连接固定 64KiB 预分配”**：首次可读时才从池取 1 个块；空闲连接只有内联小缓冲（`Buffer` 内联 256B）。

### 5.4 写路径与背压

```
Connection::send(Message/BufferView)  [任意线程]
  → 若跨线程：loop->post(序列化后投递)   // 句柄 + 引用计数，不拷贝数据（小包内联拷贝）
  → encode 到写队列（必要时分配池块）
  → 队列字节 > write_high_watermark ？
       是：策略 Reject → 返回 Rejected(QueueFull) / DropOldest / CloseSlow(启动计时器)
  → 若 channel 未监听 EPOLLOUT：enable_writing() → 可写事件到达 → writev 直到 EAGAIN 或队列清空
  → 队列 < write_low_watermark：触发 drain 通知（回调/信号）
```

**语义（与 FR-05 对齐）**：
- `send()` 返回值：`Accepted`（已编码入队/已写出）、`Buffered`（入队成功但未写出）、`Rejected`（队列满/连接已关闭），均含 `ErrorCode`。
- 写队列块：4KiB/16KiB/64KiB 尺寸等级；队首偏移消费，避免 memmove；`writev` 一次最多 64 个 iovec。
- 可选零拷贝：`send_file(fd, offset, len)`（v1 用 `sendfile`，仅 TcpTransport），大消息场景。

### 5.5 定时器

- 短定时器（`< 1s` 且数量少）：最小堆；长定时器：分层时间轮；统一 `TimerScheduler` 接口。
- 每连接定时器：idle（空闲超时）、connect 超时、写排空超时、心跳。取消 O(1) 惰性删除。
- `timerfd` 值由 `earliest_deadline` 计算；`run()` 中 `epoll_wait` 的超时取 `timerfd` 与 pending 队列的较小值。

### 5.6 错误模型

- 热路径返回 `Result<T>`；`ErrorCode` 分类：`kOk`、`kSystemError`（errno 映射）、`kInvalidArgument`、`kTimeout`、`kQueueFull`、`kConnectionClosed`、`kFrameTooLarge`、`kDecodeError`、`kProtocolError`、`kResourceExhausted`、`kShutdownInProgress`、`kPluginError`、`kUnsupported`。
- 错误传播策略：连接级错误 → 关闭连接并带 `ErrorCode` 原因进入 `on_close`；服务级错误（accept/资源）→ 指标 + 告警日志，不崩溃。
- 无异常穿越公开 API；`Result` 必须被检查（`[[nodiscard]]`）。

### 5.7 协议管线

```
bytes ─▶ Decoder ─▶ Message ─▶ [Middleware...] ─▶ Handler/Session ─▶ Message ─▶ Encoder ─▶ bytes
```

- 入站中间件顺序可配；任一环节返回错误 → `fire_error(code)` → 默认关闭连接（可配 `on_error` 拦截为业务响应）。
- 出站中间件逆序执行。
- `Session` 在管线末端提供：`request(msg, cb, timeout)` 与 `respond(msg)`，以 `request_id` 关联。

### 5.8 插件 ABI 策略

- C ABI：所有函数指针表带 `struct_size`；版本号 `NETIO_PLUGIN_ABI_VERSION = 1`。
- 允许跨边界传递的类型：POD 结构体、不透明句柄（`netio_handle_t`）、函数指针。
- 禁止跨边界：STL 容器、模板实例、异常、`std::string`（用 `(const char*, size_t)`）。
- 静态插件优先（编译期 `NETIO_REGISTER_PLUGIN`）；动态插件为可选能力（仅 `NETIO_ENABLE_DYN_PLUGIN` 时编译）。
- 插件契约测试 + `abi-compliance-checker` 防护破坏性变更。

---

## 6. 质量属性实现矩阵

| QAS | 目标 | 实现机制 | 验证 |
|---|---|---|---|
| QAS-01 性能 | P99<1ms, 高吞吐 | one-loop-per-thread、epoll、热路径零分配、writev、内联业务、定时器轮 | `bench_echo` 10 万连接压测 + 火焰图 |
| QAS-02 资源 | ≤4KiB/空闲连接 | 按需缓冲、内联小缓冲、对象池、空闲连接无定时器占用（惰性创建） | `soak_test` + RSS 采样 |
| QAS-03 可扩展 | 插件 ≤300 行 | Codec 窄接口 + Registry + 契约测试 | 示例协议插件评审 |
| QAS-04 可维护 | 无反向依赖 | 目录依赖规则 + `tools/dependency_check.py` | CI |
| QAS-05 可靠性 | 慢客户端隔离 | 写队列水位 + 背压策略 + 读侧暂停 + 独立连接状态 | `slow_client_test` |
| QAS-06 优雅关闭 | ≤5s 排空 | `Draining` 状态 + 排空定时器 + `graceful_shutdown(timeout)` | `graceful_shutdown_test` |
| QAS-07 可观测开销 | <1% CPU | 预注册指标句柄、原子计数、无标签运行时分配、采样 tracing | A/B 基准 |
| QAS-08 健壮性 | 0 崩溃 | `BufferView` 边界检查、ASAN/UBSAN + libFuzzer | CI Fuzz 冒烟 |
| QAS-09 可演进 | 传输后端可换 | `Poller`/`Transport` 抽象 + 契约测试矩阵 | epoll/io_uring 双跑 |
| QAS-10 二次开发 | 30 分钟上手 | `quickstart.md` + 150 行 echo 示例 + Builder API | 文档演练 |
| QAS-11 无泄漏 | 100 轮循环无增长 | RAII 句柄、`Connection` 引用计数、LSAN | `soak_test` |
| QAS-12 零分配 | 0 alloc/s | 池化 + 内联缓冲 + 预注册句柄 + 分配计数器断言 | `bench_echo` |

---

## 7. 配置模型（`netio::Config`）

| 键 | 默认 | 说明 | 热更新 |
|---|---|---|---|
| `server.workers` | `min(4, cores/2)` | IO 线程数 | 否 |
| `server.listen` | — | 监听地址（`ip:port` 或 `unix:path`） | 否 |
| `server.max_connections` | `200000` | 最大连接数 | 是 |
| `connection.idle_timeout_ms` | `0`(关) | 空闲超时 | 是 |
| `connection.read_high_watermark` | `256KiB` | 读侧高水位 | 是 |
| `connection.write_high_watermark` | `1MiB` | 写队列高水位 | 是 |
| `connection.write_low_watermark` | `256KiB` | 写队列低水位 | 是 |
| `connection.backpressure_policy` | `reject` | `reject/drop_oldest/throttle/close_slow` | 是 |
| `connection.close_slow_timeout_ms` | `5000` | CloseSlow 判定 | 是 |
| `connection.max_frame_size` | `16MiB` | 单帧上限 | 是 |
| `memory.pool_prealloc_blocks` | `0` | 预分配块数 | 否 |
| `memory.debug_pool` | `false` | 调试模式 | 否 |
| `threadpool.workers` | `cores` | 业务线程数 | 否 |
| `threadpool.queue_capacity` | `65536` | 有界任务队列 | 是 |
| `transport.backend` | `epoll` | `epoll/io_uring` | 否 |
| `obs.metrics.enabled` | `true` | 指标 | 是 |
| `obs.tracing.sample_rate` | `0.0` | 采样率 | 是 |
| `log.level` | `info` | 日志级别 | 是 |
| `shutdown.drain_timeout_ms` | `5000` | 优雅关闭排空超时 | 是 |

---

## 8. 构建、测试与 CI

### 8.1 CMake 预设
- `dev`（Debug, ASAN+UBSAN, `NETIO_ASSERT_ENABLED`）
- `tsan`（RelWithDebInfo, TSAN）
- `release`（-O2, LTO 可选, `NETIO_ASSERT_ENABLED=OFF`）
- `fuzz`（Clang, libFuzzer, fuzz targets）
- `bench`（-O3, `bench_echo` + `baseline.json` 对比）

### 8.2 测试分层
| 层 | 位置 | 内容 | 门禁 |
|---|---|---|---|
| 单元 | `tests/unit/` | Error/Result、Buffer/BufferView、BufferPool、TimerWheel、LengthFieldCodec、Config | 必需 |
| 集成 | `tests/integration/` | EventLoop+Acceptor+Connection 回显、背压、优雅关闭、多 loop | 必需 |
| 契约 | `tests/contract/` | Transport 契约（epoll/io_uring）、Codec 契约、Plugin ABI 契约 | 必需 |
| 故障 | `tests/fault/` | 慢客户端、连接风暴、半开连接、线程阻塞注入 | 必需 |
| Fuzz | `tests/fuzz/` | `fuzz_length_field_codec`、`fuzz_buffer`、`fuzz_pipeline` | 冒烟 60s |
| 浸泡 | `tests/soak/` | 连接建立-关闭循环、内存/句柄增长 | 发布前 |
| 基准 | `benchmarks/` | 吞吐/延迟/分配计数/资源占用 | 相对基线 >10% 失败 |

### 8.3 CI 流水线（每 PR）
1. `dependency_check.py`（依赖方向 + 禁止头）
2. `clang-format --dry-run` + `clang-tidy`（error 级别 0）
3. `dev` 预设：`unit + integration + contract`
4. `tsan` 预设：`unit + integration`（并发关键子集）
5. Fuzz 冒烟 60s（仅 nightly 与 release 分支）
6. `bench`：`bench_echo` 对比 `baseline.json`
7. `abi-compliance-checker`（相对上一发布 tag）
8. `gen_metrics.py`：验证指标句柄清单与代码一致

---

## 9. 迭代与里程碑

| 迭代 | 目标 | 对应任务 | 产出/验收 |
|---|---|---|---|
| 迭代 0 | 架构骨架与约束基线（约 1 周） | T001–T019 | 仓库骨架、接口契约头（本包 `contracts/` 落地到 `include/`）、依赖规则、ADR 模板、CI 骨架 |
| 迭代 1 | 风险原型（约 2–3 周） | T020–T059 | 10 万连接回显基准、慢客户端背压测试、优雅关闭测试、io_uring spike；产出基准报告与 ADR |
| 迭代 2 | 生产基线（约 2–3 周） | T060–T099 | 可观测性、插件 ABI、SDK、示例模板、CI 门禁、架构基线 v1 |
| 迭代 3 | 演进治理 | T100–T112 | 契约测试矩阵、浸泡测试、Fuzz 常态化、发布 v1.0、性能基线归档 |

每轮结束时必须回答：当前最大架构风险是什么？哪个质量属性场景最关键？本轮产出什么可验证的架构增量？

---

## 10. 内置指标清单（核心）

| 指标 | 类型 | 标签 |
|---|---|---|
| `netio_connections_current` | Gauge | `server` |
| `netio_connections_opened_total` | Counter | `server` |
| `netio_connections_closed_total` | Counter | `server,reason` |
| `netio_bytes_read_total` / `netio_bytes_written_total` | Counter | `server` |
| `netio_messages_in_total` / `netio_messages_out_total` | Counter | `server,protocol` |
| `netio_write_queue_bytes` | Gauge | `server` |
| `netio_write_queue_depth` | Gauge | `server` |
| `netio_backpressure_events_total` | Counter | `server,policy` |
| `netio_slow_client_events_total` | Counter | `server` |
| `netio_loop_latency_seconds` | Histogram | `loop` |
| `netio_loop_stall_total` | Counter | `loop` |
| `netio_timer_pending` | Gauge | — |
| `netio_decode_errors_total` | Counter | `server,reason` |
| `netio_errors_total` | Counter | `code` |
| `netio_threadpool_queue_depth` | Gauge | — |
| `netio_threadpool_rejected_total` | Counter | — |
| `netio_accept_errors_total` | Counter | `reason` |
| `netio_memory_buffer_pool_bytes` | Gauge | `class` |
| `netio_plugin_loaded` | Gauge | `plugin` |
| `netio_shutdown_duration_seconds` | Histogram | — |

---

## 11. 风险与缓解

| 风险 | 概率 | 影响 | 缓解 |
|---|---|---|---|
| 10 万连接下 P99 延迟不达标 | 中 | 高 | 迭代 1 前置风险原型；先验证 epoll + 零分配路径；预留连接分片（多 loop per port）与 CPU 亲和性 |
| 热路径隐蔽分配导致抖动 | 中 | 中 | 基准内嵌分配计数断言（QAS-12）；池化；CI 拦截 |
| io_uring 复杂度/内核差异 | 中 | 中 | 默认关闭；独立后端 + 契约测试；内核版本检测 + 降级 epoll |
| C ABI 插件边界被模板污染 | 中 | 中 | 头文件隔离 + 契约测试 + ABI 检查；模板仅源码集成 |
| 并发/生命周期竞态（跨线程 send + close） | 中 | 高 | TSAN 预设；`Connection` 句柄引用计数 + loop 串行化；状态机穷举单测 |
| 慢客户端耗尽内存 | 中 | 高 | 有界队列 + 水位 + 策略 + 指标 + `max_connections` |
| TLS 装饰器性能不确定 | 低 | 中 | 作为独立插件/示例，不进入核心；基准独立评估 |
| 团队 C++ 熟练度不足 | 未知 | 中 | 约束问卷第 14 项确认；迭代 0 代码规范 + 模板示例降低上手成本 |
| 需求约束变动（如要求 Windows/ABI 稳定） | 中 | 中 | 触发条件写入约束基线（v0.2）；变更走 ADR |

---

## 12. 待确认约束与触发条件（承接对话）

进入详细实现前需确认（编号与问卷一致）：
- P0：1 目标平台、2 运行环境、3 C++ 标准、4 容量指标、5 协议边界、6 二次开发方式、7 ABI、8 编程模型、9 背压策略、10 内存预算、11 可观测性、12 安全合规、13 CI 门禁、14 团队交付。
- P1：15 线程模型、16 传输后端、17 依赖策略、18 分发方式、19 高可用、20 非目标。

**触发条件（任一出现即写 ADR 并调整本方案）**：
| 触发 | 架构调整 |
|---|---|
| 要求百万连接 | 连接分片、更激进内存池、重估 fd/内存预算、io_uring 前置 |
| 要求跨编译器二进制插件 | 插件边界全面 C ABI，模板下沉内部 |
| 强协程需求 | 协程适配层独立迭代并验证生命周期/取消 |
| 要求 Windows/macOS | 传输抽象补全 IOCP/kqueue，纳入测试矩阵 |
| 强合规（等保/金融） | TLS/mTLS、审计日志、SBOM、依赖白名单前置 |
| 极低尾延迟 | 减少跨线程队列、NUMA/CPU 亲和性、评估无锁队列 |
| 开放第三方插件市场 | 插件版本化、沙箱/隔离、契约测试成为硬门禁 |

---

## 13. 宪法合规检查

| 条款 | 合规证据 |
|---|---|
| 第一条 可验证 NFR | 全部目标均绑定 QAS 与验证方式（`spec.md` §5） |
| 第二条 机制/策略分离 | 核心层无协议名；协议在 `protocol` 插件；依赖检查脚本 |
| 第三条 稳定/窄边界 | C ABI + 窄虚接口；依赖单向；`abi-compliance-checker` |
| 第四条 热路径零开销 | 无分配/无阻塞/无异常/无隐式拷贝/不隐藏锁（§5.3-5.4） |
| 第五条 背压与生命周期 | 有界队列、水位、策略、状态机（§5.2、§5.4） |
| 第六条 可观测性 | 预注册指标句柄、20 项内置指标（§10） |
| 第七条 兼容演进 | semver + C ABI 版本 + ADR 清单（§3 ADR 编号） |
| 第八条 测试即规格 | US/FR/QAS → 测试映射；CI 门禁（§8） |
| 第九条 度量驱动 | `benchmarks/baseline.json` + 适应度函数 |
| 第十条 简单优先 | 核心零依赖；io_uring 默认关；依赖白名单 |

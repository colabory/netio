# NetIO 功能规格（Specification）

- 特性编号：001-netio-core
- 版本：v1.1（约束基线 v0.2 已冻结，见 `constraints-v0.2.md`）
- 状态：生效（仅第 14 项“团队与交付”待确认，不阻塞实现）
- 输入来源：架构设计对话（过程模型 → C++ 网络框架需求 → 约束确认）

---

## 1. 概述

NetIO 是一个**高性能 C++ 网络编程框架**，定位为**生产级别的软件开发平台底座**，供业务团队在其上二次开发网络服务（自定义协议服务、网关、接入层、RPC 传输层等）。

**一句话价值**：让二次开发者只写协议与业务处理器，即可获得高并发、低延迟、可观测、可演进的网络运行时；框架核心不绑定任何具体协议或序列化方案。

### 1.1 目标

1. 单机承载 **10 万级长连接**，事件循环延迟 **P99 < 1ms**（小包为主）。
2. 二次开发者通过**协议插件 / 管线中间件 / 传输后端插件**扩展能力，**无需修改核心代码**。
3. 生产可用：内置背压、慢客户端隔离、优雅关闭、可观测性、错误模型、测试工具链。
4. 架构可演进：传输后端（epoll / io_uring）、编程模型（回调 / 协程）、协议族均可替换而不影响上层。

### 1.2 非目标（Non-Goals）

- NG-1：不追求“所有基准场景最快”，而是在性能与复杂度之间提供可配置平衡。
- NG-2：**不内置** HTTP/2、WebSocket、gRPC、RPC 路由等具体协议实现（示例插件除外）。
- NG-3：不把业务逻辑、业务编排、服务注册发现写入框架核心。
- NG-4：v1 默认不承诺跨编译器/跨版本的二进制 ABI 稳定（二进制插件走独立 C ABI，见 FR-011）。
- NG-5：v1 以 Linux 为首要平台；Windows（IOCP）/macOS（kqueue）仅保留抽象接口，不纳入 v1 验收。
- NG-6：不让二次开发者直接操作 epoll/fd/线程等底层细节。
- NG-7：不提供分布式能力（集群、一致性、服务网格）。

### 1.3 术语

| 术语 | 含义 |
|---|---|
| EventLoop | 单线程事件循环，驱动所有 IO 事件、定时器与跨线程投递任务 |
| Reactor | 运行在 EventLoop 之上的事件分发模型（one loop per thread） |
| Poller | IO 多路复用后端抽象（epoll / io_uring / kqueue / IOCP） |
| Transport | 传输抽象（连接建立/读写/关闭），TCP/TLS/自定义后端实现之 |
| Connection | 一条网络连接的运行时对象，拥有显式状态机与有界写队列 |
| Codec | 编解码器：字节流 ↔ 帧 ↔ 应用消息 |
| Pipeline | 连接上的中间件链（编解码、鉴权、限流、日志、指标） |
| Session | 应用层会话（连接之上的协议状态，如请求-响应匹配、心跳） |
| Backpressure | 背压：队列/水位触发的流控信号与策略（拒绝/丢弃/限流/断开） |
| Plugin | 通过 C ABI 或静态注册接入的扩展（协议/传输/导出器） |
| SDK | 面向二次开发者的 facade（NetServer / NetClient / Builder / 模板） |

---

## 2. 用户角色

| 角色 | 诉求 |
|---|---|
| 框架维护者 | 核心稳定、职责清晰、可测试、依赖规则可机检 |
| 二次开发者（业务 C++ 工程师） | 少写样板、扩展点清晰、错误语义明确、示例可直接改 |
| 平台/运维工程师 | 可观测、可优雅关闭、资源可控、配置可热更新 |
| 架构师/技术负责人 | 质量属性可度量、决策可追溯（ADR）、可演进 |

---

## 3. 用户故事与验收场景

### US-01（P1）作为二次开发者，我要用最少的代码启动一个高性能 TCP 服务

**验收场景**
- Given 引入 `netio::sdk`，When 用 `NetServer` 注册一个 `on_message` 回调并启动，Then 服务在指定端口监听，事件循环线程数与绑定地址来自配置，收到消息即回调。
- Given 服务运行中，When 注入 1 万并发连接 + 64B 回显，Then 消息零丢失，吞吐与延迟满足 QAS-01。
- Given 回调返回错误，When 处理完成，Then 错误不会导致进程崩溃，错误计数进入指标。

### US-02（P1）作为协议开发者，我要以插件方式接入自定义二进制协议，而无需改核心

**验收场景**
- Given 只实现 `Codec` 插件接口（解码器/编码器）并在管线中注册，When 客户端发送该协议帧（含粘包、半包、超大帧），Then 解码正确，粘包/半包/超长帧均可正确处理且超长帧触发错误策略（默认断开）。
- Given 新增一个协议插件，When 统计改动范围，Then 仅新增插件文件与注册代码，核心层 0 改动。
- Given 帧解析器，When 用 Fuzz 连续运行 60s（ASAN），Then 无崩溃、无越界、无未定义行为。

### US-03（P1）作为运维工程师，我要框架内置可观测性并支持标准导出

**验收场景**
- Given 服务运行，When 通过内置指标接口查询，Then 可获取：连接数、每连接读写队列深度、字节数、事件循环延迟直方图、错误码计数、线程负载。
- Given 导出器插件（Prometheus / OpenTelemetry）被加载，When 抓取 `/metrics` 或推送，Then 指标格式合法且与内置值一致。
- Given 开启采样 Tracing，When 请求跨线程投递到业务线程池，Then 上下文正确传播。
- Given 采集开启，When 与关闭对比 CPU 占用，Then 开销增量 < 1%（QAS-07）。

### US-04（P1）作为运维工程师，我要优雅关闭与慢客户端隔离

**验收场景**
- Given 服务收到 SIGTERM，When 触发优雅关闭，Then 停止 accept → 在排空超时内完成在途写 → 关闭剩余连接 → 指标归零 → 进程退出码 0。
- Given 某连接对端极慢（不读数据），When 写队列超过高水位，Then 触发配置的背压策略（Reject/Drop/Throttle/Close），其他连接 P99 不受影响。
- Given 客户端在连接打开后长期空闲，When 超过 idle 超时，Then 连接被关闭并计入 `connections_closed{reason=idle}`。

### US-05（P2）作为二次开发者，我要用模板化 Codec 与中间件快速组合业务管线

**验收场景**
- Given 定义 `struct MyMsg` 与 `TypedCodec<MyMsg>`，When 加入管线，Then 回调直接收到 `MyMsg`，模板路径无虚调用开销，且不跨越 ABI 边界。
- Given 中间件链（限流 → 鉴权 → 日志 → 指标），When 消息通过，Then 按注册顺序执行；中间件可短路返回响应。

### US-06（P2）作为平台工程师，我要选择编程模型与传输后端而不重写业务

**验收场景**
- Given 业务以回调编写，When 开启协程适配层，Then 可在同一连接处理器内用 `co_await` 读写而语义等价（回调 API 不变）。
- Given 内核支持 io_uring，When 启用 `io_uring` 后端并运行同一套契约测试与基准，Then 所有传输契约测试通过，基准收益被记录（是否默认启用按 ADR-0002 判定）。

### US-07（P2）作为二次开发者，我要在连接上有明确的错误模型与背压语义

**验收场景**
- Given 写队列已满，When 调用 `Connection::send()`，Then 返回 `Result<SendResult>` 且 `SendResult` 明确为 `Accepted / Buffered / Rejected(QueueFull)`，不含隐式阻塞；异步回调/通知在可写时触发。
- Given 任意错误，When 暴露给调用方，Then 只有 `ErrorCode` 枚举 + 可读消息，不抛异常穿越 API 边界。

### US-08（P3）作为客户端开发者，我要可复用的 NetClient 与重连策略

**验收场景**
- Given 创建 `NetClient` 并配置指数退避重连、心跳，When 服务端重启，Then 客户端在重连预算内自动重连并恢复会话回调。

---

## 4. 功能需求（Functional Requirements）

### FR-01 事件循环
- FR-01.1 `EventLoop` 提供：`run()` / `run_once()` / `stop()` / `in_loop_thread()` / `post()` / 跨线程 `invoke_sync()`（带超时）。
- FR-01.2 一个线程最多拥有一个 `EventLoop`；`EventLoopGroup` 负责多线程分发并支持负载均衡（轮询/最少连接数）。
- FR-01.3 定时器：支持一次性与周期定时器，回调在所属 loop 线程执行；支持 10 万级活跃定时器。

### FR-02 传输与接入
- FR-02.1 `Transport` 抽象：`listen` / `connect` / `read_some` / `write_some` / `shutdown` / `close` / 本地/对端地址。
- FR-02.2 v1 实现 `TcpTransport`（基于 `Poller`），并保留 `TlsTransport` 装饰器与 `IoUringTransport`（可选，默认关闭）的接口位置。
- FR-02.3 `Acceptor` 支持 `SO_REUSEPORT`、多 loop 分担 accept、accept 背压（fd 耗尽时暂停并告警）。
- FR-02.4 `Connector` 支持非阻塞 connect + 超时 + 重连策略钩子。

### FR-03 连接
- FR-03.1 `Connection` 显式状态机（Init → Connecting → Open → HalfClosed → Draining → Closed，见 `data-model.md`）。
- FR-03.2 线程安全 API：`send()` / `close()` / `shutdown()` 可从任意线程调用；内部投递到所属 loop。
- FR-03.3 连接元数据：`id()`（64 位单调）、`peer_addr()`、`local_addr()`、`user_context<T>()`（类型擦除的每连接上下文，可挂业务对象）。
- FR-03.4 生命周期钩子：`on_open` / `on_readable` / `on_writable` / `on_error` / `on_close`；保证 `on_close` 恰好一次。

### FR-04 缓冲与内存
- FR-04.1 读缓冲：按需分配的池化块；读事件触发时优先复用。
- FR-04.2 写队列：有界、分层块（4KiB/16KiB/64KiB class）、高/低水位；支持 `writev` 聚合写与可选择的大块零拷贝发送。
- FR-04.3 池：`BufferPool`（分尺寸等级）、`ObjectPool`（内部对象），可配置预分配；提供调试模式（哨兵/越界检测/禁用池化统计）。
- FR-04.4 每连接内存预算可配置（默认空闲连接稳态 ≤ 4KiB 用户态、活跃连接按水位上限）。

### FR-05 背压与慢客户端
- FR-05.1 写队列达到高水位：`send()` 返回 `Rejected`（Reject 策略）或进入排队（Buffered），并发出 `BackpressureSignal`。
- FR-05.2 读侧：单连接读缓冲/未消费消息超过高水位时暂停 `read`。
- FR-05.3 策略可配置：`Reject`（默认，显式拒绝）/ `DropOldest` / `Throttle`（降低读速）/ `CloseSlow`（超时未排空则断开）。
- FR-05.4 慢客户端判定与动作必须计入指标（`slow_client_events_total`）。

### FR-06 协议 / 编解码 / 管线
- FR-06.1 `Codec` 抽象：`Decoder::feed(BufferView) -> DecodeResult`（`NeedMore / Frame(Message) / Error`），`Encoder::encode(const Message&, BufferSink&)`。
- FR-06.2 内置参考实现：`LengthFieldCodec`（大端/小端、长度字段偏移/尺寸/长度包含头）、`LineCodec`；作为示例与测试载体。
- FR-06.3 `Pipeline`：连接上的双向中间件链（入站、出站），支持 `share` 跨连接共享处理器，顺序可配置，支持短路。
- FR-06.4 `Session`：请求-响应关联（`request_id`）、超时、心跳/空闲检测、有序回调（默认按连接串行）。
- FR-06.5 协议注册表：按 `name` 注册 codec 工厂，可通过配置选择。

### FR-07 并发与线程模型
- FR-07.1 IO 线程（EventLoop）与业务线程池分离；业务默认在 IO 线程内联执行，可显式投递到 `ThreadPool` / `Strand` 串行执行器。
- FR-07.2 `ThreadPool`：有界任务队列、`Reject` 背压回调、任务批量出队、可配置线程数与名称。
- FR-07.3 `Strand`：保证同一连接的任务串行执行且不阻塞 IO 线程（基于 loop 队列的分片调度）。
- FR-07.4 禁止业务阻塞 IO 线程：提供调试断言检测（在 loop 线程内检测阻塞系统调用/超时回调）。

### FR-08 客户端
- FR-08.1 `NetClient`：连接、断开、自动重连（指数退避 + 抖动）、心跳、请求-响应 Future 风格 API（可选协程适配）。
- FR-08.2 v1 提供回调风格 `send` + 完成回调；`co_await` 适配器为 P2 可选模块。

### FR-09 可观测性
- FR-09.1 指标接口：Counter / Gauge / Histogram，标签化（label）低开销实现（预注册句柄，热路径无字符串分配）。
- FR-09.2 核心内置指标清单（≥ 20 项，见 `plan.md` §10）。
- FR-09.3 导出器插件：Prometheus 文本格式（示例实现）；`/metrics` 管理端点由 SDK 提供（可选）。
- FR-09.4 日志：结构化（key-value），可接 `spdlog` 或自定义 sink；异步非阻塞；热路径仅记录采样/聚合。
- FR-09.5 Tracing：`TraceContext` 注入/提取点；跨线程投递自动传播。

### FR-10 配置与生命周期管理
- FR-10.1 配置来源优先级：代码默认 < 配置文件 < 环境变量 < 显式 API；支持热更新的字段限于限流阈值/日志级别/采样率等（不改绑定地址）。
- FR-10.2 `Server` 生命周期：`init → start → run/block → graceful_shutdown(timeout) → destroy`。
- FR-10.3 信号处理：SIGINT/SIGTERM 触发优雅关闭（SDK 层默认安装，可关闭）。

### FR-11 扩展点与插件 ABI
- FR-11.1 源码级扩展点（窄虚接口）：`Codec`、`Poller`、`Transport`、`Middleware`、`MetricsExporter`、`LogSink`、`ConfigSource`、`Scheduler`。
- FR-11.2 二进制插件 C ABI：`plugin.h` 定义 `netio_plugin_init(abi_version, host_api, host_size)`；插件导出 manifest（name/version/api_version/依赖）；通过 `dlopen` 可选加载；`host_api` 为函数指针表，按 `size` 兼容扩展。
- FR-11.3 插件契约测试套件：任何插件通过同一套契约测试方可宣布兼容（`tests/contract/`）。
- FR-11.4 模板扩展（`TypedCodec<T>` / `TypedHandler<T>`）仅在源码集成模式下可用，编译期组合，不跨 ABI。

### FR-12 SDK 与示例
- FR-12.1 `NetServer` / `NetClient` Builder 风格 API。
- FR-12.2 示例：`echo`（TCP）、`length_field_echo`（自定义协议插件）、`prometheus_exporter`（插件）、`coroutine_echo`（可选）、`bench_echo`。
- FR-12.3 生产模板：日志/配置/指标/优雅关闭/健康检查的最小可改模板。

---

## 5. 质量属性场景（Quality Attribute Scenarios）

| 编号 | 属性 | 场景（刺激 → 响应 → 度量） | 目标值 | 验证方式 |
|---|---|---|---|---|
| QAS-01 | 性能 | 16 核 Linux，100k 长连接，64B 回显，持续 10 分钟 → 吞吐与延迟 | 事件循环延迟 P99 < 1ms；吞吐以基线校准（基线目标 ≥ 1M msg/s） | `benchmarks/bench_echo`，CI 基准回归 |
| QAS-02 | 性能/资源 | 100k 空闲长连接稳态 → 用户态内存与 CPU | 每连接用户态 ≤ 4KiB；100k 总计 ≤ 1GiB（不含内核）；空闲 CPU < 1% | 压测 + `/proc/self/status` 采样 |
| QAS-03 | 可扩展性 | 新增一个二进制协议插件 → 改动范围 | 核心 0 改动；新增插件 ≤ 1 个头文件 + ≤ 300 行；示例通过契约测试 | 代码评审 + 契约测试 + 依赖检查 |
| QAS-04 | 可维护性 | 架构守护检查 → 依赖方向 | `core/net` 不依赖具体协议；无循环依赖 | CI 依赖检查脚本 |
| QAS-05 | 可靠性 | 1000 个慢客户端 + 100 个正常客户端并发 → 正常连接服务等级 | 正常连接 P99 不劣化 > 10%；慢客户端按策略处理并计数 | 故障注入测试（`tests/fault/slow_client_test`） |
| QAS-06 | 可靠性 | SIGTERM 时存在 5000 条在途写 → 优雅关闭 | 排空超时内完成 ≤ 5s；连接/内存/句柄指标归零 | 集成测试 `graceful_shutdown_test` |
| QAS-07 | 可观测性 | 开启核心指标采集 → 相对关闭的 CPU 开销 | 增量 < 1% | 基准 A/B 对比 |
| QAS-08 | 健壮性 | Fuzz 帧解析器与缓冲区 60s（ASAN/UBSAN） | 0 崩溃、0 越界、0 UB | CI Fuzz 冒烟 |
| QAS-09 | 可演进性 | 切换传输后端 epoll → io_uring → 运行同一套契约测试 | 契约测试 100% 通过；基准收益记录在案 | 契约测试矩阵 + 基准报告 |
| QAS-10 | 二次开发友好 | 新开发者按 `quickstart.md` 启动并跑通 echo 示例 | ≤ 30 分钟；示例 ≤ 150 行代码 | 文档评审 + 快速上手演练 |
| QAS-11 | 内存与泄漏 | 100k 连接建立-关闭循环 100 轮 → 内存与句柄 | 无持续增长（ASAN/LSAN 无泄漏；RSS 回到基线 ±5%） | 浸泡测试 `soak_test` |
| QAS-12 | 热路径效率 | 稳态回显 → 堆分配次数 | 每秒 0 次分配（连接建立/扩容除外） | 基准内嵌分配计数器断言 |

---

## 6. 成功指标（Success Criteria）

- SC-01：US-01～US-08 的验收场景全部由自动化测试覆盖并通过。
- SC-02：QAS-01～QAS-12 均有对应的测试/基准/脚本并纳入 CI 或发布前检查。
- SC-03：`specs/001-netio-core/tasks.md` 中 Phase 0-11 全部完成，Phase 12（发布）产出 v1.0 候选。
- SC-04：`io_uring` 后端可插拔验证完成（是否默认启用由 ADR-0002 依据数据决定）。
- SC-05：示例插件（自定义协议 + Prometheus 导出器）可作为二次开发模板使用。

---

## 7. 约束基线 v0.2（已按问卷建议值冻结）

约束已冻结为《架构约束与假设 v0.2》（见 `constraints-v0.2.md`）。以下为摘要；仅第 14 项“团队与交付”待确认，其余按建议值生效，变更需走 ADR：

| 编号 | 约束项 | 基线 v0.2（冻结值） |
|---|---|---|
| 1 | 目标平台 | Linux x86_64 / ARM64 |
| 2 | 运行环境 | 容器/K8s 为主 |
| 3 | C++ 标准/编译器 | C++17，GCC 12+ / Clang 15+ |
| 4 | 容量指标 | 10 万长连接、小包为主、P99 < 1ms |
| 5 | 协议边界 | 核心只做传输+事件；协议全部插件化 |
| 6 | 二次开发方式 | 源码集成优先 |
| 7 | ABI | 不承诺跨编译器 ABI；二进制插件走 C ABI |
| 8 | 编程模型 | 回调为主；协程可选（P2） |
| 9 | 背压策略 | 有界队列 + 可配置 Reject/Drop/Throttle/Close |
| 10 | 内存预算 | 原型阶段量化（暂定 ≤ 4KiB/空闲连接） |
| 11 | 可观测标准 | 指标接口 + 可插拔 Prometheus/OTel 导出器 |
| 12 | 安全合规 | TLS 可选装饰层；依赖白名单；SBOM |
| 13 | CI 门禁 | 基准+契约+Sanitizer+Fuzz 入 CI；破坏性变更走 ADR |
| 14 | 交付团队 | 待确认 |
| 15-20 | 线程模型/传输后端/依赖/分发/高可用/非目标 | 接受 `plan.md` 中建议 |

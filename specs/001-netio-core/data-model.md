# NetIO 数据模型（Data Model）

- 特性编号：001-netio-core
- 对应规格：`spec.md`，技术方案：`plan.md`

---

## 1. 核心实体总览

```
EventLoopGroup 1 ──* EventLoop 1 ──1 Poller
                            │
                            ├──* Timer (owned)
                            ├──* Channel ──1 Transport ──1 Connection ──1 Pipeline ──* Middleware
                            │                                             │
                            │                                             ├──1 Session
                            │                                             ├──1 写队列(WriteQueue)
                            │                                             └──1 用户上下文
                            ├── Acceptor ──* (accept)
                            └── PendingFunctors

MetricsRegistry 1 ──* MetricHandle
ThreadPool 1 ──* Task(有界队列)
PluginRegistry 1 ──* Plugin(manifest + entry)
Config (值树; 订阅者热更新)
```

---

## 2. 实体定义

### 2.1 Connection

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | `uint64_t` | 进程内单调递增（启动时从随机偏移开始防猜测） |
| `state` | `ConnectionState` | 显式状态机（见 §4） |
| `fd` | `int` | 所属 `Transport` 持有（RAII） |
| `loop` | `EventLoop*` | 所属事件循环（不可变，连接绑定） |
| `transport` | `std::unique_ptr<Transport>` | TCP / TLS / io_uring |
| `channel` | `Channel*` | 注册在 loop 上的事件通道 |
| `write_queue` | `WriteQueue` | 有界、分块、含水位与策略状态 |
| `pipeline` | `Pipeline` | 中间件链（可 `share`） |
| `session` | `std::unique_ptr<Session>` | 协议会话（可选） |
| `timers` | `std::vector<TimerId>` | idle / connect / close-slow 定时器（惰性创建） |
| `metrics` | `MetricHandles` | 预注册指标句柄（构造时绑定，运行期零查找） |
| `user_ctx` | `UserContext` | `std::any`/类型擦除指针；仅 loop 线程访问 |
| `trace` | `TraceContext` | trace_id/span_id |
| `refcount` | `std::atomic<uint32_t>` | 跨线程投递句柄的引用计数 |
| `closed_once` | 标志 | 保证 `on_close` 恰好一次 |

**不变量**
1. 状态转移与管线事件只在 `loop` 线程执行。
2. `send()` 可在任意线程调用；跨线程时拷贝/持有句柄后 `loop->post`。
3. `on_close(reason)` 恰好调用一次，且在 `release()` 前。
4. 进入 `CLOSED` 后所有定时器取消、`Channel` 移除、写队列缓冲归还池、引用计数归零。

### 2.2 ConnectionState

| 状态 | 含义 | 允许转移 |
|---|---|---|
| `INIT` | 对象创建，尚未绑定 fd | `CONNECTING`（client）/ `OPEN`（accept 后） |
| `CONNECTING` | 非阻塞 connect 进行中 | `OPEN` / `CLOSED`（错误/超时） |
| `OPEN` | 正常读写 | `HALF_CLOSED` / `DRAINING` / `CLOSED` |
| `HALF_CLOSED` | 一端关闭写方向（收到/发出 FIN） | `CLOSED`（对端关闭或超时） |
| `DRAINING` | 优雅关闭：停止读/或停止收新消息，排空写队列 | `CLOSED`（排空完成或排空超时） |
| `CLOSED` | 终止状态 | — |

### 2.3 Buffer / BufferView / BufferPool

- `Buffer`：`{ char* data; size_t size; size_t capacity; uint32_t class_id; }`；含 256B 内联区；`readable()`/`writable()`/`consume()`/`reserve()`。
- `BufferView`：非拥有只读切片（`data`, `size`），`consume(n)` 返回新视图；不存储所有权。
- `BufferPool`：
  - 尺寸等级：`[1KiB, 4KiB, 16KiB, 64KiB]`；`class_id = 0..3`；小于 256B 走内联区不走池。
  - 每线程缓存（TCache）容量可配；全局池有高水位（默认 `memory.pool_high_watermark`）；超过则直接 `::operator new` 并在 `free` 时归还，不缓存。
  - 指标：`netio_memory_buffer_pool_bytes{class}`、`netio_buffer_pool_hits_total`/`misses_total`。
  - 调试模式：哨兵字节、越界检查、延迟归还检测、分配位置记录。

### 2.4 WriteQueue

| 字段 | 类型 | 说明 |
|---|---|---|
| `chunks` | `std::deque<BufChunk>` 或侵入式链表 | 队首消费偏移，避免 memmove |
| `bytes` | `size_t` | 已入队未写出字节数 |
| `high_watermark` / `low_watermark` | `size_t` | 默认 1MiB / 256KiB |
| `policy` | `BackpressurePolicy` | `Reject / DropOldest / Throttle / CloseSlow` |
| `slow_timer_id` | `TimerId` | CloseSlow 计时，可选 |
| `drain_waiters` | 小队列（≤ N） | 可读时回调（`send` 的 Buffered 通知） |

### 2.5 EventLoop / Channel / Poller

- `EventLoop`：`poller_`、`wakeup_fd_`（eventfd）、`pending_functors_`（MPMC 有界队列 + 合并唤醒）、`timer_scheduler_`、`thread_id_`、`quit_`、`iterations_`、`latency_histogram_`。
- `Channel`：`fd`、`events`（interest）、`revents`（ready）、`read_cb/write_cb/error_cb/close_cb`；`tie_` 防销毁竞态（`shared_ptr` 可选）。
- `Poller` 接口：`add/mod/del/wait(timeout_ms) -> Span<Event> / wakeup(fd)`。

### 2.6 Timer

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | `uint64_t` | 单调 id，取消 O(1) 标记 |
| `deadline` | `SteadyTimePoint` | 到期时间 |
| `interval` | `Duration` | 0 为一次性；>0 为周期 |
| `cb` | `std::function<void()>` | loop 线程执行 |
| `cancelled` | 标志 | 惰性删除 |

### 2.7 Codec / Message / DecodeResult

- `Message`：不透明类型（`MessageBase`），应用自定义派生；框架只要求可移动。管线内传递 `std::unique_ptr<MessageBase>` 或 `MessagePtr`。
- `DecodeResult`：`enum class Status { kNeedMore, kFrame, kError, kFatal }` + `MessagePtr` / `ErrorCode`。
- 解码器约束：一次 `feed` 可产出 0..N 帧（内部循环），不要求调用方反复调用；达到 `max_frame_size` 返回 `kFatal`（默认断开）。
- `LengthFieldCodecConfig`：`length_offset`、`length_size`(1/2/4/8)、`byte_order`(big/little)、`length_adjustment`（长度字段值 + adjustment = 帧总长）、`max_frame_size`。

### 2.8 Session

| 字段 | 说明 |
|---|---|
| `next_request_id` | 每连接单调，0 保留 |
| `pending` | `request_id → {callback, deadline, timer_id}` 映射（有界，如 1024） |
| `idle_timer` / `heartbeat_timer` | 惰性创建 |
| `serial_queue` | 保证同一连接回调串行（默认在 loop 线程内联即天然串行） |

### 2.9 ThreadPool / Strand / Executor

- `Task`：`std::function<void()>` + 可选 `TraceContext`（继承）；`Executor` 抽象：`execute(Task)`。
- `ThreadPool`：有界 MPMC 队列容量 `threadpool.queue_capacity`；满时 `submit` 返回 `kQueueFull`（调用方决定背压）。
- `Strand`：`{ queue, scheduled_flag, loop* }`；drain 每次最多处理 `K=32` 个任务。

### 2.10 Metrics

- `Counter`：`inc(uint64_t n=1)`（`memory_order_relaxed`）
- `Gauge`：`add/delta/set`（原子）
- `Histogram`：固定桶（延迟桶：10µs, 25µs, 50µs, 100µs, 250µs, 500µs, 1ms, 2.5ms, 5ms, 10ms, 50ms, +Inf），原子计数数组。
- `MetricHandle`：注册时返回的不透明句柄，标签固定，运行期无分配。

### 2.11 Plugin

| 字段 | 说明 |
|---|---|
| `abi_version` | `uint32_t`，与主机匹配 |
| `name` / `version` / `vendor` | 字符串（C 字符指针 + 长度） |
| `capabilities` | 位掩码：CODEC/TRANSPORT/EXPORTER/LOG_SINK/CONFIG |
| `init` / `shutdown` | 函数指针（见 `contracts/plugin.h`） |
| `required_host_api` | `host_api_size`（向前兼容） |

### 2.12 Config

- 键值树（段.键，点分），值类型：`int64 / double / bool / string / duration_ms`。
- 读取：`config.get<int>("server.workers").value_or(4)`。
- 热更新：`config.watch("connection.write_high_watermark", cb)`；热更新仅对白名单键生效，回调在初始化线程触发。
- 优先级：默认 < 文件 < 环境变量 < API。

---

## 3. 每连接内存核算（目标：空闲 ≤ 4KiB 用户态）

| 项 | 空闲连接（无流量） | 活跃连接（稳态） |
|---|---|---|
| `Connection` 对象 + 句柄（含 `Buffer` 内联 256B 区） | ~1.0–1.5 KiB | 同左 |
| `Channel` / poller 注册项 | ~64 B | ~64 B |
| `Pipeline` / `Middleware` 共享（`share`） | 分摊 ~16 B | 同 |
| 读缓冲（按需，仅可读时取 1 块） | 0 | ≤ 1KiB（小包）~ 最高 `read_high_watermark` |
| 写队列块（仅发送时） | 0 | ≤ `write_high_watermark` |
| 定时器（惰性创建） | 0（未启用 idle 时） | 每项 ~48 B |
| 指标句柄（预注册，全局共享） | 0（句柄指针指向全局对象，8B 引用） | 同 |
| **合计（目标）** | **≤ 4 KiB** | 受水位上限约束 |

> 数值在迭代 1 风险原型中用 `sizeof` 静态断言 + RSS 采样校准（QAS-02）。

---

## 4. 连接状态机（详细转移）

| 当前状态 | 事件 | 动作 | 下一状态 |
|---|---|---|---|
| INIT | `accept()` 完成 | 注册 channel(EPOLLIN)、fire_open | OPEN |
| INIT | `connect()` 发起 | 非阻塞 connect、注册 EPOLLOUT、启动 connect 超时定时器 | CONNECTING |
| CONNECTING | 可写且 SO_ERROR==0 | 取消超时、fire_open | OPEN |
| CONNECTING | 错误/超时 | fire_error → fire_closed | CLOSED |
| OPEN | 收到对端 FIN | 读完成剩余数据 → 停止读 → fire_eof | HALF_CLOSED |
| OPEN | 本地 `shutdown(Write)` | 发送剩余数据 → 发送 FIN | HALF_CLOSED |
| OPEN | 对端 RST/错误 | fire_error → fire_closed | CLOSED |
| OPEN | `close()` 或服务优雅关闭 | 停止读、进入排空（若写队列非空）或直接关闭 | DRAINING |
| OPEN | 写队列满 + `CloseSlow` 计时到期 | 强制关闭 | CLOSED |
| HALF_CLOSED | 两端均关闭 / 超时 | 关闭 fd | CLOSED |
| DRAINING | 写队列清空 | 发送 FIN | HALF_CLOSED（随后对端确认 → CLOSED） |
| DRAINING | 排空超时 | 强制关闭 | CLOSED |
| CLOSED | 任意 | 无 | CLOSED |

**错误原因枚举 `CloseReason`**：`kPeerClosed`、`kLocalClose`、`kError`、`kIdleTimeout`、`kConnectTimeout`、`kSlowClient`、`kDecodeError`、`kFrameTooLarge`、`kBackpressureReject`、`kShutdown`、`kServerStop`、`kResourceExhausted`。

---

## 5. 错误码分类（`netio::ErrorCode`）

| 分类 | 取值示例 | 处理建议 |
|---|---|---|
| 成功 | `kOk` | — |
| 系统 | `kSystemError`（附 errno） | 检查 errno / 日志 |
| 参数 | `kInvalidArgument` | 调用方 bug |
| 状态 | `kConnectionClosed`、`kShutdownInProgress`、`kNotRunning` | 调用方判断 |
| 流控 | `kQueueFull`、`kResourceExhausted` | 施加背压/重试/拒绝 |
| 时间 | `kTimeout` | 重试或上报 |
| 协议 | `kDecodeError`、`kFrameTooLarge`、`kProtocolError` | 关闭连接或协议响应 |
| 扩展 | `kPluginError`、`kUnsupported`、`kAbiMismatch` | 停止加载/降级 |

---

## 6. 配置文件示例（`netio.yaml` / TOML 均可，按 key 名一致）

```toml
[server]
workers = 4
listen = "0.0.0.0:9000"
max_connections = 200000

[connection]
idle_timeout_ms = 60000
read_high_watermark = 262144
write_high_watermark = 1048576
write_low_watermark = 262144
backpressure_policy = "reject"     # reject | drop_oldest | throttle | close_slow
close_slow_timeout_ms = 5000
max_frame_size = 16777216

[memory]
pool_prealloc_blocks = 0
debug_pool = false

[threadpool]
workers = 8
queue_capacity = 65536

[transport]
backend = "epoll"                  # epoll | io_uring

[protocol]
name = "length_field"

[obs]
metrics_enabled = true
tracing_sample_rate = 0.01

[log]
level = "info"

[shutdown]
drain_timeout_ms = 5000
```

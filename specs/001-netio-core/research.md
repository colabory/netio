# NetIO 架构决策记录（Research / ADRs）

> 本文件是 `docs/adr/` 的初始合集。每条决策格式：背景 → 决策 → 备选 → 后果。

---

## ADR-0001 语言标准：C++17 为主

- **背景**：需要 `std::optional`、`std::string_view`、结构化绑定、`if constexpr`，同时保证 GCC/Clang 主流版本可编译。
- **决策**：核心与公开 API 使用 C++17；协程适配层（`sdk/coroutine`）单独目标，使用 C++20 且可选编译。
- **备选**：C++20 全局（协程/概念更顺手，但部分嵌入式/旧工具链受限）；C++14（缺 string_view，需要自研）。
- **后果**：协程体验为可选；核心头文件不得包含 C++20-only 语法。CI 矩阵验证 GCC 12+ / Clang 15+ 的 C++17 模式。

## ADR-0002 IO 多路复用：默认 epoll，io_uring 可选后端

- **背景**：Linux 上 epoll 成熟稳定；io_uring 在高吞吐/低系统调用开销上有潜力，但内核版本差异、复杂度与可调试性更高。
- **决策**：`Poller`/`Transport` 抽象；默认 `EpollPoller`；`IoUringPoller` 作为可选传输后端，默认关闭，在满足“内核 ≥ 5.15 且基准收益 > 10%”时经数据评审后启用。
- **备选**：io_uring 优先（风险高，调试难）；直接使用 libevent/libuv（失去控制力，违背“底座”定位）。
- **后果**：两条后端需通过同一契约测试矩阵（QAS-09）；io_uring 引入新线程/资源模型时需独立 ADR。
- **实测与决策更新（2026-12-23，T091）**：`IoUringPoller` 以就绪复用 `Poller` 后端落地（原生 `io_uring_setup/enter` + `POLL_ADD`/`ASYNC_CANCEL` + eventfd 唤醒 + timerfd 超时；无 liburing 依赖），与 `EpollPoller` 共用 Poller 契约测试并全通过（`unit.io_uring_poller`，含 EventLoop 集成）；`bench_io_uring`（WSL 内核 6.6.87，Release）：空 loop pingpong 4.28M → **10.15M iter/s（+137%）**（非阻塞 Wait 读共享 CQ 环零系统调用），单 loop TCP 回显 1.75M → **1.06M msgs/s（-39%）**（就绪型单次 POLL_ADD 每批事件需重装 SQE + `io_uring_enter`，无多 shot poll）。**结论**：真实网络负载未取得 >10% 收益，**默认保持 `EpollPoller`**，io_uring 作为可选后端保留（默认关闭，启用需按本 ADR 条件重新评审）；后续若改进（多 shot poll / 原生 SQE 读写 / 批量化重装）需重新基准对比；`NetServer` 尚未暴露后端选择配置（通过注入 `EventLoop` 使用）。

## ADR-0003 线程模型：IO 线程与业务线程池分离

- **背景**：业务回调若阻塞会拖垮同 loop 上所有连接。
- **决策**：默认“连接处理器内联在 IO 线程”（低延迟），业务可显式投递到 `ThreadPool` 或 `Strand`；禁止在 IO 线程做阻塞调用，Debug 下检测 stall 并告警。IO 线程数默认 `min(4, cores/2)`，业务线程默认 `cores`。
- **备选**：全线程池处理（延迟高）；单线程 Reactor（简单但扩展差）；actor 模型（模型干净但学习成本高）。
- **后果**：提供 `Strand` 保证串行语义；跨线程 `send` 需要句柄引用计数与投递，TSAN 必须覆盖。

## ADR-0004 定时器：分层时间轮 + 最小堆兜底 + timerfd

- **背景**：10 万连接 × 每连接 2~4 个定时器（idle/超时/心跳）需要 O(1) 摊销与低抖动。
- **决策**：长周期定时器用 5 层 × 64 槽分层时间轮；近端/少量定时器用最小堆；`timerfd` 计算下一次到期；取消为惰性 O(1)。
- **备选**：纯最小堆（O(log n) 插入，100 万级定时器时有压力）；纯时间轮（短周期精度差）。
- **后果**：`TimerScheduler` 接口统一；单测覆盖时间轮跨度、回绕与取消。
- **实测与实现更新（2026-12-23，T022）**：`TimerWheel`（5×64 分层时间轮，槽宽 1/64/4096/262144/16777216 ms，覆盖约 12.4 天；最小堆兜底近端/同毫秒/超跨度条目；惰性取消 O(1)；事件驱动级联）与 `TimerScheduler` 共用契约测试并逐事件对拍；`bench_timer --impl compare` 100k：add 8.51M → 19.01M/s（+123%）、pop 3.06M → 3.21M/s（+4.8%）、total +22.5%。**决策**：EventLoop 默认仍用最小堆 `TimerScheduler`（零回归；100k 规模满足需求），`TimerWheel` 作为同契约替代实现提供；仍以 `Poller::Wait` 超时实现下一次到期唤醒（等价 timerfd，不单独引入 timerfd 以兼容 FakeClock/MockPoller 测试）。

## ADR-0005 内存：分尺寸缓冲区池 + 对象池 + 按需分配

- **背景**：热路径 malloc 造成抖动，而空闲连接又不能预分配大缓冲。
- **决策**：`BufferPool` 按 1KiB/4KiB/16KiB/64KiB 分级 + 每线程缓存；`ObjectPool` 用于内部节点；每连接首次读时按需取块，空闲连接只保有内联 256B 小缓冲；调试模式支持哨兵/越界检测/禁用池化统计。
- **备选**：每连接固定大缓冲（内存爆炸）；slab 分配器（复杂度高）；jemalloc/tcmalloc 全局依赖（依赖与可移植性考虑）。
- **后果**：需维护内存核算测试（QAS-02/QAS-11）与分配计数器（QAS-12）。

## ADR-0006 背压：有界队列 + 高低水位 + 可配置策略

- **背景**：慢客户端必须可预测地被隔离，不能拖垮服务。
- **决策**：写队列有界，高水位触发策略：`Reject`（默认，返回 `Rejected(QueueFull)`）/`DropOldest`/`Throttle`/`CloseSlow`；读侧超水位暂停 `EPOLLIN`；所有事件计入指标。
- **备选**：无界队列（OOM 风险）；隐式阻塞写（违背热路径原则）；自动扩容（不可控）。
- **后果**：`send()` 返回显式 `SendResult`；API 文档必须写明策略语义；故障注入测试覆盖。

## ADR-0007 扩展：源码窄虚接口 + 模板内部 + C ABI 二进制插件

- **背景**：二次开发既要好用（模板）又要稳定（ABI 边界）。
- **决策**：公开扩展点为窄虚接口（`Codec`/`Poller`/`Transport`/`Middleware`/`MetricsExporter` 等）；模板仅作源码集成（`TypedCodec<T>`）；二进制插件走版本化 C ABI（`contracts/plugin.h`），结构体带 `size`，禁止 STL/模板/异常穿越边界。
- **备选**：纯虚接口（ABI 受编译器影响，二进制插件不稳定）；纯 C API（可用性差）；纯模板 header-only（编译时间与二进制体积爆炸）。
- **后果**：维护契约测试 + ABI 检查；动态加载为可选项（`NETIO_ENABLE_DYN_PLUGIN`）。

## ADR-0008 编程模型：回调为主，协程可选

- **背景**：回调是通用底座；协程可提升可读性但引入 C++20 依赖与生命周期/取消语义复杂度。
- **决策**：核心 API 为回调风格；协程适配层放 `sdk/coroutine`（独立编译开关），复用同一 `Connection`/`Session` 语义。
- **备选**：协程优先（依赖编译器与复杂度）；Future/Promise 链（状态管理复杂）。
- **后果**：协程层需单独验证取消/超时/跨线程生命周期；不作为 v1 硬性需求（US-06，P2）。

## ADR-0009 错误模型：Result/ErrorCode，热路径无异常

- **背景**：异常穿越 API 边界难以在 C ABI 插件中处理，且热路径异常开销与不可预测性。
- **决策**：`ErrorCode` 枚举 + `Result<T>`（`[[nodiscard]]`）；系统错误映射 errno；连接级错误走 `on_close(reason)`；热路径不抛异常。
- **备选**：异常传播（C ABI 无法承载）；纯错误码返回值（易被忽略，缺类型安全）。
- **后果**：调用方必须显式处理 `Result`；`Result` 小对象优化（`T` 与 `Error` 的 variant 风格存储）。

## ADR-0010 构建与依赖：CMake + 零依赖核心

- **背景**：需要可移植构建与最小供应链风险。
- **决策**：CMake ≥ 3.24 + Presets；核心零第三方依赖；`fmt`/`spdlog` 可选（通过 `NETIO_WITH_FMT`/`NETIO_WITH_SPDLOG` 开关）；包管理与分发支持 Conan/vcpkg/CMake package（P2）。
- **备选**：Bazel（团队熟悉度不确定）；Makefile（维护成本高）。
- **后果**：日志与格式化在核心内提供轻量 std 实现作为默认。

## ADR-0011 测试栈：GTest + Benchmark + libFuzzer + Sanitizers

- **背景**：规格要求每条 FR/QAS 可验证，且并发/解析类代码必须有健壮性验证。
- **决策**：单元/集成/契约/故障测试用 GTest；基准用 Google Benchmark 并维护 `baseline.json`；`tests/fuzz` 用 libFuzzer；CI 跑 ASAN/UBSAN 与 TSAN；浸泡测试独立脚本。
- **备选**：Catch2（可接受）；自研测试框架（无必要）。
- **后果**：CI 时间增加，通过预设分层（PR 跑核心子集，nightly 跑 Fuzz/浸泡）。

## ADR-0012 可观测性：预注册指标句柄 + 可插拔导出器

- **背景**：指标采集必须在热路径零分配且 <1% CPU，同时支持标准导出。
- **决策**：自研轻量 `MetricsRegistry`，指标在初始化时注册为句柄（`Counter*` 等），热路径只做原子操作；导出器为插件（Prometheus 文本格式示例；OpenTelemetry 由导出器插件实现）；Tracing 提供上下文注入/传播钩子。
- **备选**：直接依赖 Prometheus C++ client（热路径开销与依赖不受控）；OpenTelemetry SDK 直连（重依赖）。
- **后果**：需 `tools/gen_metrics.py` 保持指标清单与代码一致；导出器契约测试。

---

## 待补充研究项（实现期验证）

1. 100k 连接下 `epoll_wait` 事件数组大小与批处理阈值对 P99 的影响（基准实验）。
2. io_uring 后端在 5.15 / 6.x 内核下的收益与资源占用对比。
3. `writev` 聚合上限（当前 64 iovec）与发送队列块大小的调优。
4. 时间轮层数与槽数的参数化（覆盖 10 万定时器 × 30 分钟跨度）。
5. 每连接内联缓冲 256B 与 512B 的取舍（内存 vs 分配次数）。
6. 协程适配层对 GCC 12 `-fcoroutines` 的兼容性与取消语义设计。

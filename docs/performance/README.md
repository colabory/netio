# NetIO 性能记录（T107）

环境：WSL2 Ubuntu 24.04，g++ 13.3，Release 预设（`NETIO_ENABLE_ASSERTS=OFF`，无 sanitizer），回环（127.0.0.1），14 逻辑核。
基线文件：`benchmarks/baseline.json`（由 `tools/bench_compare.py` 用于 >10% 回退判定）。
以下为 **2026-12-22 批次**（Batch 2 性能补齐：T094 / T050 剩余 / BufferPool 接入 UDP 载荷 / WriteQueue 块复用）实测数据，并含 **2026-12-23 T091 epoll vs io_uring 对比** 与 **T095 10 万连接长时 soak**。

## 实测数据（v0.1.0 基线）

### 核心基准

| 基准 | 参数 | 结果 | 说明 |
|---|---|---|---|
| `bench_echo`（T050） | 16 连接 × 64B × 2s | **351,522 msg/s · 22.80 MB/s** | 单线程非阻塞客户端回环，含 LengthField 编解码与回显往返 |
| `bench_echo` 单连接 | 1 连接 × 64B × 2s | **79,615 msg/s · 5.16 MB/s** | 与 `bench_tls` 单连接吞吐对照的拓扑参照 |
| `bench_echo --latency 1`（T050 剩余） | 1 连接 × 64B 顺序 RTT，2s | **115,951 样本：avg 17.2µs · P50 10.5µs · P99 64.3µs · P999 259.4µs · 57.8k req/s** | 逐帧请求-响应延迟分布（客户端紧循环轮询，含 LengthField 编解码与服务端调度） |
| `bench_echo --metrics` A/B（QAS-07） | 16 连接 × 64B × 3s × 5 对交替 | off 中位 378,032 / on 中位 368,984 → **+2.39%**；最优 off 390,766 / on 392,560 → **-0.46%** | 运行间噪声 ±8%（WSL2 共享宿主），指标开销处于噪声内、无系统性退化；此前后批次单对测量为 0.44% |
| `bench_threadpool`（T058） | 4 worker × 200k 任务 | **4,155,400 tasks/s** | 有界队列（65536）提交并完成全部任务 |
| `bench_timer`（T022/T093） | 100k 定时器 | **add 9.88M/s · pop 4.57M/s · total 3.12M/s** | 确定性伪随机截止时间（避免最坏插入序），最小堆实现（历史值；基准对比见下） |
| `bench_timer --impl compare`（T022） | 100k 定时器 × 5 次中位 | heap add 8.51M/s → **wheel 19.01M/s（+123%）**；pop 3.06M → 3.21M/s（+4.8%）；total 2.24M → **2.74M/s（+22.5%）** | `TimerWheel`（5×64 分层时间轮 + 最小堆兜底）：O(1) 分桶插入显著快于 O(log n) 堆插入；弹出阶段两者均受 10 万回调收集/分配主导，差异在噪声内；与最小堆同契约（`unit.timer_wheel` 含逐事件对拍） |
| `bench_loop_pingpong`（T026） | 200k 次 Post→RunOnce | **5,781,710 iter/s · avg 173 ns** | 单线程空任务往返（含一次 `epoll_wait(0)`） |
| `bench_memory`（T088） | 10,000 空闲连接 | **1,625 B/连接**（RSS 3,712→19,584 KiB） | 用户态增量，含同进程客户端 Socket 对象；**较前批 2,058 B 下降约 21%**（WriteQueue 改为无空分配 vector）；满足 ≤4KiB/连接（QAS-02） |
| `bench_memory --spread-sources 1`（T050/T095 规模） | 100,000 空闲连接 | **accepted=100,000 · 1,641 B/连接**（RSS 3,712→163,948 KiB） | 每个客户端绑定独立回环源 IP（127.x.y.z）绕过临时端口上限；见下方边界说明 |
| `bench_metrics_overhead`（T063） | 空迭代 A/B（指标开/关） | off 6.10M/s · on 5.19M/s → **15.0%**（绝对 ≈29 ns/迭代） | 每轮空的 loop 迭代固定成本；`TraceSampler::ShouldSample` ≈6.6 ns/次 |

### 背压策略对比（T094，`bench_backpressure`）

WriteQueue 层（200,000 帧 × 4KiB，高水位 1MiB / 低水位 256KiB，每 64 帧模拟消费 64KiB 的慢读者）：

| 策略 | accepted | rejected | dropped | 队列峰值 | 入队吞吐 | 语义 |
|---|---|---|---|---|---|---|
| `reject` | 50,240 | 149,760 | 0 | 1,048,576 B（≤hwm） | **42.7M pushes/s** | 超水位即拒绝（零拷贝最快路径，返回 `kRejected`） |
| `drop_oldest` | 200,000 | 0 | 613,416,960 B | 1,048,576 B（≤hwm） | **13.3M pushes/s** | 丢最旧块腾空间，峰值严格受 hwm 约束；丢块进入回收缓存复用 |
| `throttle` | 200,000 | 0 | 0 | 586 MiB（无上限） | 0.87–0.95M pushes/s | 写队列本身不限制；由 Connection 暂停读（读侧背压） |
| `close_slow` | 200,000 | 0 | 0 | 586 MiB（无上限） | 0.87–0.95M pushes/s | 写队列本身不限制；由 Connection 启动排空计时超时断开 |

Connection 级慢读者（回环 TCP，对端不读；每次尝试发送 4096 × 4KiB；hwm 1MiB，`close_slow_timeout=50ms`）：

| 策略 | 结果 |
|---|---|
| `reject` | 第 899 帧被拒（`rejected=1`），队列峰值 1,048,448 B ≤ hwm，连接保持 open；`netio_backpressure_events_total{policy="reject"}` 计数 1 |
| `drop_oldest` | 队列峰值恒定 1,048,576 B（=hwm），旧数据被丢弃，连接保持 open；背压事件计数 1 |
| `throttle` | 写侧持续接受全部 4096 帧，队列峰值 14.1 MiB（**写侧不设上限**）；`throttle` 仅暂停读——单向写测试无入站流可观察；**应用必须自行限速**（如按 `WriteQueueBytes()` 控节奏或改用 CloseSlow/Reject） |
| `close_slow` | 8.6ms 触达 hwm，随后约 +50ms（总计 **59.1ms**）以 `CloseReason::kSlowClient` 关闭连接，队列清空；背压事件计数 1 |

调参建议：高吞吐小帧默认 **Reject**；允许丢旧数据的实时流用 **DropOldest**；长连接推送且可接受读侧节流用 **Throttle**（须配合应用侧写限速）；防慢客户端内存膨胀用 **CloseSlow**（`close_slow_timeout` 对齐业务容忍度）。参数可用 `bench_backpressure --high-watermark/--low-watermark/--close-slow-ms` 扫描。

### 协议编解码（`bench_protocol_codec`，100k 迭代，Release）

解码路径为握手/初始化后的稳态连续解码（每帧直接 `Feed`，不逐帧 `Reset`），并带首次结果正确性校验。

| 用例 | 线缆字节 | ns/op | ops/s | MB/s |
|---|---|---|---|---|
| length_field_encode_64B | 68 | 29.5 | 33.9M | 2,197 |
| length_field_decode_64B | 68 | 23.6 | 42.5M | 2,753 |
| http_server_decode_get | 79 | 291.6 | 3.43M | 258 |
| http_server_decode_post_1k | 1,128 | 342.4 | 2.92M | 3,142 |
| http_server_encode_1k | 1,089 | 187.8 | 5.33M | 5,531 |
| http_client_encode_post_1k | 1,120 | 219.6 | 4.55M | 4,865 |
| http_client_decode_resp_1k | 1,065 | 176.9 | 5.65M | 5,741 |
| ws_server_decode_128B_masked | 136 | 119.5 | 8.37M | 1,085 |
| ws_server_encode_128B | 132 | 46.3 | 21.6M | 2,718 |
| ws_client_decode_128B | 132 | 78.6 | 12.7M | 1,602 |
| ws_client_encode_128B_masked | 136 | 124.6 | 8.03M | 1,041 |
| rpc_encode_request_64B | 82 | 25.9 | 38.6M | 3,021 |
| rpc_decode_request_64B | 82 | 22.7 | 44.0M | 3,438 |
| rpc_router_handle_64B | 82 | 22.3 | 44.8M | 3,503 |
| `ws_deflate_encode_1k`（zlib 构建） | 1,024（压缩后约 73B） | 45,738 | 21.9k | 21.4 |
| `ws_deflate_decode_1k`（zlib 构建） | 1,024（压缩后约 73B） | 797.5 | 1.25M | 1,225 |

- 1KiB 可压缩英文文本（非全相同字节）；`-DNETIO_WITH_ZLIB=ON` 独立构建。
- permessage-deflate 为无上下文接管模式：每条消息独立 `deflateInit/deflateEnd`，编码耗时主要在 zlib 初始化（~40µs/消息）；解码约 1.2 GB/s。**建议仅对 ≥1KiB 且确实可压缩的消息启用**；小消息或不可压缩载荷不压缩（编码器 ≥24B 且压缩后更小时才启用压缩位）。
- HTTP 服务端解码含 header map 构建（`unordered_map` 字符串分配），是 HTTP 用例相对较慢的主要原因（为后续优化候选）。

### UDP（`bench_udp`，64B 负载，2s）

| 模式 | 结果 | 说明 |
|---|---|---|
| `--mode echo` | **639,745 datagrams/s · 39.05 MB/s**（sent 1,279,553 / received 1,279,493，丢 60 条 ≈0.005%） | `UdpServerGroup`（1 loop）+ 统一 Handler 回显，载荷走 `BufferMessage`（≤256B 内联零堆分配）；客户端 64 窗口往返；WSL 回环在 2s 高压下仍有极少量丢包 |
| `--mode batch` | **1,008,161 datagrams/s · 61.53 MB/s**（sent=received=2,016,384） | `UdpEndpoint::SendBatch`（Linux `sendmmsg`，64 条/批）批量发送到原始 UDP 接收端 |

### TLS（`bench_tls`，`-DNETIO_WITH_TLS=ON`，OpenSSL 3，Release）

| 用例 | 结果 | 说明 |
|---|---|---|
| 握手（全新） | **981 handshakes/s · avg 1.02 ms**（300/300 成功） | 单线程 EventLoop 上回环建连 + 全握手 + 拆连；含 TCP connect/accept 开销；客户端上下文显式 `enable_session_reuse=false` 保证全新握手 |
| 握手（会话恢复） | **2,435 handshakes/s · avg 0.41 ms**（300/300 成功且 `reused=300`） | 先预热缓存 NewSessionTicket，再测恢复握手；每次恢复后客户端排空服务端新票据（票据排空不计入手握耗时）；客户端/服务端两侧 `SSL_session_reused` 均校验；**恢复比全新快 ≈2.5×**（含相同 TCP 建连/拆连开销） |
| 证书热加载 | **300/300 新连接握手成功、12/12 存量连接回显成功**（`--mode reload`：200~300 次握手期间每 25 次调用 `ReloadCertificates` 并对一条全程存活的长连接做加密回显验证；同机对比新连接握手速率 ≈303–359/s vs 普通全新握手 ≈392–447/s，同量级，周期性重载开销 ≈-20%） | 验证热加载不中断存量连接、新连接使用新证书上下文且无失败；仅重载同一有效证书文件（无失败回滚路径重压）；WSL 测量噪声较大，数值为同机连续运行区间 |
| 回显吞吐 | **232,520 msg/s · 14.19 MB/s** | 同一 EventLoop 内客户端/服务端两条 `Connection + TlsTransport`，64B 帧、16 帧窗口；拓扑为单线程镜像回环，与 `bench_echo`（多线程服务端 + 独立客户端线程）不可直接横比；单连接明文参照见 `bench_echo` 单连接 79.6k msg/s（不同拓扑，仅作量级参照） |

### 10 万连接长时 soak（T095，`bench_soak`，2026-12-23）

`bench_soak`：NetServer(length_field 回显) + 100,000 个客户端连接（全部绑定独立回环源 IP 127.x.y.z），
保持 **570 s（9.5 分钟）**，每 30s 采样 RSS / fd / 连接数，并对 16 条连接做一次回显 RTT 探测（64B 帧）。

| 指标 | 结果 |
|---|---|
| 建连 | accepted=**100,000/100,000**，耗时 3.7s（客户端 64 条/ms 节流，避开监听 backlog 溢出） |
| 时长/样本 | 570 s，20 个采样点（t=0…570s） |
| 连接稳定性 | 所有采样点 connections=100,000；`stable=true` |
| 内存（用户态 RSS） | t=0 **164,672 KiB** → t=570s **164,672 KiB**，**增长 0 KiB**（≈1.69 KiB/连接） |
| fd 数 | t=0 200,013 → t=570s **200,013**，**增长 0**（100k 服务端 + 100k 客户端 + 固定开销） |
| 回显探测 | 20 轮 × 16 = **320/320 成功**，0 失败；**P50 ≈ 41 µs · P99 ≈ 458 µs**（单帧顺序 RTT，含 2 个 loop 线程调度） |
| 复现 | `ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --connections 100000 --spread-sources 1 --duration 570 --sample-interval 30 --ping-connections 16 --report /tmp/soak.json` |

- 结论：10 万并发连接在约 10 分钟保持期内 RSS/fd 零增长、连接零掉线、回显延迟稳定在数十/数百微秒量级（QAS-11 / QAS-01 规模证据）。
- 边界：本次为 100k 空闲连接保持 + 16 条连接的低频回显探测；100k 连接同时回显的吞吐见下一小节；
  WSL 环境需 `ulimit -n 1048576` 与多回环源 IP（单源临时端口上限 ≈2.8 万）；完整采样曲线在 `benchmarks/baseline.json` 的 `bench_soak_100k` 条目。

### 10 万并发回显吞吐（`bench_soak --mode throughput`，2026-12-23）

在 100,000 条已建立连接上持续回显 10s：客户端由**单驱动线程** epoll 泵送（每连接 window=4 帧在途），
服务端 NetServer（2 IO 线程，length_field 回显），64B 负载（帧 68B），同进程回环，`--spread-sources 1`。

| 指标 | 结果 |
|---|---|
| 连接 | 100,000/100,000 建连（3.5s），测量期 `live=100,000` |
| 吞吐 | **417,001 msg/s · 25.45 MB/s**（echoes 4,194,304 / 10.06s），`send_errors=0`、`recv_errors=0` |
| 资源 | RSS **213,396 KiB**（≈2.13 KiB/连接，含服务端+客户端 2×100k socket），fd 200,013 |
| 复现 | `ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --mode throughput --connections 100000 --spread-sources 1 --duration 10 --window 4 --report /tmp/throughput.json` |

- 结论：10 万并发活跃连接上回显零错误、10s 内每连接均匀获得约 42 次回显（≈4.2 msg/s/连接）。
- 边界：单驱动线程下吞吐受客户端驱动上限约束（2,000 连接同驱动 ≈380k msg/s），属服务端能力下界；独立多线程客户端与 10 分钟时长见下表。

| 配置（`--driver-threads 8 --server-io-threads 4`） | 结果 |
|---|---|
| 连接/时长 | 100,000/100,000（建连 3.8s），持续 **570s（9.5 分钟）**，测量期 `live=100,000` |
| 吞吐 | **1,253,636 msg/s · 76.52 MB/s**（echoes 714,617,988 / 570.04s），`send_errors=0`、`recv_errors=0` |
| 资源 | RSS **266,488 KiB**（≈2.66 KiB/连接，含客户端+服务端 2×100k socket），fd 200,019 |
| 复现 | `ulimit -n 1048576 && ./build/bench/benchmarks/bench_soak --mode throughput --connections 100000 --spread-sources 1 --duration 570 --window 4 --driver-threads 8 --server-io-threads 4 --report /tmp/throughput10m.json` |

- 结论：8 驱动线程 + 4 IO 线程下吞吐为单驱动线程的 3.0×（417k → 1.25M msg/s），10 万并发活跃连接持续回显 9.5 分钟零错误、连接零掉线（QAS-01 规模+时长证据）。
- 边界：本机为 **14 逻辑核** WSL2（非 16 核）；客户端与服务端**同进程回环**共享 CPU/内存（非独立压测客户端进程）；570s（9.5 分钟）接近 QAS-01 的 10 分钟；基线存 `benchmarks/baseline.json::bench_soak_throughput_100k` 与 `bench_soak_throughput_100k_10min`。

### CPU 火焰图（`tools/gen_flamegraph.py`，2026-12-23）

`perf record -F 99 --call-graph dwarf` 采样 + 自研纯标准库折叠/SVG 生成（无外部脚本下载；WSL 内核 6.6.87 上以
perf 6.8.12 运行，仅用户态采样 `perf_event_paranoid=2`，内核栈不可见）：

| 火焰图 | 命令 | 样本 | 顶层热点（inclusive） |
|---|---|---|---|
| `docs/performance/flamegraphs/echo_16conn.svg` | `bench_echo --connections 16 --message-size 64 --duration 10` | 364 | `Connection::HandleRead` 54.9%、`Pipeline::Feed` 40.4%、`SendMessage` 23.1%、`Connection::Send` 20.6%、`Socket::Recv` 19.5%；exclusive：`recv` 12.1%、`sendmsg` 6.0%、`epoll_ctl` 3.6% |
| `docs/performance/flamegraphs/udp_echo.svg` | `bench_udp --mode echo --duration 5` | 111 | `UdpEndpoint::HandleRead` 44.1%、`Socket::SendTo` 27.9%、`Socket::RecvFrom` 27.0% |
| `docs/performance/flamegraphs/soak_throughput_10k.svg` | `bench_soak --mode throughput --connections 10000 --spread-sources 1 --duration 5` | 241 | `Connection::HandleRead` 61.0%、`Pipeline::Feed` 52.3%、`SendMessage` 27.4%、`SendOnLoop` 19.1%、`Socket::Recv` 17.0% |

- 结论：三类负载的时间都集中在「读回调 → `Pipeline::Feed` 解码 → 应用回显 `SendMessage` → `SendOnLoop`/`sendmsg`」路径；
  系统调用（`recv`/`sendmsg`/`epoll_*`）与 `Pipeline::Feed` 内的解码拷贝是主要开销，与「Pipeline 零拷贝 / 跨线程批量投递」
  优化候选一致；堆分配（`malloc`/`cfree`）在采样中占比很低（≤2% exclusive），与 `WriteQueue` 块复用/`BufferMessage` 内联结论互证。
- 边界：采样量偏少（111–364 样本；WSL 下 perf 采样频率弱于原生 Linux），仅覆盖 3 个代表性负载（未做协议编解码/TLS/RPC 火焰图）；
  DWARF 展开个别 libc/libstdc++ 内部帧仍为 `[unknown]`；火焰图为简化自绘 SVG（宽度 ∝ 样本数，悬停显示样本数与占比）。
- 复现：`python3 tools/gen_flamegraph.py <out.svg> -- <command> [args...]`（脚本自动探测 perf 并输出 inclusive/exclusive 热点表）。

### epoll vs io_uring 后端对比（T091，`bench_io_uring`，2026-12-23）

`IoUringPoller`（Linux io_uring 就绪复用后端，原生 syscall，无 liburing；默认仍为 epoll）与 `EpollPoller` 同一基准对比（WSL 内核 6.6.87，Release，单轮代表值；WSL 调度噪声下 pingpong 增益在 +50%～+640% 间波动，回显结论稳定）：

| 用例 | epoll | io_uring | 差异 | 说明 |
|---|---|---|---|---|
| 空 loop pingpong（Post→RunOnce × 200k） | 4.28M iter/s（233 ns） | **10.15M iter/s（99 ns）** | **+137%** | 非阻塞 `Wait(0)` 直接读共享 CQ 环，无系统调用；epoll 每轮 1 次 `epoll_wait(0)` |
| 单 loop TCP 回显（64B 帧、64 窗口、2s） | **1.75M msgs/s（107 MB/s）** | 1.06M msgs/s（64.9 MB/s） | **-39%** | 就绪型单次 `POLL_ADD`：每批事件需重装 SQE + `io_uring_enter`，无多 shot poll / 原生异步读写 |

- 结论（ADR-0002 决策输入）：真实网络负载未达到“>10% 收益”启用门槛，**默认保持 `EpollPoller`**；`IoUringPoller` 作为可选后端保留（经 `EventLoop(std::make_unique<IoUringPoller>(), ...)` 注入），并与 epoll 共用同一 `Poller` 契约测试（`unit.io_uring_poller`）。
- 拓扑与 `bench_tls` 相同（同一 EventLoop 内两条 Connection 镜像回显），与 `bench_echo` 多线程服务端拓扑不可直接横比。

## 复现

```bash
bash tools/wsl_build.sh bench
cd build/bench/benchmarks
./bench_echo --connections 16 --message-size 64 --duration 2 --report /tmp/e.json
./bench_echo --connections 1 --message-size 64 --duration 2 --report /tmp/e1.json
./bench_echo --latency 1 --message-size 64 --duration 2 --report /tmp/lat.json
./bench_echo --connections 16 --message-size 64 --duration 3 --metrics 1 --report /tmp/em.json
./bench_threadpool --workers 4 --tasks 200000 --report /tmp/tp.json
./bench_timer --timers 100000 --report /tmp/t.json
./bench_loop_pingpong --iterations 200000 --report /tmp/l.json
./bench_metrics_overhead --iterations 200000 --report /tmp/mo.json
./bench_backpressure --report /tmp/bp.json
./bench_protocol_codec --iterations 100000 --report /tmp/codec.json
./bench_udp --mode echo --size 64 --duration 2 --report /tmp/ue.json
./bench_udp --mode batch --size 64 --duration 2 --report /tmp/ub.json
ulimit -n 1048576 && ./bench_memory --connections 10000 --report /tmp/m10k.json
ulimit -n 1048576 && ./bench_memory --connections 100000 --spread-sources 1 --report /tmp/m100k.json
python ../../tools/bench_compare.py /tmp/e.json ../../benchmarks/baseline.json

# 需独立开启可选模块的基准：
cmake -S . -B build/zlib -G Ninja -DCMAKE_BUILD_TYPE=Release -DNETIO_WITH_ZLIB=ON \
  -DNETIO_BUILD_BENCHMARKS=ON -DNETIO_BUILD_TESTS=OFF -DNETIO_BUILD_EXAMPLES=OFF
cmake --build build/zlib --target bench_protocol_codec
./build/zlib/benchmarks/bench_protocol_codec --report /tmp/codec_zlib.json

cmake -S . -B build/tls -G Ninja -DCMAKE_BUILD_TYPE=Release -DNETIO_WITH_TLS=ON \
  -DNETIO_BUILD_BENCHMARKS=ON -DNETIO_BUILD_TESTS=OFF -DNETIO_BUILD_EXAMPLES=OFF
cmake --build build/tls --target bench_tls
./build/tls/bench_tls --mode all --hs-iters 300 --duration 2 --report /tmp/tls.json

# epoll vs io_uring（bench 预设直接构建）：
./build/bench/benchmarks/bench_io_uring --iterations 200000 --duration 2 --report /tmp/uring.json
```

## 解释与边界

- **QAS-11（资源稳定）**：`bench_soak` 10 万连接 × 570s：RSS/fd 零增长、连接零掉线；`soak.lifecycle` 810 次连接生命周期 fd 严格回基线。
- **QAS-01（10 万连接、P99 延迟）**：
  - **10 万连接规模已实测建立**（`bench_memory --connections 100000 --spread-sources 1`，accepted=100,000，内存 1,641 B/连接）。实现方式：每个客户端绑定不同回环源 IP（127.x.y.z）绕过单源临时端口上限（`ip_local_port_range` 32768–60999 ≈ 2.8 万）；需 `ulimit -n` ≥ 20 万。WSL2 下突发建连偶发因监听 backlog（1024）溢出导致部分连接未被 accept；基准内置按 64 条/ms 节流，记录的是完整 accepted=100,000 的一次运行。
  - **尚未做**：10 万连接并发回显流量与长时（10 分钟）P99 曲线（T095 演练仍未完成）。
  - 当前 P99 数据口径为**单连接顺序请求-响应 RTT**（P50 10.5µs / P99 64.3µs / P999 259µs，见 `bench_echo --latency`），不是 16/10 万连接并发下的延迟分位。
- **QAS-07（指标开销 <1%）**：真实回显 A/B 5 对 × 3s 中位 +2.39%、最优 -0.46%，处于 ±8% 运行噪声内（对比此前批次单对测得 0.44%）；空迭代微基准 15.0% 反映每轮固定 ≈29 ns 成本，不代表业务负载占比。
- **QAS-02（每连接内存 ≤4KiB）**：10k 空闲连接 1,625 B/连接、100k 连接 1,641 B/连接（用户态近似，内核 `struct sock` 未计）；较此前 2,058 B 下降来自 `WriteQueue` 不再为每个空队列预分配 `std::deque` 块。
- **QAS-12（热路径零分配）**：`unit.hot_path_alloc` 以全局 `operator new` 计数断言稳态零堆分配（6 个用例）：WriteQueue push→consume 单块/多块循环（块复用缓存）、Buffer 内联区（≤256B）、BufferPool 块复用、Counter/Gauge/Histogram 原语、TraceSampler::ShouldSample。**仍然存在的分配点**（未消除）：`Pipeline` 解码内部缓冲拷贝、每消息一次 `Message` 对象分配、`Connection::Send` 跨线程路径拷贝载荷、编码输出 scratch 字符串。
- **UDP 载荷**：`UdpServer`/`UdpServerGroup` 每个数据报包装为 `BufferMessage`（`Buffer` 承载：≤256B 内联零堆分配，更大经 `BufferPool` 分尺寸等级）；`RequestContext::Reply` 兼容 `ByteMessage` 与 `BufferMessage`。消息对象本身（`std::unique_ptr<Message>`）仍为一次堆分配。
- **Pipeline 编码侧直写（2026-12-23）**：`Pipeline::Encode` 直接编码到调用方缓冲区（依据 `Encoder`「失败不修改 out」契约，省去临时 `std::string` 与一次拷贝，每帧少一次堆分配）；`bench_echo` 与旧实现交错 A/B 5 对：中位 **-2.6%**（范围 -7.1% ~ +11.8%，处于 ±8% 运行噪声内），故不计为吞吐提升，仅作为代码简化保留。尝试的 LengthField 解码「直读 input 快路径」同样未带来可测收益且增加分支复杂度，已回退；真正的零拷贝（引用计数共享缓冲/池化消息）仍为后续候选。
- **WriteQueue 块复用**：已消费块进入有界回收缓存（单块 ≤16KiB、每队列 ≤64KiB / 64 块、`Clear()` 释放）；语义与背压行为不变。`depth()`/`PeekIov`/`Consume` 全部经 `unit.write_queue` 11+ 用例覆盖（含压缩路径与超大块不缓存）。
- **定时器（T022）**：`TimerScheduler`（最小堆，EventLoop 默认）与 `TimerWheel`（5×64 分层时间轮 + 最小堆兜底）同接口/同契约；100k 规模 wheel 插入快约 2.2×、总吞吐 +22.5%，弹出相近；EventLoop 默认保持最小堆（零回归），`TimerWheel` 可按需替换。
- **io_uring（T091）**：已实现就绪复用 `IoUringPoller` 并实测对比（见上表）；仅就绪通知（无原生 SQE 读写/多 shot poll），未接入 `NetServer` 配置项/`EventLoopGroup` 自动选择；非 Linux 构建返回 `kUnsupported`。
- **TLS 会话复用/热加载（T230）**：功能已实现并有单测（`unit.tls_transport` 13 用例，含连续 3 次恢复 `SessionReuseRepeatedConnections`）；`bench_tls --mode resume` 恢复握手基准（2,435/s，全握手 2.5×）；`bench_tls --mode reload` 热加载基准（周期性 `ReloadCertificates` 下新连接握手 300/300 成功、存量长连接回显 12/12 成功，握手速率同量级 ≈-20%）。
- **未测**：协程适配层吞吐、长时 soak 曲线（T095）、连接分片/CPU 亲和性收益（T090）、HTTP 应用级 `HttpClient` 重试/重定向吞吐。

## 已知优化候选（按收益/风险排序）

1. `Pipeline` 解码零拷贝快路径（整帧在单块时直接切片）；
2. `IoUringPoller` 采用多 shot poll（`POLL_ADD` 多 shot 标志）或批量重装减少回显场景的重装开销（当前比 epoll 慢 ~39%）；
3. WebSocket permessage-deflate 复用 zlib 流状态（或上下文接管）以摊薄每条消息 ~40µs 的初始化成本；
4. 跨线程 `Send` 批量投递（合并小包减少 Post 次数）；
5. HTTP 服务端解码 header 解析减少 `unordered_map` 临时分配；
6. WriteQueue 水位/块大小按业务调参（已提供 `bench_backpressure` 扫描工具）。

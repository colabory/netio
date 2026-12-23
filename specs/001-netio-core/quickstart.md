# NetIO 快速上手（Quickstart）

- 目标：新开发者在 **30 分钟内**（QAS-10）构建并跑通第一个示例，并理解如何接入自定义协议。
- 前置：Linux（WSL2 Ubuntu 24.04 已验证），GCC ≥ 12（本机 13.3）或 Clang ≥ 15，CMake ≥ 3.24（本机 4.2），Ninja。

## 1. 环境准备与构建

```bash
# 一次性准备 WSL 工具链软链与 ninja（GTest 使用 conda 自带的 1.11）
bash tools/wsl_setup.sh

# 构建 + 测试（dev = Debug + ASAN/UBSAN + -Werror；可选 tsan / release / bench）
bash tools/wsl_build.sh dev      # -> build/dev，69 个测试套件全部运行
bash tools/wsl_build.sh tsan     # TSAN 全量 69 套件
```

> Windows 侧入口：`MSYS_NO_PATHCONV=1 wsl.exe -d Ubuntu -- bash /mnt/c/Users/27108/Desktop/netio/tools/wsl_build.sh dev`

## 2. 运行 echo 示例（约 60 行）

```bash
./build/dev/examples/echo/netio_echo --listen 127.0.0.1:9000 --threads 2
# SIGTERM/SIGINT → 优雅关闭并打印 "shutdown complete"
```

最小服务端代码形态（与 `examples/echo/main.cc` 一致）：

```cpp
#include "netio/sdk/net_server.h"

int main() {
  using namespace netio;

  auto server = NetServer::Builder()
      .Listen("0.0.0.0:9000")
      .Protocol("length_field")        // 或 .SetCodecFactory(...)
      .IoThreads(4)
      .Metrics(true)
      .DrainTimeout(std::chrono::milliseconds(5000))
      .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
        auto* b = dynamic_cast<ByteMessage*>(msg.get());
        if (b == nullptr) return Error{};
        return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));  // 编码并发送
      })
      .Build();

  if (auto r = server->Start(); !r.ok()) {
    return 1;
  }
  server->Wait();   // 信号（SIGINT/SIGTERM）触发优雅关闭
  return 0;
}
```

> 帧格式注记：默认 `LengthFieldConfig`（`length_offset=0, length_size=4, big_endian=true, length_adjustment=0`）
> 的**长度字段值 = 帧总长（含 4 字节头）**，例如载荷 `hello`（5B）的帧为 `00 00 00 09` + `hello`。
> 需要“长度值只表示载荷长度”时把 `length_adjustment` 设为 4（见 §4 配置示例）。

客户端可用 `NetClient`（自带 loop 线程与重连、`Request()` 请求-响应、心跳）、或任意 TCP 客户端按 `length_field` 帧格式通信：

```cpp
netio::NetClient::Options opt;
opt.addr = "127.0.0.1:9000";
netio::NetClient client(opt);
client.SetOnMessage([](netio::MessagePtr msg) { /* ByteMessage / TypedMessage<T> */ });
client.Connect();
client.Send(netio::ByteMessage("hello"));
client.Request(netio::ByteMessage("q"), [](netio::Result<netio::MessagePtr> r) { /* ... */ },
               std::chrono::milliseconds(1000));
client.Disconnect();
```

## 3. 指标与生产模板

```bash
# 生产模板：配置文件 + 环境变量覆盖 + 控制面端点(/metrics, /health) + 信号优雅关闭
cd examples/production_template
../../build/dev/examples/production_template/netio_production_template --config server.conf
# 另开终端：curl http://127.0.0.1:9100/metrics | head   /   curl http://127.0.0.1:9100/health

# 导出器示例插件（静态 C ABI 插件 + 端点）
./build/dev/examples/prometheus_exporter/netio_prometheus_exporter --listen 127.0.0.1:9100
```

## 4. 自定义协议（插件四步）

1. **实现 Codec**：C ABI `netio_codec_v1`（`decode/encode/new_state/free_state`，载荷/帧由宿主 `free`）；或 C++ `Codec` 窄接口。
2. **注册**：源码集成 `ProtocolRegistry::Instance().Register(...)`；C ABI 插件经 `PluginRegistry::Instance().Load(manifest, init, shutdown)` 在 `init` 中 `host->register_codec(...)`（示例见 `examples/custom_codec_plugin/`）。
3. **配置**：`NetServer::Builder().Protocol("my_protocol")` 或本地 `ProtocolRegistry`。
4. **验证**：`tests/contract/codec_contract.h` 通用契约（整帧/半包/粘包/Reset）；插件开发细则见 `docs/plugin-guide.md`。

```cpp
// LengthFieldCodec 配置示例
LengthFieldConfig cfg;
cfg.length_offset = 0;
cfg.length_size = 4;          // 大端 u32 长度
cfg.length_adjustment = 4;    // 帧总长 = 长度值 + 4
cfg.max_frame_size = 1 << 20;
```

## 5. 基准与回归

```bash
bash tools/wsl_build.sh bench
cd build/bench/benchmarks
./bench_echo --connections 16 --message-size 64 --duration 2 --report /tmp/e.json
./bench_echo --latency 1 --message-size 64 --duration 2 --report /tmp/lat.json
./bench_backpressure --report /tmp/bp.json
./bench_protocol_codec --iterations 100000 --report /tmp/codec.json
./bench_udp --mode echo --size 64 --duration 2 --report /tmp/ue.json
./bench_io_uring --iterations 200000 --duration 2 --report /tmp/uring.json
ulimit -n 1048576 && ./bench_memory --connections 100000 --spread-sources 1 --report /tmp/m100k.json
./bench_soak --connections 100000 --spread-sources 1 --duration 30 --sample-interval 10   --ping-connections 16 --report /tmp/soak.json

python ../../../tools/bench_compare.py /tmp/e.json ../../../benchmarks/baseline.json
```

参考数据与解释见 `docs/performance/README.md`（10k/100k 空闲连接 ≈1.6KiB/连接，满足 ≤4KiB/连接目标；
`bench_soak` 用于 10 万连接长时保持 + RSS/fd/回显延迟采样；需要 `ulimit -n 1048576`）。

## 5b. 可选模块与示例（TLS / HTTP / RPC / WebSocket）

```bash
# TLS（需 -DNETIO_WITH_TLS=ON）：TLS 回显示例（支持 --mtls/--alpn/--ca/--server-name）
cmake -S . -B build/tls -G Ninja -DCMAKE_PREFIX_PATH=$HOME/miniconda3 -DCMAKE_BUILD_TYPE=Debug   -DNETIO_WITH_TLS=ON -DNETIO_ENABLE_SANITIZERS=ON -DNETIO_BUILD_TESTS=ON -DNETIO_BUILD_EXAMPLES=ON -DNETIO_WERROR=ON
cmake --build build/tls --target netio_tls_transport_test netio_net_server_tls_test netio_tls_echo_server netio_tls_echo_client
ctest --test-dir build/tls -R tls --output-on-failure
./build/tls/examples/tls_echo/netio_tls_echo_server --cert tests/support/tls/test_cert.pem   --key tests/support/tls/test_key.pem --listen 127.0.0.1:19443 --alpn netio-v1,http/1.1 &
./build/tls/examples/tls_echo/netio_tls_echo_client --connect 127.0.0.1:19443   --ca tests/support/tls/test_cert.pem --alpn http/1.1,netio-v1 --message hello

# WebSocket permessage-deflate（需 zlib）：-DNETIO_WITH_ZLIB=ON 独立构建，跑 websocket 测试
# 其它示例：examples/http_server（HttpRouter/chunked/指标）、examples/rpc_server（RpcRouter+ThreadPool）、
#           examples/custom_codec_plugin（C ABI 插件）、examples/production_template（配置+控制面）
```

API 参考：`docs/api-guide.md`（速查）、`docs/protocols.md`（协议族与统一 Handler）；Doxygen 文档：
`bash tools/gen_api_docs.sh`（需本机安装 `doxygen`，产物 `docs/api/html`）。

## 6. 常用配置项

完整示例见 `examples/production_template/server.conf` 与 `data-model.md §6`。最常调的几个：

| 键 | 默认 | 何时改 |
|---|---|---|
| `server.io_threads` | `min(4, cores/2)` | 核数多、连接多时调大（每 loop 一个 SO_REUSEPORT acceptor） |
| `connection.write_high_watermark` | `1MiB` | 慢客户端/大流量场景 |
| `connection.backpressure_policy` | `reject` | 需要丢弃旧数据改 `drop_oldest`；强保护改 `close_slow` |
| `connection.idle_timeout_ms` | `0`(关) | 需要空闲连接回收时开启 |
| `obs.metrics_enabled` | `true` | 关闭内置指标（自管 registry 时） |
| `control.listen` | 模板中 `127.0.0.1:9100` | 管理端点地址（`/metrics`、`/health`） |

环境变量覆盖：`NETIO_SERVER_LISTEN=0.0.0.0:8080`（`Config::EnableEnvOverrides(true)`）。

## 7. 测试与调试

```bash
bash tools/wsl_build.sh tsan     # TSAN 全量 69 套件                       # 并发关键子集（WSL 下已自动 setarch -R）
ctest --test-dir build/dev -R "unit|it\.|fault|soak"
./build/dev/netio_codec_fuzz_smoke_test             # 随机输入冒烟（ASAN/UBSAN）
python tools/dependency_check.py                   # 依赖方向
python tools/gen_metrics.py --strict               # 指标接线 22/22
```

- 调试内存池：`memory.debug_pool = true`（哨兵/越界检测）。
- 观测单轮事件循环阻塞：`netio_loop_stall_total`（>50ms 计数）。

## 8. 排障速查

| 症状 | 排查点 |
|---|---|
| 吞吐达不到基线 | 是否走内联业务？写队列是否频繁触顶（`netio_backpressure_events_total`）？ |
| 延迟抖动 | `netio_loop_latency_seconds` / `netio_loop_stall_total`，是否有业务在 IO 线程阻塞 |
| 连接内存增长 | `netio_write_queue_bytes`、`netio_memory_buffer_pool_bytes`、`idle_timeout` 是否开启 |
| 解码错误 | `netio_decode_errors_total{reason}`，核对 `LengthFieldConfig.length_adjustment` 与 `max_frame_size` |
| 关闭慢 | `shutdown.drain_timeout_ms` 与在途写队列量；`netio_shutdown_duration_seconds` 直方图 |
| 插件加载失败 | `kAbiMismatch`（ABI/尺寸）/ `kPluginError`（init 失败回滚）/ `kInvalidState`（重名）；动态插件实例须先于卸载销毁 |

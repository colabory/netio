# NetIO API / ABI 稳定性声明（v1.0.0 发布候选）

本文件声明 NetIO 1.0 的公开 API 与 ABI 承诺、版本策略、受支持平台与已知的非稳定/实验边界。

## 1. 版本与语义化版本（SemVer）

- 版本常量唯一来源：`include/netio/base/version.h`（`kVersionMajor/kVersionMinor/kVersionPatch/kVersionString`），
  与 CMake `project(netio VERSION 1.0.0)` 保持同步。
- 遵循 SemVer 2.0：`MAJOR` 变更允许破坏性 API/ABI 变更；`MINOR` 仅向后兼容新增；`PATCH` 仅向后兼容修复。
- 1.0.0 起承诺：`1.x` 系列内不破坏下列“稳定面”。

## 2. 稳定面（Stable）

1. **公开头文件**：`include/netio/{base,memory,core,net,protocol,runtime,obs,plugin,sdk}/**` 中声明的类型、
   函数与语义。`src/` 实现对使用者不透明。
   - 源码集成（header + 静态库）为受支持方式；静态库链接面在 `1.x` 内保持源码兼容。
2. **C ABI 插件契约**：`include/netio/plugin/plugin.h`（`manifest_v1` / `host_api_v1` / `netio_codec_v1`），
   结构体带 `struct_size` 与 `version`（`NETIO_PLUGIN_ABI_VERSION`）；字段只允许尾部追加，既有偏移/语义不变。
   动态加载路径默认关闭（`-DNETIO_ENABLE_DYN_PLUGIN=ON`）。
3. **线协议约定**：
   - `LengthFieldCodec` / `LineCodec` 帧格式；
   - HTTP/1.1、WebSocket（RFC6455，可选 permessage-deflate）、HTTP 客户端 codec；
   - RPC 帧格式（`[id8][u32 mlen][method][u32 blen][body]` / `[id8][u8 status(0/1/2)][u32 blen][body]`）；
   - UDP 为原始数据报载荷（无内置分帧）。
4. **指标名称**：`include/netio/obs/metric_names.h` 中 30 项指标名与标签维度（`docs/metrics.md`）；
   新增指标只增不改；标签名/类型视为稳定。
5. **行为语义**：背压策略（Reject/DropOldest/Throttle/CloseSlow）与 `SendResult`、关闭原因 `CloseReason`、
   错误码 `ErrorCode` 的既有取值与类别划分；`NetServer` 信号优雅关闭语义；`RequestContext`/`AppHandler` 统一入口。

## 3. 可选模块（Stable with optional compilation）

| 模块 | 开关 | 说明 |
|---|---|---|
| TLS 装饰器 `netio_tls` | `-DNETIO_WITH_TLS=ON`（OpenSSL 3） | `TlsContext`/`TlsTransport`，SNI/ALPN/mTLS、证书热加载、会话复用；默认构建不包含 |
| WebSocket permessage-deflate | `-DNETIO_WITH_ZLIB=ON`（zlib） | 仅扩展 WebSocket 能力；默认构建零外部依赖 |
| io_uring 后端 `IoUringPoller` | 默认编译（Linux，就绪复用 Poller 实现，无 liburing） | **默认关闭**（默认 `EpollPoller`）；经 `EventLoop` 注入使用；仅就绪通知，无原生异步读写 |
| RPC `netio_rpc` | 默认构建（Linux） | 上层模块；CMake 独立目标 `netio::rpc` |
| 协程适配 `sdk/coroutine.h` | C++20（独立测试目标） | 可选语法糖；非核心 API |
| 动态插件加载 | `-DNETIO_ENABLE_DYN_PLUGIN=ON` | 默认关闭 |

## 4. ABI 基线检查

- `docs/release/abi_baseline.json` 记录 Release（bench 预设）10 个静态库中 `netio::` 命名空间的全局符号表面。
- 门禁：`python3 tools/abi_check.py --check --libs-dir build/bench`——既有符号消失或签名变化即失败
  （须升主版本并 `--generate` 更新基线）；新增符号仅提示（向后兼容）。
- 局限：仅符号级 ABI（C++ 内联/模板头文件变更与结构体内存布局的细粒度差异需在具备
  `abi-compliance-checker`/`abidiff` 的环境补充核对）。用户自定义 `Options` 结构体按值传递时，
  跨库二进制兼容以相同编译器 ABI 为前提（libstdc++）；跨编译器/跨标准库场景建议源码集成。

## 5. 兼容性矩阵（1.0）

- 语言：核心 C++17；协程适配层 C++20。
- 编译器：GCC ≥ 12（验证 13.3）、Clang ≥ 15（CI 矩阵目标，本地未实跑）。
- 平台/内核：Linux（WSL2 Ubuntu 24.04 验证，内核 6.6）；`IoUringPoller` 需要内核支持
  （建议 ≥ 5.15；契约测试在不可用环境自动跳过）；Windows/macOS 为 v1 非目标。
- 第三方（均为可选）：OpenSSL 3（TLS）、zlib（WebSocket deflate）。核心默认零第三方依赖。

## 6. 非稳定 / 实验边界（不属于 1.x 兼容承诺）

- 测试/基准/示例目录（`tests/`、`benchmarks/`、`examples/`）与 `tools/` 脚本接口可随版本调整。
- `include/netio/**` 中标注“内部/实现细节”的 pimpl 声明（如 `TlsContext::Impl`、`WebSocketServerCodec::Shared`
  等 forward declaration）不属于公开 API，外部不得依赖其布局或访问。
- 性能数据（`docs/performance/README.md`）随硬件与环境变化，不属于接口承诺。
- 已知边界清单（HTTP 压缩/HTTP2、原生异步 io_uring、跨进程 TLS 会话存储、连接级协程 awaitable、
  Windows/macOS 等）见 `README.md`、`docs/protocols.md` 与 `CHANGELOG.md`；这些是 1.0 明确声明的能力边界而非缺陷。

## 7. 迁移与废弃策略

- 破坏性变更须走主版本（+ ADR 记录于 `specs/001-netio-core/research.md`）；`docs/release/iteration-reviews.md`
  记录版本间迁移说明。
- 废弃流程：先在次版本标注（文档/注释）并保留至少一个次版本，再在下一个主版本移除。

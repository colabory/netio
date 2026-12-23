# NetIO 插件开发指南（T074）

> 对应源码：`include/netio/plugin/plugin.h`（C ABI 契约）、`include/netio/plugin/plugin_registry.h`（宿主注册表）。
> 示例：`tests/unit/plugin_registry_test.cc`（测试插件）、`examples/custom_codec_plugin/`（自定义协议插件）、`examples/prometheus_exporter/`（导出器插件）。

## 1. 三个 C ABI 概念

| 概念 | 说明 |
|---|---|
| **manifest（`netio_plugin_manifest_v1`）** | 插件自述：name/version/vendor/capabilities/abi_version/struct_size/requires_host_api_size。宿主据此做版本与兼容性校验 |
| **host_api（`netio_host_api_v1`）** | 宿主提供给插件的函数表：`log`、`register_codec`、`register_exporter`、`register_log_sink`、`now_ns`。只增不改，按 `struct_size` 扩展 |
| **netio_codec_v1（C vtable）** | 编解码器契约：`new_state/free_state/decode/encode`。`decode` 每解出一帧返回 1 并交出 `malloc` 载荷，数据不足返回 0，错误返回负值；`encode` 返回 `malloc` 帧 |

**跨边界规则（不可协商）**
- 仅 POD / 不透明句柄 / 函数指针；禁止 STL 容器、模板、异常、`std::string` 跨边界。
- `decode` 写出的载荷与 `encode` 返回的帧由 **宿主 `free()`**；`state` 由 `free_state` 释放。
- 所有跨边界结构体首字段为 `struct_size`；ABI 破坏性变更必须提升 `NETIO_PLUGIN_ABI_VERSION` 并写 ADR。
- 插件回调内不要长时间阻塞；不要在 `decode/encode` 中抛异常（C ABI 无异常）。

## 2. 写一个静态插件（四步）

```cpp
#include "netio/plugin/plugin.h"

// 1) 实现 codec vtable（见 examples/custom_codec_plugin/main.cc 的 magic_frame 示例）
static const netio_codec_v1 kMagicCodec = {
    sizeof(netio_codec_v1), "magic_frame",
    my_new_state, my_free_state, my_decode, my_encode,
};

// 2) manifest
static netio_plugin_manifest_v1 MyManifest() {
  netio_plugin_manifest_v1 m{};
  m.struct_size = sizeof(m);
  m.abi_version = NETIO_PLUGIN_ABI_VERSION;
  m.name = "my_plugin";
  m.version = "1.0.0";
  m.vendor = "my-team";
  m.capabilities = NETIO_CAP_CODEC;
  m.requires_host_api_size = sizeof(netio_host_api_v1);
  return m;
}

// 3) init：通过 host_api 注册能力
static netio_error_t MyInit(const netio_host_api_v1* host, std::size_t host_size) {
  if (host_size < sizeof(netio_host_api_v1)) return NETIO_ERR_ABI_MISMATCH;
  if (host->register_codec(&kMagicCodec) != NETIO_OK) return NETIO_ERR_PLUGIN;
  return NETIO_OK;
}

// 4) 宿主加载（可在 main 中，也可由框架启动流程调用）
PluginRegistry::Instance().Load(&MyManifest, &MyInit, /*shutdown=*/nullptr);
```

加载后，插件注册的协议即可用于业务：

```cpp
NetServer::Builder().Protocol("magic_frame")/* ... */;
// 或：ProtocolRegistry::Instance().Create("magic_frame")
```

## 3. 宿主 API 能力

| 函数 | 作用 | 注意 |
|---|---|---|
| `register_codec(const netio_codec_v1*)` | 把协议注册到 `ProtocolRegistry`（按 `name`） | 重名返回 `NETIO_ERR_INVALID_STATE`；宿主复制 vtable（`name` 也复制） |
| `register_exporter(name, snapshot, user_ctx)` | 注册指标导出器；`snapshot(buf, cap, ctx)` 写 Prometheus 文本并返回**完整长度**（超过 cap 宿主扩容重试） | 通过 `PluginRegistry::CollectExports()` 或 `NetServer::RenderMetrics()` 聚合 |
| `register_log_sink(on_log, user_ctx)` | 注册日志 sink；宿主 `Log()` 转发 | 无 sink 时回退 stderr |
| `log(level, msg, len)` | 插件写日志（level 0=debug..3=error） | 热路径请避免高频调用 |
| `now_ns()` | 单调时钟纳秒 | 不要依赖系统时间 |

## 4. 生命周期与管理

- **加载顺序**：校验 ABI/struct_size/requires_host_api_size → 重名检查 → `init(&host_api, sizeof host_api)` → 记录。
  `init` 返回非 `NETIO_OK` 时，宿主**回滚**该插件已注册的 codec 并返回 `kPluginError`。
- **卸载**：`PluginRegistry::UnloadAll()` 逆序调用各插件 `shutdown`、注销其协议、清理导出器/日志 sink、`dlclose`（若动态加载）；幂等。
- **不能卸载的场景**：宿主不追踪业务层自行通过 `ProtocolRegistry` 注册的协议（那不属于插件）。**动态插件**：调用 `UnloadAll()`（`dlclose`）之前必须先销毁由该插件创建的 `Codec`/`Decoder`/`Encoder` 实例（其虚构/析构会调用插件库中的 `free_state`/`decode`/`encode` 函数指针，卸载后即无效）。静态插件无此约束。
- **错误码**：`kAbiMismatch`（版本/尺寸不符）、`kInvalidState`（重名）、`kPluginError`（init 失败/工厂返回空）、`kUnsupported`（动态加载被编译开关禁用）。

## 5. 动态插件（可选）

- 编译期开关：`-DNETIO_ENABLE_DYN_PLUGIN=ON`（CMake 选项，默认 OFF）。
- 动态库需导出三个 C 符号：`netio_plugin_query_manifest`、`netio_plugin_init`、`netio_plugin_shutdown`（声明见 `plugin.h` 末尾 typedef）。
- 加载：`PluginRegistry::Instance().LoadSharedLibrary("/path/to/libmy.so")`；内部 `dlopen(RTLD_NOW|RTLD_LOCAL)` → 取符号 → 走统一 `Load` 流程 → 失败自动 `dlclose`。
- 现状：该路径默认未编译、未验证；生产启用前需补充契约测试与符号可见性检查。

## 6. 测试插件

参考 `tests/unit/plugin_registry_test.cc`：
- 定义测试插件（C ABI）+ `Load` → 用 `ProtocolRegistry::Create("...")` 取 Codec → 跑通用 `tests/contract/codec_contract.h`（整帧/半包/粘包/Reset）；
- 断言导出器文本、日志 sink、`now_ns`、`netio_plugin_loaded` 指标；
- 断言卸载后 `shutdown` 被调用、协议被注销、重名/ABI 不匹配/init 失败均被拒绝且回滚。

## 7. 安全与策略提醒（对齐宪法）

- 插件即代码：加载前校验来源与白名单；生产环境建议只加载签名/受控目录中的库。
- 不在 `decode` 中无限累积缓冲：实现内部上限并在超限时返回负值（对应 `kFatal` 断开）。
- 导出器 `snapshot` 必须无副作用、可重复调用；避免一次性分配大块内存（宿主初始缓冲 8KiB，超出会扩容）。

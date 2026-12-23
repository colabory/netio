/* NetIO C ABI plugin contract: plugin.h
 * 实现时落地到 include/netio/plugin/plugin.h
 *
 * 规则：
 *  - 所有跨边界结构体首字段为 struct_size，向前兼容；
 *  - 仅允许 POD、不透明句柄、函数指针；禁止 STL/模板/异常跨越边界；
 *  - ABI 破坏性变更必须提升 NETIO_PLUGIN_ABI_VERSION 并记录 ADR。
 */
#ifndef NETIO_PLUGIN_H_
#define NETIO_PLUGIN_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NETIO_PLUGIN_ABI_VERSION 1u

typedef struct netio_handle_s* netio_handle_t;

typedef enum netio_error_e {
  NETIO_OK = 0,
  NETIO_ERR_INVALID_ARGUMENT = 2,
  NETIO_ERR_UNSUPPORTED = 50,
  NETIO_ERR_PLUGIN = 51,
  NETIO_ERR_ABI_MISMATCH = 52
} netio_error_t;

typedef enum netio_plugin_capability_e {
  NETIO_CAP_CODEC = 1u << 0,
  NETIO_CAP_TRANSPORT = 1u << 1,
  NETIO_CAP_EXPORTER = 1u << 2,
  NETIO_CAP_LOG_SINK = 1u << 3,
  NETIO_CAP_CONFIG_SOURCE = 1u << 4
} netio_plugin_capability_t;

/* 插件清单（由插件导出 netio_plugin_query_manifest 返回）。 */
typedef struct netio_plugin_manifest_v1 {
  uint32_t struct_size;              /* = sizeof(netio_plugin_manifest_v1) */
  const char* name;
  const char* version;               /* semver 字符串 */
  const char* vendor;
  uint32_t capabilities;             /* netio_plugin_capability_t 位掩码 */
  uint32_t requires_host_api_size;   /* 插件所需 host_api 表最小字节数 */
} netio_plugin_manifest_v1;

/* 主机提供给插件的 API 函数指针表（只增不改；按 struct_size 查询）。 */
typedef struct netio_host_api_v1 {
  uint32_t struct_size;
  uint32_t abi_version;

  /* 日志：level 0=debug 1=info 2=warn 3=error */
  void (*log)(int level, const char* msg, size_t len);

  /* 注册编解码器工厂：factory(user_ctx) 返回一个不透明 codec 句柄 */
  netio_error_t (*register_codec)(
      const char* name,
      netio_handle_t (*factory)(void* user_ctx),
      void* user_ctx);

  /* 注册传输后端工厂 */
  netio_error_t (*register_transport)(
      const char* name,
      netio_handle_t (*factory)(void* user_ctx),
      void* user_ctx);

  /* 注册指标导出器：snapshot 回调由主机按抓取周期调用，插件写入 buf */
  netio_error_t (*register_exporter)(
      const char* name,
      size_t (*snapshot)(char* buf, size_t cap, void* user_ctx),
      void* user_ctx);

  /* 注册日志 sink */
  netio_error_t (*register_log_sink)(
      void (*on_log)(int level, const char* msg, size_t len, void* user_ctx),
      void* user_ctx);

  /* 当前单调时间（纳秒），供无时钟依赖的插件使用 */
  uint64_t (*now_ns)(void);
} netio_host_api_v1;

/* 插件导出符号（动态插件必须全部导出；静态插件通过宏注册同样结构）。 */
typedef netio_plugin_manifest_v1 (*netio_plugin_query_manifest_fn)(void);
typedef netio_error_t (*netio_plugin_init_fn)(const netio_host_api_v1* host,
                                              size_t host_size);
typedef void (*netio_plugin_shutdown_fn)(void);

/* ---- 静态插件注册宏（源码集成模式；无需动态加载） ---- */
#ifdef __cplusplus
#define NETIO_REGISTER_PLUGIN(plugin_sym)                                \
  ::netio::DetailPluginRegistrar<plugin_sym> netio_static_plugin_reg_##plugin_sym{}
#endif

#ifdef __cplusplus
}
#endif

#endif  /* NETIO_PLUGIN_H_ */

/* NetIO C ABI 插件契约（T068）：plugin.h
 * 规则（见 specs/001-netio-core/constitution.md 第三条、ADR-0007）：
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

typedef enum netio_error_e {
  NETIO_OK = 0,
  NETIO_ERR_INVALID_ARGUMENT = 2,
  NETIO_ERR_RESOURCE_EXHAUSTED = 3,
  NETIO_ERR_INVALID_STATE = 13,
  NETIO_ERR_UNSUPPORTED = 50,
  NETIO_ERR_PLUGIN = 51,
  NETIO_ERR_ABI_MISMATCH = 52
} netio_error_t;

typedef enum netio_plugin_capability_e {
  NETIO_CAP_CODEC = 1u << 0,
  NETIO_CAP_EXPORTER = 1u << 1,
  NETIO_CAP_LOG_SINK = 1u << 2
} netio_plugin_capability_t;

/* 编解码器 vtable（C ABI）：帧 ↔ 字节载荷。
 * 内存约定：decode 写出的载荷与 encode 返回的帧均由 malloc 分配，宿主负责 free。 */
typedef struct netio_codec_v1 {
  uint32_t struct_size;     /* = sizeof(netio_codec_v1) */
  const char* name;         /* 协议名（注册到 ProtocolRegistry） */
  void* (*new_state)(void); /* 每连接状态（可为 NULL 表示无状态） */
  void (*free_state)(void* state);
  /* 追加 input（len 可为 0 用于排空内部缓冲）；解出一帧返回 1 并写出 payload；
   * 数据不足返回 0；错误返回负值。 */
  int (*decode)(void* state, const char* data, size_t len, char** out_payload, size_t* out_len);
  /* 编码：返回 malloc 的帧并写 out_len；失败返回 NULL。 */
  char* (*encode)(void* state, const char* payload, size_t len, size_t* out_len);
} netio_codec_v1;

/* 插件清单：由导出函数 netio_plugin_query_manifest 返回。 */
typedef struct netio_plugin_manifest_v1 {
  uint32_t struct_size; /* = sizeof(netio_plugin_manifest_v1) */
  uint32_t abi_version; /* = NETIO_PLUGIN_ABI_VERSION */
  const char* name;
  const char* version;
  const char* vendor;
  uint32_t capabilities;           /* netio_plugin_capability_t 位掩码 */
  uint32_t requires_host_api_size; /* 插件所需 host API 表最小字节数 */
} netio_plugin_manifest_v1;

/* 宿主提供给插件的 API 函数指针表（只增不改；按 struct_size 查询）。 */
typedef struct netio_host_api_v1 {
  uint32_t struct_size; /* = sizeof(netio_host_api_v1) */
  uint32_t abi_version;

  /* 日志：level 0=debug 1=info 2=warn 3=error */
  void (*log)(int level, const char* msg, size_t len);

  /* 注册编解码器（宿主复制 name；vtable 生命周期须覆盖插件加载期） */
  netio_error_t (*register_codec)(const netio_codec_v1* codec);

  /* 注册指标导出器：snapshot 把 Prometheus 文本写入 buf（cap 字节），
   * 返回完整文本长度（> cap 表示被截断，宿主会扩容重试）。 */
  netio_error_t (*register_exporter)(const char* name,
                                     size_t (*snapshot)(char* buf, size_t cap, void* user_ctx),
                                     void* user_ctx);

  /* 注册日志 sink */
  netio_error_t (*register_log_sink)(void (*on_log)(int level, const char* msg, size_t len,
                                                    void* user_ctx),
                                     void* user_ctx);

  /* 单调时钟（纳秒） */
  uint64_t (*now_ns)(void);
} netio_host_api_v1;

/* 插件必须导出的符号（静态注册与动态加载共用同一约定）： */
typedef netio_plugin_manifest_v1 (*netio_plugin_query_manifest_fn)(void);
typedef netio_error_t (*netio_plugin_init_fn)(const netio_host_api_v1* host, size_t host_size);
typedef void (*netio_plugin_shutdown_fn)(void);

#ifdef __cplusplus
}
#endif

#endif /* NETIO_PLUGIN_H_ */

// NetIO public API: netio/plugin/plugin_registry.h (T069)
// 插件注册表与宿主 API：加载静态/动态插件（C ABI，见 plugin.h），
// 校验 ABI/manifest → 调用 init(host_api) → 插件经 host_api 注册 Codec / 指标导出器 / 日志 sink。
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "netio/base/error.h"
#include "netio/plugin/plugin.h"

namespace netio {

struct PluginInfo {
  std::string name;
  std::string version;
  std::string vendor;
  std::uint32_t capabilities = 0;
  std::string source;  // "static" 或动态库路径
};

class PluginRegistry {
 public:
  static PluginRegistry& Instance();

  PluginRegistry();
  ~PluginRegistry();
  PluginRegistry(const PluginRegistry&) = delete;
  PluginRegistry& operator=(const PluginRegistry&) = delete;

  using ManifestFn = netio_plugin_query_manifest_fn;
  using InitFn = netio_plugin_init_fn;
  using ShutdownFn = netio_plugin_shutdown_fn;

  // 加载静态插件：query() 取 manifest → 校验 ABI/尺寸 → init(host_api) → 记录。
  // 失败：空符号 kInvalidArgument；ABI 不匹配 kAbiMismatch；重名 kInvalidState；
  //       init 返回非 OK kPluginError（并回滚已注册的 codec）。
  Result<PluginInfo> Load(ManifestFn query, InitFn init, ShutdownFn shutdown,
                          std::string source = "static");

  // 动态加载（dlopen 三个约定符号）。需编译期启用 -DNETIO_ENABLE_DYN_PLUGIN=ON，
  // 否则返回 kUnsupported。
  Result<PluginInfo> LoadSharedLibrary(const std::string& path);

  // 逆序调用各插件 shutdown，注销其注册的协议，关闭动态库句柄；幂等。
  // 注意：已创建并仍存活的 Codec 实例不受影响（vtable 生命周期至注册表析构）。
  void UnloadAll();

  std::vector<PluginInfo> plugins() const;
  std::size_t size() const;

  // 宿主日志路由：转发到所有注册 sink；无 sink 时写 stderr。
  void Log(int level, const std::string& message);

  // 拼接所有导出器的 Prometheus 文本快照。
  std::string CollectExports();

  const netio_host_api_v1* host_api() const { return &host_api_; }

 private:
  struct Exporter {
    std::string name;
    std::size_t (*snapshot)(char*, std::size_t, void*) = nullptr;
    void* user_ctx = nullptr;
  };
  struct LogSink {
    void (*on_log)(int, const char*, std::size_t, void*) = nullptr;
    void* user_ctx = nullptr;
  };
  struct LoadedPlugin {
    PluginInfo info;
    ShutdownFn shutdown = nullptr;
    std::vector<std::string> registered_codecs;
    void* dl_handle = nullptr;
  };

  // host_api 函数指针实现
  static void HostLog(int level, const char* msg, std::size_t len);
  static netio_error_t HostRegisterCodec(const netio_codec_v1* codec);
  static netio_error_t HostRegisterExporter(const char* name,
                                            std::size_t (*snapshot)(char*, std::size_t, void*),
                                            void* user_ctx);
  static netio_error_t HostRegisterLogSink(void (*on_log)(int, const char*, std::size_t, void*),
                                           void* user_ctx);
  static std::uint64_t HostNowNs();

  netio_error_t DoRegisterCodec(const netio_codec_v1* codec);

  mutable std::mutex mu_;
  std::vector<LoadedPlugin> loaded_;
  std::vector<Exporter> exporters_;
  std::vector<LogSink> sinks_;
  // 插件 vtable 副本与名称存储（生命周期 = 注册表；供 CAbiCodec 引用）
  std::vector<std::unique_ptr<netio_codec_v1>> codec_vtables_;
  std::deque<std::string> codec_name_storage_;
  // 加载期（init 调用期间）收集的 codec 名称
  bool loading_ = false;
  std::vector<std::string> loading_codecs_;
  netio_host_api_v1 host_api_{};
};

}  // namespace netio

// Prometheus 导出器示例（T064）：静态 C ABI 插件注册自定义导出器 + 管理端点暴露 /metrics。
// 用法：netio_prometheus_exporter [--listen 127.0.0.1:9100]
// 查看：curl http://127.0.0.1:9100/metrics   （以及 /health）
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "netio/obs/metrics.h"
#include "netio/plugin/plugin_registry.h"
#include "netio/sdk/metrics_endpoint.h"

using namespace netio;

namespace {

std::size_t PluginSnapshot(char* buf, std::size_t cap, void* /*ctx*/) {
  static const char kText[] = "netio_example_plugin_up 1\n";
  const std::size_t full = sizeof(kText) - 1;
  const std::size_t w = full < cap ? full : cap;
  std::memcpy(buf, kText, w);
  return full;
}

netio_error_t PluginInit(const netio_host_api_v1* host, std::size_t host_size) {
  if (host == nullptr || host_size < sizeof(netio_host_api_v1)) {
    return NETIO_ERR_ABI_MISMATCH;
  }
  return host->register_exporter("example_exporter", &PluginSnapshot, nullptr);
}

netio_plugin_manifest_v1 QueryManifest() {
  netio_plugin_manifest_v1 m{};
  m.struct_size = sizeof(m);
  m.abi_version = NETIO_PLUGIN_ABI_VERSION;
  m.name = "example_prometheus_exporter";
  m.version = "1.0.0";
  m.vendor = "netio-examples";
  m.capabilities = NETIO_CAP_EXPORTER;
  m.requires_host_api_size = sizeof(netio_host_api_v1);
  return m;
}

std::atomic<bool> g_stop{false};
void OnSignal(int /*sig*/) {
  g_stop.store(true);
}

}  // namespace

int main(int argc, char** argv) {
  std::string addr = "127.0.0.1:9100";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    }
  }

  const auto loaded = PluginRegistry::Instance().Load(&QueryManifest, &PluginInit, nullptr);
  if (!loaded.ok()) {
    std::fprintf(stderr, "netio_prometheus_exporter: plugin load failed\n");
    return 1;
  }

  // 演示宿主动态指标
  Gauge* const up = MetricsRegistry::Instance().RegisterGauge("netio_example_exporter_up");
  up->Set(1);

  MetricsEndpoint endpoint(addr, [](const std::string& path) -> std::string {
    if (path != "/metrics") {
      return {};
    }
    std::string out = MetricsRegistry::Instance().ExportPrometheus();
    out += PluginRegistry::Instance().CollectExports();
    return out;
  });
  const Result<void> started = endpoint.Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_prometheus_exporter: endpoint start failed\n");
    return 1;
  }
  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);
  std::printf("netio_prometheus_exporter: http://%s/metrics\n", endpoint.listen_addr().c_str());
  std::fflush(stdout);

  while (!g_stop.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  endpoint.Stop();
  PluginRegistry::Instance().UnloadAll();
  return 0;
}

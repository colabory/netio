// 生产模板示例（T085）：配置文件 + 环境变量覆盖 + NetServer Builder.Config +
// 管理端点 /metrics + 信号优雅关闭。可作为新服务的起点。
// 用法：netio_production_template [--config server.conf]
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "netio/base/config.h"
#include "netio/sdk/metrics_endpoint.h"
#include "netio/sdk/net_server.h"

using namespace netio;

int main(int argc, char** argv) {
  std::string config_path = "server.conf";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      config_path = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf("usage: netio_production_template [--config server.conf]\n");
      return 0;
    }
  }

  Config cfg;
  cfg.EnableEnvOverrides(true);  // NETIO_SERVER_LISTEN 等环境变量优先于文件
  const auto loaded = cfg.LoadFile(config_path);
  if (!loaded.ok()) {
    std::fprintf(stderr, "netio_production_template: cannot load config '%s'\n",
                 config_path.c_str());
    return 1;
  }

  // Builder.Config 应用配置键（listen/io_threads/protocol/水印/背压/超时/指标等）
  auto server = NetServer::Builder()
                    .ApplyConfig(cfg)
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* byte_msg = dynamic_cast<ByteMessage*>(msg.get());
                      if (byte_msg == nullptr) {
                        return Error{ErrorCode::kProtocolError, 0, "unexpected message type"};
                      }
                      // 业务放这里：此处演示回显
                      return SendMessage(conn, std::make_unique<ByteMessage>(byte_msg->payload));
                    })
                    .Build();

  const Result<void> started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_production_template: server start failed: %.*s\n",
                 static_cast<int>(ToString(started.error().code).size()),
                 ToString(started.error().code).data());
    return 1;
  }

  // 控制面端点（可选）：/metrics 合并内置指标 + 插件导出器；/health 内置
  std::unique_ptr<MetricsEndpoint> endpoint;
  const std::string control_listen = cfg.GetOr<std::string>("control.listen", "");
  if (!control_listen.empty()) {
    endpoint = std::make_unique<MetricsEndpoint>(control_listen,
                                                 [&server](const std::string& path) -> std::string {
                                                   if (path != "/metrics") {
                                                     return {};
                                                   }
                                                   return server->RenderMetrics();
                                                 });
    const Result<void> er = endpoint->Start();
    if (!er.ok()) {
      std::fprintf(stderr, "netio_production_template: control endpoint start failed\n");
      const auto shutdown_result = server->GracefulShutdown();
      (void)shutdown_result;
      return 1;
    }
  }

  std::printf("netio_production_template: data=%s control=%s\n", server->listen_addr().c_str(),
              endpoint != nullptr ? endpoint->listen_addr().c_str() : "(disabled)");
  std::fflush(stdout);

  server->Wait();  // SIGINT / SIGTERM → GracefulShutdown
  if (endpoint != nullptr) {
    endpoint->Stop();
  }
  std::printf("netio_production_template: shutdown complete\n");
  return 0;
}

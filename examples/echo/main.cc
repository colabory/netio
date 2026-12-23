// NetIO echo 示例（T084）：LengthField 协议回显服务。
// 用法：netio_echo [--listen 0.0.0.0:9000] [--threads N]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "netio/sdk/net_server.h"

int main(int argc, char** argv) {
  using namespace netio;

  std::string addr = "0.0.0.0:9000";
  std::size_t threads = 2;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    } else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
      threads = static_cast<std::size_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf("usage: netio_echo [--listen ip:port] [--threads N]\n");
      return 0;
    }
  }

  auto server = NetServer::Builder()
                    .Listen(addr)
                    .IoThreads(threads)
                    .Protocol("length_field")
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* byte_msg = dynamic_cast<ByteMessage*>(msg.get());
                      if (byte_msg == nullptr) {
                        return Error{ErrorCode::kProtocolError, 0, "unexpected message type"};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(byte_msg->payload));
                    })
                    .Build();

  const Result<void> started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_echo: start failed: %.*s\n",
                 static_cast<int>(ToString(started.error().code).size()),
                 ToString(started.error().code).data());
    return 1;
  }
  std::printf("netio_echo listening on %s (threads=%zu)\n", server->listen_addr().c_str(), threads);
  std::fflush(stdout);

  server->Wait();  // SIGINT / SIGTERM 触发优雅关闭
  std::printf("netio_echo: shutdown complete\n");
  return 0;
}

// NetIO TLS 回显示例（服务端，T2xx）：TlsContext + NetServer::Builder::TransportFactory。
// 用法：netio_tls_echo_server --cert cert.pem --key key.pem
//         [--listen 127.0.0.1:9443] [--threads 2]
//         [--alpn netio-v1,http/1.1] [--mtls --ca ca.pem]
//   --mtls        要求并校验客户端证书（证书由 --ca 信任；缺省用系统 CA）
//   --alpn a,b    服务端接受并优先选择 a,b 中与客户端提议的首个交集
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "netio/net/tcp_transport.h"
#include "netio/sdk/net_server.h"
#include "netio/tls/tls_context.h"
#include "netio/tls/tls_transport.h"

namespace {

std::vector<std::string> SplitComma(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
}

void PrintUsage() {
  std::printf(
      "usage: netio_tls_echo_server --cert FILE --key FILE [--listen ip:port] [--threads N]\n"
      "       [--alpn a,b] [--mtls] [--ca FILE]\n");
}

}  // namespace

int main(int argc, char** argv) {
  using namespace netio;

  std::string addr = "127.0.0.1:9443";
  std::size_t threads = 2;
  TlsContext::Options opt;
  bool mtls = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--cert") == 0 && i + 1 < argc) {
      opt.cert_file = argv[++i];
    } else if (std::strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
      opt.key_file = argv[++i];
    } else if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    } else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
      threads = static_cast<std::size_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (std::strcmp(argv[i], "--alpn") == 0 && i + 1 < argc) {
      opt.alpn_protocols = SplitComma(argv[++i]);
    } else if (std::strcmp(argv[i], "--mtls") == 0) {
      mtls = true;
    } else if (std::strcmp(argv[i], "--ca") == 0 && i + 1 < argc) {
      opt.ca_file = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0) {
      PrintUsage();
      return 0;
    }
  }
  if (opt.cert_file.empty() || opt.key_file.empty()) {
    PrintUsage();
    return 1;
  }
  opt.require_client_cert = mtls;

  auto ctx_r = TlsContext::CreateServer(opt);
  if (!ctx_r.ok()) {
    std::fprintf(stderr, "tls_echo_server: TLS context failed: %s\n",
                 std::string(ToString(ctx_r.error().code)).c_str());
    return 1;
  }
  auto tls_ctx = ctx_r.value();

  auto server =
      NetServer::Builder()
          .Listen(addr)
          .IoThreads(threads)
          .Protocol("length_field")
          .TransportFactory([tls_ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
            auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
            auto tls = TlsTransport::Create(tls_ctx, std::move(tcp), true);
            if (!tls.ok()) {
              return nullptr;
            }
            return std::move(tls.value());
          })
          .On([](RequestContext& ctx, MessagePtr msg) -> Error {
            auto* b = dynamic_cast<ByteMessage*>(msg.get());
            if (b == nullptr) {
              return Error{};
            }
            return ctx.Reply(std::make_unique<ByteMessage>(b->payload));
          })
          .Build();
  const auto started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "tls_echo_server: start failed: %s\n",
                 std::string(ToString(started.error().code)).c_str());
    return 1;
  }
  std::printf("netio_tls_echo_server listening on %s (tls=on mtls=%d alpn=%s)\n",
              server->listen_addr().c_str(), mtls ? 1 : 0,
              opt.alpn_protocols.empty() ? "-" : opt.alpn_protocols.front().c_str());
  std::fflush(stdout);
  server->Wait();  // SIGINT / SIGTERM 触发优雅关闭
  std::printf("netio_tls_echo_server: shutdown complete\n");
  return 0;
}

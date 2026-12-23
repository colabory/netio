// NetIO TLS 回显示例（客户端，T2xx）：TlsContext + NetClient::Options::transport_factory。
// 用法：netio_tls_echo_client --connect 127.0.0.1:9443 [--message hello]
//         [--insecure | --ca ca.pem [--server-name HOST]]
//         [--cert FILE --key FILE] [--alpn a,b] [--disable-session-reuse]
// 退出码：0 成功回显；1 用法/参数错误；2 连接或握手失败；3 回显超时。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "netio/net/tcp_transport.h"
#include "netio/sdk/net_client.h"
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

}  // namespace

int main(int argc, char** argv) {
  using namespace netio;
  using std::chrono::milliseconds;

  std::string addr = "127.0.0.1:9443";
  std::string message = "hello-tls";
  bool insecure = false;
  TlsContext::Options opt;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--connect") == 0 && i + 1 < argc) {
      addr = argv[++i];
    } else if (std::strcmp(argv[i], "--message") == 0 && i + 1 < argc) {
      message = argv[++i];
    } else if (std::strcmp(argv[i], "--insecure") == 0) {
      insecure = true;
    } else if (std::strcmp(argv[i], "--ca") == 0 && i + 1 < argc) {
      opt.ca_file = argv[++i];
    } else if (std::strcmp(argv[i], "--server-name") == 0 && i + 1 < argc) {
      opt.server_name = argv[++i];
    } else if (std::strcmp(argv[i], "--cert") == 0 && i + 1 < argc) {
      opt.cert_file = argv[++i];
    } else if (std::strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
      opt.key_file = argv[++i];
    } else if (std::strcmp(argv[i], "--alpn") == 0 && i + 1 < argc) {
      opt.alpn_protocols = SplitComma(argv[++i]);
    } else if (std::strcmp(argv[i], "--disable-session-reuse") == 0) {
      opt.enable_session_reuse = false;
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf(
          "usage: netio_tls_echo_client --connect ip:port [--message TEXT]\n"
          "       [--insecure | --ca FILE [--server-name HOST]] [--cert FILE --key FILE]\n"
          "       [--alpn a,b] [--disable-session-reuse]\n");
      return 0;
    }
  }
  opt.verify_peer = !insecure;
  auto ctx_r = TlsContext::CreateClient(opt);
  if (!ctx_r.ok()) {
    std::fprintf(stderr, "tls_echo_client: TLS context failed: %s\n",
                 std::string(ToString(ctx_r.error().code)).c_str());
    return 1;
  }
  auto ctx = ctx_r.value();

  NetClient::Options copt;
  copt.addr = addr;
  copt.max_reconnect_attempts = 0;
  copt.transport_factory = [ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
    auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
    auto tls = TlsTransport::Create(ctx, std::move(tcp), false);
    if (!tls.ok()) {
      return nullptr;
    }
    return std::move(tls.value());
  };
  NetClient client(copt);

  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  std::mutex mu;
  std::condition_variable cv;
  std::string reply;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnDisconnected([&](CloseReason) {
    disconnected.fetch_add(1);
    cv.notify_all();  // 唤醒等待解除（例如 mTLS 被服务端拒绝后的断开）
  });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      reply = b->payload;
      cv.notify_all();
    }
  });
  if (!client.Connect().ok()) {
    std::fprintf(stderr, "tls_echo_client: connect failed\n");
    return 2;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (connected.load() == 0 && disconnected.load() == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  if (connected.load() == 0) {
    std::fprintf(stderr, "tls_echo_client: TLS connect/handshake failed\n");
    client.Disconnect();
    return 2;
  }
  if (!client.Send(ByteMessage(message)).ok()) {
    std::fprintf(stderr, "tls_echo_client: send failed\n");
    client.Disconnect();
    return 2;
  }
  bool got = false;
  bool rejected = false;
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait_for(lock, std::chrono::seconds(5),
                [&] { return !reply.empty() || disconnected.load() > 0; });
    got = !reply.empty();
    rejected = !got && disconnected.load() > 0;
  }
  if (!got) {
    // TLS1.3 客户端可能在收到服务端证书校验失败告警前先完成本地握手：以断开为准判定被拒绝。
    std::fprintf(stderr, "tls_echo_client: %s\n",
                 rejected ? "connection rejected by peer (handshake/certificate)" : "echo timeout");
    client.Disconnect();
    return rejected ? 2 : 3;
  }
  std::printf("netio_tls_echo_client: sent=\"%s\" received=\"%s\"\n", message.c_str(),
              reply.c_str());
  client.Disconnect();
  return reply == message ? 0 : 1;
}

// T202 TLS 接入 SDK 集成测试（仅 -DNETIO_WITH_TLS=ON 时构建）：
// NetServer::Builder().TransportFactory(TLS) + 统一 On(AppHandler) 回显；
// NetClient::Options::transport_factory(TLS) 完成 Send / Request 往返与优雅断开。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "netio/net/tcp_transport.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"
#include "netio/tls/tls_context.h"
#include "netio/tls/tls_transport.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

std::string CertPath(const char* name) {
  return std::string(NETIO_TEST_TLS_DIR) + "/" + name;
}

std::shared_ptr<TlsContext> MakeServerCtx() {
  TlsContext::Options opt;
  opt.cert_file = CertPath("test_cert.pem");
  opt.key_file = CertPath("test_key.pem");
  auto r = TlsContext::CreateServer(opt);
  EXPECT_TRUE(r.ok());
  return r.ok() ? r.value() : nullptr;
}

std::shared_ptr<TlsContext> MakeClientCtx() {
  TlsContext::Options opt;
  opt.verify_peer = false;
  auto r = TlsContext::CreateClient(opt);
  EXPECT_TRUE(r.ok());
  return r.ok() ? r.value() : nullptr;
}

template <typename Fn>
bool WaitUntil(Fn&& cond, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 1) {
    if (cond()) {
      return true;
    }
    std::this_thread::sleep_for(milliseconds(1));
  }
  return cond();
}

TEST(NetServerTlsTest, TlsTransportFactoryWithAppHandlerAndClientRequest) {
  auto server_ctx = MakeServerCtx();
  ASSERT_NE(server_ctx, nullptr);

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .TransportFactory(
                        [server_ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
                          auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
                          auto tls = TlsTransport::Create(server_ctx, std::move(tcp), true);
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
  ASSERT_TRUE(server->Start().ok());

  auto client_ctx = MakeClientCtx();
  ASSERT_NE(client_ctx, nullptr);
  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.max_reconnect_attempts = 0;
  opt.transport_factory = [client_ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
    auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
    auto tls = TlsTransport::Create(client_ctx, std::move(tcp), false);
    if (!tls.ok()) {
      return nullptr;
    }
    return std::move(tls.value());
  };
  NetClient client(opt);

  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  std::mutex mu;
  std::condition_variable cv;
  std::string push_message;
  Error req_error{};
  bool req_done = false;
  std::string req_value;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      push_message = b->payload;
      cv.notify_all();  // 持锁通知
    }
  });

  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(WaitUntil([&] { return connected.load() == 1; }));

  // 1) 统一 handler 回显推送消息（TLS 通道）
  ASSERT_TRUE(client.Send(ByteMessage("tls-hello")).ok());
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return push_message == "tls-hello"; }));
  }

  // 2) Request 往返（id 前缀由回显原样带回）
  ASSERT_TRUE(client
                  .Request(
                      ByteMessage("req-1"),
                      [&](Result<MessagePtr> r) {
                        {
                          std::lock_guard<std::mutex> lock(mu);
                          req_done = true;
                          if (r.ok()) {
                            auto* b = dynamic_cast<ByteMessage*>(r.value().get());
                            req_value = b != nullptr ? b->payload : std::string();
                          } else {
                            req_error = r.error();
                          }
                          cv.notify_all();  // 持锁通知
                        }
                      },
                      milliseconds(3000))
                  .ok());
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return req_done; }));
    ASSERT_TRUE(req_error.ok());
    EXPECT_EQ(req_value, "req-1");
  }

  // 3) 优雅关闭 → 客户端断开
  ASSERT_TRUE(server->GracefulShutdown().ok());
  ASSERT_TRUE(WaitUntil([&] { return disconnected.load() >= 1; }));
  EXPECT_FALSE(client.connected());
  client.Disconnect();
}

// T2xx：mTLS 经 SDK 传输工厂（服务端要求并校验客户端证书）。
TEST(NetServerTlsTest, MutualTlsThroughSdkTransportFactory) {
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  sopt.require_client_cert = true;
  sopt.ca_file = CertPath("test_cert.pem");
  auto server_ctx_r = TlsContext::CreateServer(sopt);
  ASSERT_TRUE(server_ctx_r.ok());
  auto server_ctx = server_ctx_r.value();

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .TransportFactory(
                        [server_ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
                          auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
                          auto tls = TlsTransport::Create(server_ctx, std::move(tcp), true);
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
  ASSERT_TRUE(server->Start().ok());

  // 1) 有效客户端证书（受 ca_file 信任）→ 回显成功
  {
    TlsContext::Options copt;
    copt.cert_file = CertPath("test_cert.pem");
    copt.key_file = CertPath("test_key.pem");
    auto client_ctx_r = TlsContext::CreateClient(copt);
    ASSERT_TRUE(client_ctx_r.ok());
    auto client_ctx = client_ctx_r.value();
    NetClient::Options opt;
    opt.addr = server->listen_addr();
    opt.max_reconnect_attempts = 0;
    opt.transport_factory = [client_ctx](EventLoop* loop,
                                         Socket sock) -> std::unique_ptr<Transport> {
      auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
      auto tls = TlsTransport::Create(client_ctx, std::move(tcp), false);
      if (!tls.ok()) {
        return nullptr;
      }
      return std::move(tls.value());
    };
    NetClient client(opt);
    std::atomic<int> connected{0};
    std::mutex mu;
    std::condition_variable cv;
    std::string push_message;
    client.SetOnConnected([&] { connected.fetch_add(1); });
    client.SetOnMessage([&](MessagePtr msg) {
      auto* b = dynamic_cast<ByteMessage*>(msg.get());
      if (b == nullptr) {
        return;
      }
      {
        std::lock_guard<std::mutex> lock(mu);
        push_message = b->payload;
        cv.notify_all();
      }
    });
    ASSERT_TRUE(client.Connect().ok());
    ASSERT_TRUE(WaitUntil([&] { return connected.load() == 1; }));
    ASSERT_TRUE(client.Send(ByteMessage("mtls-hi")).ok());
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return push_message == "mtls-hi"; }));
    lock.unlock();
    client.Disconnect();
  }

  // 2) 不受信客户端证书 → 服务端拒绝握手：无回显且连接断开
  {
    TlsContext::Options copt;
    copt.cert_file = CertPath("wrong_cert.pem");
    copt.key_file = CertPath("wrong_key.pem");
    auto client_ctx_r = TlsContext::CreateClient(copt);
    ASSERT_TRUE(client_ctx_r.ok());
    auto client_ctx = client_ctx_r.value();
    NetClient::Options opt;
    opt.addr = server->listen_addr();
    opt.max_reconnect_attempts = 0;
    opt.transport_factory = [client_ctx](EventLoop* loop,
                                         Socket sock) -> std::unique_ptr<Transport> {
      auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
      auto tls = TlsTransport::Create(client_ctx, std::move(tcp), false);
      if (!tls.ok()) {
        return nullptr;
      }
      return std::move(tls.value());
    };
    NetClient client(opt);
    std::atomic<int> disconnected{0};
    std::atomic<int> messages{0};
    client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
    client.SetOnMessage([&](MessagePtr) { messages.fetch_add(1); });
    ASSERT_TRUE(client.Connect().ok());
    ASSERT_TRUE(WaitUntil([&] { return disconnected.load() >= 1; }, 5000));
    (void)client.Send(ByteMessage("should-not-echo"));
    EXPECT_EQ(messages.load(), 0);
    client.Disconnect();
  }

  const auto sr = server->GracefulShutdown();
  (void)sr;
}

// T2xx：ALPN 协商经 SDK 传输工厂（服务端偏好优先）。
TEST(NetServerTlsTest, AlpnNegotiationThroughSdkTransportFactory) {
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  sopt.alpn_protocols = {"netio-v1", "http/1.1"};
  auto server_ctx_r = TlsContext::CreateServer(sopt);
  ASSERT_TRUE(server_ctx_r.ok());
  auto server_ctx = server_ctx_r.value();
  TlsContext::Options copt;
  copt.alpn_protocols = {"http/1.1", "netio-v1"};
  auto client_ctx_r = TlsContext::CreateClient(copt);
  ASSERT_TRUE(client_ctx_r.ok());
  auto client_ctx = client_ctx_r.value();

  struct Capture {
    std::mutex mu;
    TlsTransport* transport = nullptr;
  };
  auto capture = std::make_shared<Capture>();

  auto server =
      NetServer::Builder()
          .Listen("127.0.0.1:0")
          .IoThreads(1)
          .SignalHandlers(false)
          .Protocol("length_field")
          .TransportFactory(
              [server_ctx, capture](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
                auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
                auto tls = TlsTransport::Create(server_ctx, std::move(tcp), true);
                if (!tls.ok()) {
                  return nullptr;
                }
                {
                  std::lock_guard<std::mutex> lock(capture->mu);
                  capture->transport = tls.value().get();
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
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.max_reconnect_attempts = 0;
  opt.transport_factory = [client_ctx](EventLoop* loop, Socket sock) -> std::unique_ptr<Transport> {
    auto tcp = std::make_unique<TcpTransport>(loop, std::move(sock));
    auto tls = TlsTransport::Create(client_ctx, std::move(tcp), false);
    if (!tls.ok()) {
      return nullptr;
    }
    return std::move(tls.value());
  };
  NetClient client(opt);
  std::atomic<int> connected{0};
  std::mutex mu;
  std::condition_variable cv;
  std::string push_message;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      push_message = b->payload;
      cv.notify_all();
    }
  });
  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(WaitUntil([&] { return connected.load() == 1; }));
  ASSERT_TRUE(client.Send(ByteMessage("alpn-hi")).ok());
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return push_message == "alpn-hi"; }));
  }
  {
    std::lock_guard<std::mutex> lock(capture->mu);
    ASSERT_NE(capture->transport, nullptr);
    EXPECT_EQ(capture->transport->selected_alpn(), "netio-v1");
  }
  client.Disconnect();
  const auto sr = server->GracefulShutdown();
  (void)sr;
}

}  // namespace
}  // namespace netio

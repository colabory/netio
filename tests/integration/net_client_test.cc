// T078/T079 NetClient 集成测试：连接/收发/重连/失败语义。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "netio/sdk/net_client.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

bool PumpOnce(EventLoop& loop, int ms) {
  const auto r = loop.ScheduleTimer(milliseconds(ms), [] {});
  if (!r.ok()) {
    return false;
  }
  loop.RunOnce();
  return true;
}

template <typename Fn>
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 2) {
    if (cond()) {
      return true;
    }
    if (!PumpOnce(loop, 2)) {
      return false;
    }
  }
  return cond();
}

// 最小原始字节回显服务端（由测试 loop 驱动）。
class EchoTestServer {
 public:
  explicit EchoTestServer(EventLoop& loop) : loop_(loop), acceptor_(&loop, "127.0.0.1:0") {}

  bool Start() {
    return acceptor_
        .Start([this](Socket s, const std::string&) {
          auto transport = std::make_unique<TcpTransport>(&loop_, std::move(s));
          auto conn = Connection::Create(&loop_, std::move(transport));
          if (conn == nullptr) {
            return;
          }
          conn->SetReadCallback([](Connection* c, BufferView data) {
            const auto r = c->Send(data);  // 原始字节回显
            (void)r;
          });
          conns_.push_back(std::move(conn));
        })
        .ok();
  }

  std::string addr() const { return acceptor_.listen_addr(); }
  std::vector<std::shared_ptr<Connection>>& conns() { return conns_; }

 private:
  EventLoop& loop_;
  Acceptor acceptor_;
  std::vector<std::shared_ptr<Connection>> conns_;
};

TEST(NetClientTest, ConnectSendReceiveAndDisconnect) {
  EventLoop loop;
  EchoTestServer server(loop);
  ASSERT_TRUE(server.Start());

  NetClient::Options opt;
  opt.addr = server.addr();
  NetClient client(opt);

  std::atomic<int> connected_count{0};
  std::mutex mu;
  std::vector<std::string> messages;
  client.SetOnConnected([&] { connected_count.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu);
    messages.push_back(b->payload);
  });

  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected_count.load() == 1; }, 3000));
  EXPECT_TRUE(client.connected());
  EXPECT_EQ(client.Connect().error().code, ErrorCode::kInvalidState);

  const auto sent = client.Send(ByteMessage("hello-client"));
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        std::lock_guard<std::mutex> lock(mu);
        return messages.size() >= 1 && messages[0] == "hello-client";
      },
      3000));

  client.Disconnect();
  EXPECT_FALSE(client.connected());
  for (auto& c : server.conns()) {
    c->Close();
  }
}

TEST(NetClientTest, ReconnectsAfterServerClosesConnection) {
  EventLoop loop;
  EchoTestServer server(loop);
  ASSERT_TRUE(server.Start());

  NetClient::Options opt;
  opt.addr = server.addr();
  opt.reconnect_min_backoff = milliseconds(30);
  opt.reconnect_max_backoff = milliseconds(60);
  NetClient client(opt);

  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
  client.SetOnMessage([](MessagePtr) {});

  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected.load() == 1; }, 3000));
  ASSERT_TRUE(PumpUntil(loop, [&] { return server.conns().size() == 1u; }, 1000));

  // 服务端主动断开 → 客户端触发 disconnected 并自动重连
  server.conns()[0]->Close();
  ASSERT_TRUE(PumpUntil(loop, [&] { return disconnected.load() >= 1; }, 2000));
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected.load() == 2; }, 3000));
  ASSERT_TRUE(PumpUntil(loop, [&] { return server.conns().size() == 2u; }, 1000));

  client.Disconnect();
  for (auto& c : server.conns()) {
    c->Close();
  }
}

TEST(NetClientTest, SendBeforeConnectIsRejected) {
  NetClient::Options opt;
  opt.addr = "127.0.0.1:1";
  NetClient client(opt);
  const auto r = client.Send(ByteMessage("x"));
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().status, SendResult::Status::kRejected);
  EXPECT_EQ(r.value().error.code, ErrorCode::kConnectionClosed);
}

TEST(NetClientTest, ConnectRejectsEmptyAddr) {
  NetClient client;
  const auto r = client.Connect();
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(NetClientTest, PermanentFailureReportsDisconnectedOnce) {
  EventLoop loop;
  // 取一个已关闭的本地端口
  auto probe = Socket::CreateTcp();
  ASSERT_TRUE(probe.ok());
  const auto bind_addr = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(bind_addr.ok());
  ASSERT_TRUE(probe.value().Bind(bind_addr.value()).ok());
  const auto local = probe.value().LocalAddr();
  ASSERT_TRUE(local.ok());
  probe.value().Close();

  NetClient::Options opt;
  opt.addr = FormatIpv4Endpoint(local.value());
  opt.reconnect_min_backoff = milliseconds(10);
  opt.reconnect_max_backoff = milliseconds(20);
  opt.max_reconnect_attempts = 1;
  opt.connect_timeout = milliseconds(500);
  NetClient client(opt);

  std::atomic<int> disconnected{0};
  client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
  ASSERT_TRUE(client.Connect().ok());

  ASSERT_TRUE(PumpUntil(loop, [&] { return disconnected.load() >= 1; }, 3000));
  // 再次推进时间：不应重复回调（永久失败仅报一次）
  PumpUntil(loop, [] { return false; }, 100);
  EXPECT_EQ(disconnected.load(), 1);
  EXPECT_FALSE(client.connected());
  client.Disconnect();
}

// 静默服务端：接受连接但不回显（用于超时/断开语义测试）。
class SilentTestServer {
 public:
  explicit SilentTestServer(EventLoop& loop) : loop_(loop), acceptor_(&loop, "127.0.0.1:0") {}

  bool Start() {
    return acceptor_
        .Start([this](Socket s, const std::string&) {
          auto transport = std::make_unique<TcpTransport>(&loop_, std::move(s));
          auto conn = Connection::Create(&loop_, std::move(transport));
          if (conn != nullptr) {
            conns_.push_back(std::move(conn));
          }
        })
        .ok();
  }
  std::string addr() const { return acceptor_.listen_addr(); }
  std::vector<std::shared_ptr<Connection>>& conns() { return conns_; }

 private:
  EventLoop& loop_;
  Acceptor acceptor_;
  std::vector<std::shared_ptr<Connection>> conns_;
};

TEST(NetClientTest, RequestResponseMatchedByCorrelatedId) {
  EventLoop loop;
  EchoTestServer server(loop);
  ASSERT_TRUE(server.Start());

  NetClient::Options opt;
  opt.addr = server.addr();
  NetClient client(opt);
  std::atomic<int> connected{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnMessage([](MessagePtr) {});
  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected.load() == 1; }, 3000));

  std::mutex mu;
  std::vector<std::string> replies;
  for (int i = 0; i < 3; ++i) {
    const Error e = client.Request(
        ByteMessage("query-" + std::to_string(i)),
        [&](Result<MessagePtr> r) {
          std::lock_guard<std::mutex> lock(mu);
          if (r.ok()) {
            auto* b = dynamic_cast<ByteMessage*>(r.value().get());
            replies.push_back(b != nullptr ? b->payload : std::string());
          }
        },
        milliseconds(2000));
    ASSERT_TRUE(e.ok());
  }
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        std::lock_guard<std::mutex> lock(mu);
        return replies.size() == 3;
      },
      3000));
  EXPECT_EQ(replies[0], "query-0");
  EXPECT_EQ(replies[1], "query-1");
  EXPECT_EQ(replies[2], "query-2");

  client.Disconnect();
  for (auto& c : server.conns()) {
    c->Close();
  }
}

TEST(NetClientTest, RequestBeforeConnectAndNullCallbackRejected) {
  NetClient::Options opt;
  opt.addr = "127.0.0.1:1";
  NetClient client(opt);
  bool called = false;
  const Error e = client.Request(
      ByteMessage("q"), [&](Result<MessagePtr>) { called = true; }, milliseconds(100));
  EXPECT_EQ(e.code, ErrorCode::kConnectionClosed);
  EXPECT_FALSE(called);

  const Error null_cb = client.Request(ByteMessage("q"), nullptr, milliseconds(100));
  EXPECT_EQ(null_cb.code, ErrorCode::kInvalidArgument);
}

TEST(NetClientTest, PendingRequestTimesOutAndFailsOnDisconnect) {
  EventLoop loop;
  SilentTestServer server(loop);
  ASSERT_TRUE(server.Start());

  NetClient::Options opt;
  opt.addr = server.addr();
  opt.reconnect_min_backoff = milliseconds(30);
  opt.reconnect_max_backoff = milliseconds(60);
  NetClient client(opt);
  std::atomic<int> connected{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnMessage([](MessagePtr) {});
  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected.load() == 1; }, 3000));
  ASSERT_TRUE(PumpUntil(loop, [&] { return server.conns().size() == 1u; }, 1000));

  // 1) 超时（40ms）
  std::atomic<int> calls{0};
  std::atomic<int> code{static_cast<int>(ErrorCode::kOk)};
  ASSERT_TRUE(client
                  .Request(
                      ByteMessage("q1"),
                      [&](Result<MessagePtr> r) {
                        if (!r.ok()) {
                          code.store(static_cast<int>(r.error().code));
                        }
                        calls.fetch_add(1);
                      },
                      milliseconds(40))
                  .ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return calls.load() >= 1; }, 2000));
  EXPECT_EQ(code.load(), static_cast<int>(ErrorCode::kTimeout));

  // 2) 连接关闭时 pending 请求以 kConnectionClosed 失败
  calls.store(0);
  code.store(static_cast<int>(ErrorCode::kOk));
  ASSERT_TRUE(client
                  .Request(
                      ByteMessage("q2"),
                      [&](Result<MessagePtr> r) {
                        if (!r.ok()) {
                          code.store(static_cast<int>(r.error().code));
                        }
                        calls.fetch_add(1);
                      },
                      milliseconds(2000))
                  .ok());
  server.conns()[0]->Close();
  ASSERT_TRUE(PumpUntil(loop, [&] { return calls.load() >= 1; }, 2000));
  EXPECT_EQ(code.load(), static_cast<int>(ErrorCode::kConnectionClosed));

  client.Disconnect();
  for (auto& c : server.conns()) {
    c->Close();
  }
}

TEST(NetClientTest, HeartbeatSendsPeriodicEmptyFrames) {
  EventLoop loop;
  EchoTestServer server(loop);
  ASSERT_TRUE(server.Start());

  NetClient::Options opt;
  opt.addr = server.addr();
  opt.heartbeat_interval = milliseconds(40);
  NetClient client(opt);
  std::atomic<int> connected{0};
  std::atomic<int> empty_frames{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b != nullptr && b->payload.empty()) {
      empty_frames.fetch_add(1);
    }
  });
  ASSERT_TRUE(client.Connect().ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected.load() == 1; }, 3000));
  ASSERT_TRUE(PumpUntil(loop, [&] { return empty_frames.load() >= 2; }, 2000));

  client.Disconnect();
  for (auto& c : server.conns()) {
    c->Close();
  }
}

}  // namespace
}  // namespace netio

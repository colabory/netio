// T086 NetClient ↔ NetServer 端到端集成：LengthField 回显、多消息、服务端优雅关闭传播。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"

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

TEST(ClientServerIntegrationTest, NetClientEchoesThroughNetServer) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));
                    })
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.protocol = "length_field";
  opt.reconnect_min_backoff = milliseconds(30);
  opt.reconnect_max_backoff = milliseconds(60);
  NetClient client(opt);

  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  std::mutex mu;
  std::vector<std::string> replies;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr msg) {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu);
    replies.push_back(b->payload);
  });

  ASSERT_TRUE(client.Connect().ok());
  EventLoop pump;
  ASSERT_TRUE(PumpUntil(pump, [&] { return connected.load() == 1; }, 3000));

  ASSERT_TRUE(client.Send(ByteMessage("hello-server")).ok());
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        std::lock_guard<std::mutex> lock(mu);
        return replies.size() >= 1 && replies[0] == "hello-server";
      },
      3000));

  ASSERT_TRUE(client.Send(ByteMessage("second")).ok());
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        std::lock_guard<std::mutex> lock(mu);
        return replies.size() >= 2 && replies[1] == "second";
      },
      3000));

  // 服务端优雅关闭 → 客户端收到 disconnected 回调
  ASSERT_TRUE(server->GracefulShutdown().ok());
  ASSERT_TRUE(PumpUntil(pump, [&] { return disconnected.load() >= 1; }, 3000));

  client.Disconnect();
  EXPECT_FALSE(client.connected());
  EXPECT_NE(server->RenderMetrics().find("netio_connections_closed_total"), std::string::npos);
}

}  // namespace
}  // namespace netio

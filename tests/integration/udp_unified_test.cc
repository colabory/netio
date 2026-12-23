// T201 UDP 统一 Handler 集成测试：UdpServer + AppHandler（ctx.has_peer/protocol/Reply）。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/obs/metrics.h"
#include "netio/sdk/udp_server.h"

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

TEST(UdpUnifiedTest, EchoViaAppHandler) {
  EventLoop loop;
  MetricsRegistry registry;
  UdpServer server(&loop, "127.0.0.1:0", &registry);
  std::atomic<int> calls{0};
  std::string seen_protocol;
  const auto start = server.Start([&](RequestContext& ctx, MessagePtr msg) -> Error {
    calls.fetch_add(1);
    if (ctx.connection() != nullptr || !ctx.has_peer()) {
      return Error{ErrorCode::kInvalidState, 0, "unexpected context"};
    }
    seen_protocol.assign(ctx.protocol());
    // T2xx：统一层默认以 BufferMessage（Buffer/BufferPool 承载载荷）投递数据报
    auto* b = dynamic_cast<BufferMessage*>(msg.get());
    if (b == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "expected BufferMessage"};
    }
    const auto view = b->payload();
    return ctx.Reply(std::make_unique<ByteMessage>("echo:" + std::string(view)));
  });
  ASSERT_TRUE(start.ok());
  EXPECT_TRUE(server.is_running());
  EXPECT_EQ(server.Start(nullptr).error().code, ErrorCode::kInvalidState);

  const auto server_addr = ParseIpv4Endpoint(server.local_addr());
  ASSERT_TRUE(server_addr.ok());

  auto client = Socket::CreateUdp();
  ASSERT_TRUE(client.ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(any.ok());
  ASSERT_TRUE(client.value().Bind(any.value()).ok());

  ASSERT_TRUE(client.value().SendTo(server_addr.value(), "hi", 2).ok());
  std::string reply;
  char buf[64] = {};
  ASSERT_TRUE(PumpUntil(loop, [&] {
    const auto r = client.value().RecvFrom(buf, sizeof(buf));
    if (r.ok()) {
      reply.assign(buf, r.value());
      return true;
    }
    return false;
  }));
  EXPECT_EQ(reply, "echo:hi");
  EXPECT_EQ(calls.load(), 1);
  EXPECT_EQ(seen_protocol, "udp");
  EXPECT_EQ(server.datagrams_received(), 1u);

  // 服务端主动发送
  const auto client_addr = client.value().LocalAddr();
  ASSERT_TRUE(client_addr.ok());
  ASSERT_TRUE(server.SendTo(client_addr.value(), BufferView("push", 4)).ok());
  bool got_push = false;
  ASSERT_TRUE(PumpUntil(loop, [&] {
    const auto r = client.value().RecvFrom(buf, sizeof(buf));
    if (r.ok()) {
      got_push = (std::string(buf, r.value()) == "push");
      return true;
    }
    return false;
  }));
  EXPECT_TRUE(got_push);

  // UDP 指标已接线：收 1（客户端 "hi"）；发 2（echo 回包 + 主动 push）
  const std::string metrics_text = registry.ExportPrometheus();
  EXPECT_NE(metrics_text.find("netio_udp_datagrams_received_total 1"), std::string::npos);
  EXPECT_NE(metrics_text.find("netio_udp_datagrams_sent_total 2"), std::string::npos);
  EXPECT_NE(metrics_text.find("# TYPE netio_udp_datagrams_dropped_total counter"),
            std::string::npos);

  server.Stop();
  EXPECT_FALSE(server.is_running());
}

TEST(UdpUnifiedTest, InvalidBindAddressFails) {
  EventLoop loop;
  UdpServer server(&loop, "bad-address");
  const auto r = server.Start([](RequestContext&, MessagePtr) { return Error{}; });
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(server.is_running());
  EXPECT_EQ(server.SendTo(sockaddr_in{}, BufferView("x", 1)).error().code,
            ErrorCode::kInvalidState);
}

}  // namespace
}  // namespace netio

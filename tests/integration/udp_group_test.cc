// T208 多 loop UDP 服务端组测试：SO_REUSEPORT 分发 + 统一 Handler + 指标。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "netio/net/socket.h"
#include "netio/obs/metrics.h"
#include "netio/sdk/udp_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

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

TEST(UdpGroupTest, MultiLoopEchoWithReusePortAndMetrics) {
  MetricsRegistry registry;
  std::atomic<int> calls{0};
  std::mutex mu;
  std::set<std::thread::id> handler_threads;

  UdpServerGroup group("127.0.0.1:0", /*io_threads=*/2, &registry);
  ASSERT_TRUE(group
                  .Start([&](RequestContext& ctx, MessagePtr msg) -> Error {
                    calls.fetch_add(1);
                    {
                      std::lock_guard<std::mutex> lock(mu);
                      handler_threads.insert(std::this_thread::get_id());
                    }
                    auto* b = dynamic_cast<BufferMessage*>(msg.get());
                    if (b == nullptr || !ctx.has_peer()) {
                      return Error{ErrorCode::kInvalidState, 0, "bad context"};
                    }
                    // 混合测试：请求侧为 BufferMessage，响应侧用 BufferMessage 回发（经 Reply）
                    const auto view = b->payload();
                    std::string out = "echo:" + std::string(view);
                    Buffer buf;
                    if (!buf.Reserve(out.size()).ok()) {
                      return Error{ErrorCode::kResourceExhausted, 0, "reserve failed"};
                    }
                    std::memcpy(buf.WriteBegin(), out.data(), out.size());
                    buf.Commit(out.size());
                    return ctx.Reply(std::make_unique<BufferMessage>(std::move(buf)));
                  })
                  .ok());
  EXPECT_TRUE(group.is_running());
  EXPECT_EQ(group.loop_count(), 2u);
  EXPECT_EQ(group.Start(nullptr).error().code, ErrorCode::kInvalidState);
  const auto addr = ParseIpv4Endpoint(group.local_addr());
  ASSERT_TRUE(addr.ok());
  EXPECT_NE(ntohs(addr.value().sin_port), 0);

  // 4 个客户端套接字轮询发包，逐轮收齐回显
  constexpr int kClients = 4;
  constexpr int kRounds = 10;
  std::vector<Socket> clients;
  for (int i = 0; i < kClients; ++i) {
    auto s = Socket::CreateUdp();
    ASSERT_TRUE(s.ok());
    const auto any = ParseIpv4Endpoint("127.0.0.1:0");
    ASSERT_TRUE(any.ok());
    ASSERT_TRUE(s.value().Bind(any.value()).ok());
    clients.push_back(std::move(s.value()));
  }
  int replies = 0;
  for (int r = 0; r < kRounds; ++r) {
    for (int i = 0; i < kClients; ++i) {
      const std::string msg = "c" + std::to_string(i) + "-r" + std::to_string(r);
      ASSERT_TRUE(
          clients[static_cast<std::size_t>(i)].SendTo(addr.value(), msg.data(), msg.size()).ok());
    }
    int got = 0;
    ASSERT_TRUE(WaitUntil([&] {
      for (auto& c : clients) {
        char buf[128];
        const auto rr = c.RecvFrom(buf, sizeof(buf));
        if (rr.ok() && std::string(buf, rr.value()).rfind("echo:c", 0) == 0) {
          ++got;
        }
      }
      return got == kClients;
    }));
    replies += got;
  }
  EXPECT_EQ(replies, kClients * kRounds);
  EXPECT_EQ(calls.load(), kClients * kRounds);
  EXPECT_TRUE(WaitUntil(
      [&] { return group.datagrams_received() == static_cast<std::size_t>(kClients * kRounds); }));

  const std::string metrics_text = registry.ExportPrometheus();
  EXPECT_NE(metrics_text.find("netio_udp_datagrams_received_total 40"), std::string::npos);
  EXPECT_NE(metrics_text.find("netio_udp_datagrams_sent_total 40"), std::string::npos);

  group.Stop();
  EXPECT_FALSE(group.is_running());
}

TEST(UdpGroupTest, InvalidBindAddressFails) {
  UdpServerGroup group("not-an-addr", 2);
  const auto r = group.Start([](RequestContext&, MessagePtr) { return Error{}; });
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(group.is_running());
}

}  // namespace
}  // namespace netio

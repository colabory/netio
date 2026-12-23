// T201 UdpEndpoint 单元测试：绑定/收发/回调/错误语义。
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/net/udp_endpoint.h"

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

TEST(UdpEndpointTest, StartSendReceiveAndReply) {
  EventLoop loop;
  std::vector<std::string> received;
  std::vector<sockaddr_in> peers;
  UdpEndpoint endpoint(&loop, "127.0.0.1:0");
  ASSERT_TRUE(endpoint
                  .Start([&](const sockaddr_in& peer, BufferView data) {
                    peers.push_back(peer);
                    received.emplace_back(data.data(), data.size());
                  })
                  .ok());
  EXPECT_TRUE(endpoint.is_running());
  const auto addr = ParseIpv4Endpoint(endpoint.local_addr());
  ASSERT_TRUE(addr.ok());
  EXPECT_NE(ntohs(addr.value().sin_port), 0);

  auto client = Socket::CreateUdp();
  ASSERT_TRUE(client.ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(any.ok());
  ASSERT_TRUE(client.value().Bind(any.value()).ok());
  const auto sent = client.value().SendTo(addr.value(), "hello-udp", 9);
  ASSERT_TRUE(sent.ok());

  ASSERT_TRUE(PumpUntil(loop, [&] { return received.size() == 1u; }));
  EXPECT_EQ(received[0], "hello-udp");
  EXPECT_EQ(endpoint.datagrams_received(), 1u);
  ASSERT_EQ(peers.size(), 1u);

  // 端点发回对端
  const auto reply = endpoint.SendTo(peers[0], BufferView("pong", 4));
  ASSERT_TRUE(reply.ok());
  char buf[32] = {};
  bool got = false;
  ASSERT_TRUE(PumpUntil(loop, [&] {
    const auto r = client.value().RecvFrom(buf, sizeof(buf));
    if (r.ok()) {
      got = true;
      return true;
    }
    return false;
  }));
  EXPECT_TRUE(got);
  EXPECT_EQ(std::string(buf, 4), "pong");

  endpoint.Stop();
  EXPECT_FALSE(endpoint.is_running());
  EXPECT_EQ(endpoint.local_addr(), "127.0.0.1:0");
}

TEST(UdpEndpointTest, InvalidAddressAndDoubleStartAndNoCallback) {
  EventLoop loop;
  UdpEndpoint bad(&loop, "not-an-addr");
  const auto r = bad.Start([](const sockaddr_in&, BufferView) {});
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);

  UdpEndpoint endpoint(&loop, "127.0.0.1:0");
  ASSERT_TRUE(endpoint.Start(nullptr).ok());
  EXPECT_EQ(endpoint.Start(nullptr).error().code, ErrorCode::kInvalidState);

  // 无回调：数据报计入 dropped
  auto client = Socket::CreateUdp();
  ASSERT_TRUE(client.ok());
  const auto addr = ParseIpv4Endpoint(endpoint.local_addr());
  ASSERT_TRUE(addr.ok());
  ASSERT_TRUE(client.value().SendTo(addr.value(), "x", 1).ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return endpoint.datagrams_dropped() == 1u; }));

  endpoint.Stop();
  EXPECT_EQ(endpoint.SendTo(addr.value(), BufferView("x", 1)).error().code,
            ErrorCode::kInvalidState);
}

TEST(UdpEndpointTest, SendBatchDeliversAllDatagrams) {
  EventLoop loop;
  auto receiver = Socket::CreateUdp();
  ASSERT_TRUE(receiver.ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(any.ok());
  ASSERT_TRUE(receiver.value().Bind(any.value()).ok());
  const auto recv_addr = receiver.value().LocalAddr();
  ASSERT_TRUE(recv_addr.ok());

  UdpEndpoint endpoint(&loop, "127.0.0.1:0");
  ASSERT_TRUE(endpoint.Start(nullptr).ok());

  const sockaddr_in peers[3] = {recv_addr.value(), recv_addr.value(), recv_addr.value()};
  const BufferView data[3] = {BufferView("a", 1), BufferView("bb", 2), BufferView("ccc", 3)};
  const auto sent = endpoint.SendBatch(peers, data, 3);
  ASSERT_TRUE(sent.ok());
  EXPECT_EQ(sent.value(), 3u);
  EXPECT_EQ(endpoint.SendBatch(peers, data, 0).value(), 0u);
  EXPECT_EQ(endpoint.SendBatch(nullptr, data, 1).error().code, ErrorCode::kInvalidArgument);

  std::multiset<std::string> got;
  ASSERT_TRUE(PumpUntil(loop, [&] {
    char buf[64];
    sockaddr_in from{};
    for (;;) {
      const auto r = receiver.value().RecvFrom(buf, sizeof(buf), &from);
      if (!r.ok()) {
        break;
      }
      got.emplace(buf, r.value());
    }
    return got.size() >= 3u;
  }));
  EXPECT_EQ(got.count("a"), 1u);
  EXPECT_EQ(got.count("bb"), 1u);
  EXPECT_EQ(got.count("ccc"), 1u);
  endpoint.Stop();
}

TEST(UdpEndpointTest, BatchReceiveAndTruncationDetection) {
  EventLoop loop;
  std::vector<std::string> received;
  UdpEndpoint::Options opts;
  opts.batch_size = 4;
  opts.datagram_slot_size = 64;
  UdpEndpoint endpoint(&loop, "127.0.0.1:0", nullptr, opts);
  ASSERT_TRUE(endpoint
                  .Start([&](const sockaddr_in&, BufferView data) {
                    received.emplace_back(data.data(), data.size());
                  })
                  .ok());
  const auto addr = ParseIpv4Endpoint(endpoint.local_addr());
  ASSERT_TRUE(addr.ok());
  auto client = Socket::CreateUdp();
  ASSERT_TRUE(client.ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(any.ok());
  ASSERT_TRUE(client.value().Bind(any.value()).ok());

  // 批量到达（recvmmsg 一轮内读取多条）
  for (const char* m : {"a", "bb", "ccc"}) {
    ASSERT_TRUE(client.value().SendTo(addr.value(), m, std::strlen(m)).ok());
  }
  ASSERT_TRUE(PumpUntil(loop, [&] { return received.size() == 3u; }));
  const std::multiset<std::string> got(received.begin(), received.end());
  EXPECT_EQ(got.count("a"), 1u);
  EXPECT_EQ(got.count("bb"), 1u);
  EXPECT_EQ(got.count("ccc"), 1u);
  EXPECT_EQ(endpoint.datagrams_received(), 3u);

  // 超过槽位（64B）的数据报：MSG_TRUNC 截断检测 → 丢弃并计数，不触发回调
  const std::string big(100, 'x');
  ASSERT_TRUE(client.value().SendTo(addr.value(), big.data(), big.size()).ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return endpoint.datagrams_dropped() == 1u; }));
  EXPECT_EQ(endpoint.datagrams_received(), 3u);
  EXPECT_EQ(received.size(), 3u);
  endpoint.Stop();
}

}  // namespace
}  // namespace netio

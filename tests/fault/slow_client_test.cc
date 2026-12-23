// T039 慢客户端隔离故障测试（QAS-05）：慢客户端触发写队列背压，不影响正常客户端。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"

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
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 5000) {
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

TEST(SlowClientFaultTest, SlowClientDoesNotStarveNormalClients) {
  constexpr int kNormalClients = 4;
  constexpr std::size_t kHighWatermark = 64 * 1024;

  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<std::shared_ptr<Connection>> server_conns;

  ASSERT_TRUE(acceptor
                  .Start([&](Socket s, const std::string&) {
                    auto transport = std::make_unique<TcpTransport>(&loop, std::move(s));
                    Connection::Options opts;
                    opts.write_queue.high_watermark = kHighWatermark;
                    opts.write_queue.low_watermark = 16 * 1024;
                    opts.write_queue.policy = BackpressurePolicy::kReject;
                    auto conn = Connection::Create(&loop, std::move(transport), opts);
                    ASSERT_NE(conn, nullptr);
                    conn->SetReadCallback([](Connection* c, BufferView data) {
                      const auto r = c->Send(data);  // 回显；Reject 策略下被拒数据丢弃
                      (void)r;
                    });
                    server_conns.push_back(std::move(conn));
                  })
                  .ok());
  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());

  // 慢客户端先连接（成为 server_conns[0]）：持续发送但从不读回显
  auto slow = Socket::CreateTcp();
  ASSERT_TRUE(slow.ok());
  const auto slow_connect = slow.value().Connect(parsed.value());
  ASSERT_TRUE(slow_connect.ok() || slow_connect.error().code == ErrorCode::kWouldBlock);
  ASSERT_TRUE(PumpUntil(loop, [&] { return server_conns.size() == 1u; }, 1000));
  std::shared_ptr<Connection> slow_server_conn = server_conns[0];

  // 正常客户端连接
  std::vector<Socket> normal(kNormalClients);
  for (int i = 0; i < kNormalClients; ++i) {
    auto c = Socket::CreateTcp();
    ASSERT_TRUE(c.ok());
    const auto cr = c.value().Connect(parsed.value());
    ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    normal[static_cast<std::size_t>(i)] = std::move(c.value());
  }
  ASSERT_TRUE(PumpUntil(loop, [&] { return server_conns.size() == 1u + kNormalClients; }, 1000));

  // 慢客户端灌入数据直到服务端写队列进入背压
  std::vector<char> chunk(64 * 1024, 's');
  bool backpressured = false;
  for (int i = 0; i < 4000 && !backpressured; ++i) {
    const auto s = slow.value().Send(chunk.data(), chunk.size());  // 可能 WouldBlock：忽略
    (void)s;
    PumpOnce(loop, 1);
    if (slow_server_conn->WriteQueueBytes() > 0) {
      backpressured = true;
    }
  }
  EXPECT_TRUE(backpressured);
  EXPECT_LE(slow_server_conn->WriteQueueBytes(), kHighWatermark);  // Reject 策略：队列不超水位

  // 正常客户端仍可正常回显
  for (int i = 0; i < kNormalClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    const std::string msg = "normal-" + std::to_string(i) + "-ping";
    const auto s = normal[idx].Send(msg.data(), msg.size());
    ASSERT_TRUE(s.ok());
    std::string got;
    char buf[256];
    ASSERT_TRUE(PumpUntil(
        loop,
        [&] {
          const auto rr = normal[idx].Recv(buf, sizeof(buf));
          if (rr.ok() && rr.value() > 0) {
            got.append(buf, rr.value());
          }
          return got.size() >= msg.size();
        },
        2000));
    EXPECT_EQ(got, msg);
  }

  // 慢客户端队列仍然有界
  EXPECT_LE(slow_server_conn->WriteQueueBytes(), kHighWatermark);

  for (auto& c : server_conns) {
    c->Close();
  }
  acceptor.Stop();
}

}  // namespace
}  // namespace netio

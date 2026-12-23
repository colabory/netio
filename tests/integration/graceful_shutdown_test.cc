// T040 优雅关闭集成测试（QAS-06）：有在途排队写时，GracefulClose 排空后关闭，
// 客户端收到完整数据，on_close 恰好一次且原因为 kLocalClose。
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

TEST(GracefulShutdownIntegrationTest, DrainsQueuedWritesBeforeClosing) {
  constexpr int kClients = 4;
  constexpr std::size_t kPayloadPerClient = 3u * 1024u * 1024u;  // 3 MiB / 客户端

  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<std::shared_ptr<Connection>> server_conns;
  std::vector<int> close_counts;
  std::vector<CloseReason> close_reasons;

  ASSERT_TRUE(acceptor
                  .Start([&](Socket s, const std::string&) {
                    auto transport = std::make_unique<TcpTransport>(&loop, std::move(s));
                    Connection::Options opts;
                    opts.write_queue.high_watermark = 8u << 20;
                    opts.write_queue.low_watermark = 2u << 20;
                    auto conn = Connection::Create(&loop, std::move(transport), opts);
                    ASSERT_NE(conn, nullptr);
                    const std::size_t idx = server_conns.size();
                    close_counts.push_back(0);
                    close_reasons.push_back(CloseReason::kError);
                    conn->SetCloseCallback([&, idx](Connection*, CloseReason r) {
                      ++close_counts[idx];
                      close_reasons[idx] = r;
                    });
                    server_conns.push_back(std::move(conn));
                  })
                  .ok());
  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());

  // 客户端连接（暂不读取）
  std::vector<Socket> clients(kClients);
  for (int i = 0; i < kClients; ++i) {
    auto c = Socket::CreateTcp();
    ASSERT_TRUE(c.ok());
    const auto cr = c.value().Connect(parsed.value());
    ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    clients[static_cast<std::size_t>(i)] = std::move(c.value());
  }
  ASSERT_TRUE(PumpUntil(loop, [&] { return server_conns.size() == kClients; }, 2000));

  // 服务端向每个连接写入 payload（客户端未读 → 写队列可能积压）
  std::vector<std::string> payloads(kClients);
  for (int i = 0; i < kClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    payloads[idx] = std::string(kPayloadPerClient, static_cast<char>('a' + i));
    std::size_t sent = 0;
    while (sent < payloads[idx].size()) {
      const std::size_t remaining = payloads[idx].size() - sent;
      const std::size_t chunk = remaining < 64 * 1024 ? remaining : 64 * 1024;
      const auto r = server_conns[idx]->Send(BufferView(payloads[idx].data() + sent, chunk));
      ASSERT_TRUE(r.ok());
      ASSERT_NE(r.value().status, SendResult::Status::kRejected);
      sent += chunk;
    }
  }

  // 优雅关闭：排空写队列后关闭
  const auto start = std::chrono::steady_clock::now();
  for (auto& c : server_conns) {
    c->GracefulClose();
  }

  // 客户端开始读取全部数据，直到服务端关闭回调触发且数据收齐
  std::vector<std::string> received(kClients);
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        bool all_done = true;
        for (int i = 0; i < kClients; ++i) {
          const auto idx = static_cast<std::size_t>(i);
          char buf[64 * 1024];
          for (;;) {
            const auto rr = clients[idx].Recv(buf, sizeof(buf));
            if (!rr.ok() || rr.value() == 0) {
              break;
            }
            received[idx].append(buf, rr.value());
          }
          if (close_counts[idx] == 0 || received[idx].size() < payloads[idx].size()) {
            all_done = false;
          }
        }
        return all_done;
      },
      5000));
  const auto elapsed_ms =
      std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start).count();
  EXPECT_LT(elapsed_ms, 5000);

  for (int i = 0; i < kClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    EXPECT_EQ(close_counts[idx], 1);
    EXPECT_EQ(close_reasons[idx], CloseReason::kLocalClose);
    EXPECT_EQ(server_conns[idx]->state(), ConnectionState::kClosed);
    EXPECT_EQ(received[idx].size(), payloads[idx].size());
    EXPECT_EQ(received[idx], payloads[idx]);
  }

  acceptor.Stop();
}

}  // namespace
}  // namespace netio

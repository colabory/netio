// T038 Echo 集成测试：Acceptor + Connection + Connector 多连接端到端回显（单线程 RunOnce 驱动）。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connection.h"
#include "netio/net/connector.h"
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

TEST(EchoIntegrationTest, EchoAcrossManyConnections) {
  constexpr int kClients = 32;
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<std::shared_ptr<Connection>> server_conns;

  ASSERT_TRUE(acceptor
                  .Start([&](Socket s, const std::string&) {
                    auto transport = std::make_unique<TcpTransport>(&loop, std::move(s));
                    auto conn = Connection::Create(&loop, std::move(transport));
                    ASSERT_NE(conn, nullptr);
                    conn->SetReadCallback([](Connection* c, BufferView data) {
                      const auto r = c->Send(data);  // 回显
                      (void)r;
                    });
                    server_conns.push_back(std::move(conn));
                  })
                  .ok());

  // 客户端：用 Connector 建立 kClients 条连接
  std::vector<Socket> clients(kClients);
  std::vector<std::unique_ptr<Connector>> connectors;
  int connected = 0;
  int failed = 0;
  for (int i = 0; i < kClients; ++i) {
    connectors.push_back(std::make_unique<Connector>(&loop, acceptor.listen_addr()));
    connectors.back()->Start(
        [&, i](Result<Socket> r) {
          if (r.ok()) {
            clients[static_cast<std::size_t>(i)] = std::move(r.value());
            ++connected;
          } else {
            ++failed;
          }
        },
        milliseconds(2000));
  }
  ASSERT_TRUE(PumpUntil(loop, [&] { return connected + failed == kClients; }, 5000));
  ASSERT_EQ(failed, 0);
  ASSERT_EQ(connected, kClients);
  ASSERT_EQ(server_conns.size(), static_cast<std::size_t>(kClients));

  // 每个客户端发送各自不同长度的消息
  std::vector<std::string> expected(kClients);
  for (int i = 0; i < kClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    expected[idx] =
        "echo-" + std::to_string(i) + "-" + std::string(static_cast<std::size_t>(i) * 7 + 1, 'x');
    const auto s = clients[idx].Send(expected[idx].data(), expected[idx].size());
    ASSERT_TRUE(s.ok());
    ASSERT_EQ(s.value(), expected[idx].size());
  }

  // 泵循环：读回显并比对
  std::vector<std::string> received(kClients);
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        bool all = true;
        for (int i = 0; i < kClients; ++i) {
          const auto idx = static_cast<std::size_t>(i);
          if (received[idx].size() < expected[idx].size()) {
            char buf[1024];
            for (;;) {
              const auto rr = clients[idx].Recv(buf, sizeof(buf));
              if (!rr.ok() || rr.value() == 0) {
                break;
              }
              received[idx].append(buf, rr.value());
            }
          }
          if (received[idx].size() < expected[idx].size()) {
            all = false;
          }
        }
        return all;
      },
      5000));

  for (int i = 0; i < kClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    EXPECT_EQ(received[idx], expected[idx]);
  }

  for (auto& c : server_conns) {
    c->Close();
  }
  acceptor.Stop();
}

}  // namespace
}  // namespace netio

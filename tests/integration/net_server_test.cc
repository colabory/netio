// T080 NetServer 集成测试：Builder + 多 loop SO_REUSEPORT accept + Pipeline 回显 + 优雅关闭 +
// 指标。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/types.h>
#include <unistd.h>
#include <csignal>
#endif

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/length_field_codec.h"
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

std::unique_ptr<NetServer> MakeEchoServer(std::size_t io_threads,
                                          std::atomic<int>* close_count = nullptr) {
  NetServer::Builder b;
  b.Listen("127.0.0.1:0")
      .IoThreads(io_threads)
      .SignalHandlers(false)
      .Protocol("length_field")
      .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
        auto* byte_msg = dynamic_cast<ByteMessage*>(msg.get());
        if (byte_msg == nullptr) {
          return Error{};
        }
        return SendMessage(conn, std::make_unique<ByteMessage>(byte_msg->payload));
      });
  if (close_count != nullptr) {
    b.OnClose([close_count](Connection*, CloseReason) { close_count->fetch_add(1); });
  }
  return b.Build();
}

TEST(NetServerTest, StartWithUnknownProtocolFails) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("no_such_protocol")
                    .Build();
  const auto r = server->Start();
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(server->running());
}

TEST(NetServerTest, EchoOverLengthFieldAndGracefulShutdown) {
  std::atomic<int> close_count{0};
  auto server = MakeEchoServer(1, &close_count);
  ASSERT_TRUE(server->Start().ok());
  EXPECT_TRUE(server->running());
  EXPECT_NE(server->listen_addr(), "127.0.0.1:0");

  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());
  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

  EventLoop pump;
  LengthFieldCodec codec;
  auto enc = codec.NewEncoder();
  auto dec = codec.NewDecoder();
  std::string frame;
  ASSERT_TRUE(enc->Encode(ByteMessage("hello-sdk"), &frame).ok());
  const auto sent = client.value().Send(frame.data(), frame.size());
  ASSERT_TRUE(sent.ok());

  std::vector<std::string> echoed;
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        char buf[256];
        for (;;) {
          const auto rr = client.value().Recv(buf, sizeof(buf));
          if (!rr.ok() || rr.value() == 0) {
            break;
          }
          auto dr = dec->Feed(BufferView(buf, rr.value()));
          while (dr.status == Decoder::Status::kFrame) {
            echoed.push_back(dynamic_cast<ByteMessage*>(dr.message.get())->payload);
            dr = dec->Feed(BufferView{});
          }
        }
        return !echoed.empty();
      },
      3000));
  ASSERT_EQ(echoed.size(), 1u);
  EXPECT_EQ(echoed[0], "hello-sdk");
  EXPECT_EQ(server->connection_count(), 1u);

  // 指标已接线（连接 + 字节 + loop 延迟）
  ASSERT_NE(server->metrics(), nullptr);
  const std::string mid_text = server->metrics()->ExportPrometheus();
  EXPECT_NE(mid_text.find("netio_connections_opened_total 1"), std::string::npos);
  EXPECT_NE(mid_text.find("netio_connections_current 1"), std::string::npos);
  EXPECT_NE(mid_text.find("netio_loop_latency_seconds"), std::string::npos);
  // RenderMetrics 合并内置指标 + 插件导出器（T065）
  EXPECT_NE(server->RenderMetrics().find("netio_connections_opened_total"), std::string::npos);

  // 优雅关闭：连接优雅关闭，客户端收到 EOF
  ASSERT_TRUE(server->GracefulShutdown().ok());
  EXPECT_FALSE(server->running());
  EXPECT_EQ(server->connection_count(), 0u);
  EXPECT_EQ(close_count.load(), 1);

  char buf[16];
  bool eof = false;
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        const auto rr = client.value().Recv(buf, sizeof(buf));
        if (rr.ok() && rr.value() == 0) {
          eof = true;
          return true;
        }
        return false;
      },
      2000));
  EXPECT_TRUE(eof);

  const std::string text = server->metrics()->ExportPrometheus();
  EXPECT_NE(text.find("netio_connections_current 0"), std::string::npos);
  EXPECT_NE(text.find("netio_connections_closed_total{reason=\"local_close\"} 1"),
            std::string::npos);
  // 关闭耗时直方图（T060 最后一项接线）
  EXPECT_NE(server->RenderMetrics().find("netio_shutdown_duration_seconds_count 1"),
            std::string::npos);
}

TEST(NetServerTest, BuilderAppliesConfigKeys) {
  Config cfg;
  ASSERT_TRUE(cfg.LoadText("[server]\n"
                           "listen = \"127.0.0.1:0\"\n"
                           "io_threads = 1\n"
                           "protocol = length_field\n"
                           "install_signal_handlers = false\n"
                           "[connection]\n"
                           "write_high_watermark = 131072\n"
                           "write_low_watermark = 32768\n"
                           "backpressure_policy = reject\n"
                           "[obs]\n"
                           "metrics_enabled = true\n")
                  .ok());
  auto server = NetServer::Builder()
                    .ApplyConfig(cfg)
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));
                    })
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  EXPECT_NE(server->metrics(), nullptr);

  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());
  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

  EventLoop pump;
  LengthFieldCodec codec;
  auto enc = codec.NewEncoder();
  auto dec = codec.NewDecoder();
  std::string frame;
  ASSERT_TRUE(enc->Encode(ByteMessage("from-config"), &frame).ok());
  const auto sent = client.value().Send(frame.data(), frame.size());
  ASSERT_TRUE(sent.ok());

  std::string echoed;
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        char buf[256];
        for (;;) {
          const auto rr = client.value().Recv(buf, sizeof(buf));
          if (!rr.ok() || rr.value() == 0) {
            break;
          }
          auto dr = dec->Feed(BufferView(buf, rr.value()));
          while (dr.status == Decoder::Status::kFrame) {
            echoed = dynamic_cast<ByteMessage*>(dr.message.get())->payload;
            dr = dec->Feed(BufferView{});
          }
        }
        return !echoed.empty();
      },
      3000));
  EXPECT_EQ(echoed, "from-config");
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(NetServerTest, DestructorWithoutShutdownClosesActiveConnectionsSafely) {
  // 回归：未调用 GracefulShutdown 直接析构 NetServer 时，必须先于 EventLoop 销毁清理连接/acceptor
  std::unique_ptr<NetServer> server;
  {
    server = MakeEchoServer(1);
    ASSERT_TRUE(server->Start().ok());
    const auto parsed = ParseIpv4Endpoint(server->listen_addr());
    ASSERT_TRUE(parsed.ok());
    auto client = Socket::CreateTcp();
    ASSERT_TRUE(client.ok());
    const auto cr = client.value().Connect(parsed.value());
    ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

    EventLoop pump;
    ASSERT_TRUE(PumpUntil(pump, [&] { return server->connection_count() == 1u; }, 2000));

    server.reset();  // 直接析构（未 Shutdown）：不应崩溃
    // 服务端关闭后客户端最终读到 EOF
    ASSERT_TRUE(PumpUntil(
        pump,
        [&] {
          char buf[8];
          const auto rr = client.value().Recv(buf, sizeof(buf));
          return rr.ok() && rr.value() == 0;
        },
        2000));
  }
}

TEST(NetServerTest, MaxConnectionsLimitClosesExcessClients) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .MaxConnections(2)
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
  EventLoop pump;
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());

  std::vector<Socket> clients(3);
  for (int i = 0; i < 3; ++i) {
    auto c = Socket::CreateTcp();
    ASSERT_TRUE(c.ok());
    const auto cr = c.value().Connect(parsed.value());
    ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    clients[static_cast<std::size_t>(i)] = std::move(c.value());
    PumpOnce(pump, 5);  // 让服务端按顺序处理 accept
  }

  ASSERT_TRUE(PumpUntil(pump, [&] { return server->connection_count() == 2u; }, 2000));

  // 第 3 条连接应被服务端关闭（客户端读到 EOF）
  bool third_closed = false;
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        char buf[16];
        const auto rr = clients[2].Recv(buf, sizeof(buf));
        if (rr.ok() && rr.value() == 0) {
          third_closed = true;
        }
        return third_closed;
      },
      2000));
  EXPECT_EQ(server->connection_count(), 2u);
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(NetServerTest, MultiIoThreadsAcceptMultipleClients) {
  constexpr int kClients = 4;
  auto server = MakeEchoServer(2);
  const auto start = server->Start();
  ASSERT_TRUE(start.ok()) << ToString(start.error().code);

  EventLoop pump;
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());
  LengthFieldCodec codec;

  std::vector<Socket> clients(kClients);
  std::vector<std::unique_ptr<Decoder>> decoders(kClients);
  for (int i = 0; i < kClients; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    auto c = Socket::CreateTcp();
    ASSERT_TRUE(c.ok());
    const auto cr = c.value().Connect(parsed.value());
    ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    clients[idx] = std::move(c.value());
    decoders[idx] = codec.NewDecoder();

    auto enc = codec.NewEncoder();
    const std::string msg = "client-" + std::to_string(i);
    std::string frame;
    ASSERT_TRUE(enc->Encode(ByteMessage(msg), &frame).ok());
    // 连接可能尚未就绪：重试发送直到写出（非阻塞）
    const std::string payload = frame;
    ASSERT_TRUE(PumpUntil(
        pump,
        [&] {
          const auto s = clients[idx].Send(payload.data(), payload.size());
          return s.ok() && s.value() == payload.size();
        },
        2000));
  }

  std::vector<std::string> received(kClients);
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        bool all = true;
        for (int i = 0; i < kClients; ++i) {
          const auto idx = static_cast<std::size_t>(i);
          char buf[256];
          for (;;) {
            const auto rr = clients[idx].Recv(buf, sizeof(buf));
            if (!rr.ok() || rr.value() == 0) {
              break;
            }
            auto dr = decoders[idx]->Feed(BufferView(buf, rr.value()));
            while (dr.status == Decoder::Status::kFrame) {
              received[idx] = dynamic_cast<ByteMessage*>(dr.message.get())->payload;
              dr = decoders[idx]->Feed(BufferView{});
            }
          }
          if (received[idx].empty()) {
            all = false;
          }
        }
        return all;
      },
      3000));

  for (int i = 0; i < kClients; ++i) {
    EXPECT_EQ(received[static_cast<std::size_t>(i)], "client-" + std::to_string(i));
  }
  EXPECT_EQ(server->connection_count(), static_cast<std::size_t>(kClients));
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

#ifndef _WIN32
TEST(NetServerTest, SignalTriggeredShutdownWakesWaitAndDestroysSafely) {
  // 回归：SIGTERM 由信号线程触发 Shutdown 时，Wait() 只能在 Shutdown 完全结束（含关闭耗时指标）
  // 之后返回；随后立即析构 NetServer 不得出现 UAF（ASAN/TSAN 验证）。
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(2)
                    .Protocol("length_field")
                    .On([](RequestContext&, MessagePtr) -> Error { return Error{}; })
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  std::thread waiter([&] { server->Wait(); });
  std::this_thread::sleep_for(milliseconds(50));
  ASSERT_EQ(::kill(::getpid(), SIGTERM), 0);  // 进程级信号（各线程均阻塞）→ 信号线程 sigwait 接收
  waiter.join();
  EXPECT_FALSE(server->running());
  server.reset();  // Shutdown 已完整结束：析构安全
}
#endif

}  // namespace
}  // namespace netio

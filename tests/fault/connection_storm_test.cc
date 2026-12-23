// T101 故障注入（轻量）：快速连接-关闭风暴后服务仍健康；突发流量下回显正常。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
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

std::unique_ptr<NetServer> MakeEcho(std::size_t io_threads) {
  return NetServer::Builder()
      .Listen("127.0.0.1:0")
      .IoThreads(io_threads)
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
}

TEST(ConnectionStormFaultTest, ConnectCloseStormThenNormalClientWorks) {
  auto server = MakeEcho(2);
  ASSERT_TRUE(server->Start().ok());
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());

  EventLoop pump;
  constexpr int kStorm = 300;
  for (int i = 0; i < kStorm; ++i) {
    auto s = Socket::CreateTcp();
    ASSERT_TRUE(s.ok());
    const auto cr = s.value().Connect(parsed.value());
    if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
      // 极端情况下（本地端口耗尽等）跳过该次，不视为失败
      continue;
    }
    if (i % 2 == 0) {
      s.value().Close();  // 建连即关（RST/半开）
    } else {
      const auto sent = s.value().Send("x", 1);
      (void)sent;
      s.value().Close();
    }
    if (i % 50 == 49) {
      PumpOnce(pump, 1);
    }
  }

  // 风暴后：已有连接最终都应关闭清零
  ASSERT_TRUE(PumpUntil(pump, [&] { return server->connection_count() == 0u; }, 3000));

  // 新客户端仍可正常完成一次协议回显
  LengthFieldCodec codec;
  auto encoder = codec.NewEncoder();
  auto decoder = codec.NewDecoder();
  std::string frame;
  ASSERT_TRUE(encoder->Encode(ByteMessage("after-storm"), &frame).ok());

  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        const auto cr = client.value().Connect(parsed.value());
        return cr.ok() || cr.error().code == ErrorCode::kWouldBlock;
      },
      2000));
  ASSERT_TRUE(PumpUntil(
      pump,
      [&] {
        const auto s = client.value().Send(frame.data(), frame.size());
        return s.ok() && s.value() == frame.size();
      },
      2000));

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
          auto dr = decoder->Feed(BufferView(buf, rr.value()));
          while (dr.status == Decoder::Status::kFrame) {
            echoed = dynamic_cast<ByteMessage*>(dr.message.get())->payload;
            dr = decoder->Feed(BufferView{});
          }
        }
        return !echoed.empty();
      },
      3000));
  EXPECT_EQ(echoed, "after-storm");

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

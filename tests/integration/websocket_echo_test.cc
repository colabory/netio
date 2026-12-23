// T204 WebSocket 集成测试：NetServer + WebSocketServerCodec + 统一 On(MakeWebSocketHandler)。
// 原始客户端完成握手 → 文本回显 → ping/pong → close 帧后连接关闭。
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/protocol/websocket_codec.h"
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

std::string MakeMaskedFrame(std::uint8_t opcode, std::string_view payload) {
  constexpr std::uint8_t kMask[4] = {0x12, 0x34, 0x56, 0x78};
  std::string out;
  out.push_back(static_cast<char>(0x80u | opcode));
  out.push_back(static_cast<char>(0x80u | payload.size()));
  out.append(reinterpret_cast<const char*>(kMask), 4);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ kMask[i % 4]));
  }
  return out;
}

// 从 rx 中切出一个服务端（未掩码）帧；不足返回 false。
bool TryTakeServerFrame(std::string* rx, std::uint8_t* opcode, std::string* payload) {
  if (rx->size() < 2) {
    return false;
  }
  const auto b0 = static_cast<std::uint8_t>((*rx)[0]);
  const auto b1 = static_cast<std::uint8_t>((*rx)[1]);
  if ((b1 & 0x80u) != 0) {
    return false;  // 服务端帧不应掩码
  }
  std::size_t header = 2;
  std::size_t len = b1 & 0x7Fu;
  if (len == 126) {
    if (rx->size() < 4) {
      return false;
    }
    len = (static_cast<std::size_t>(static_cast<std::uint8_t>((*rx)[2])) << 8) |
          static_cast<std::size_t>(static_cast<std::uint8_t>((*rx)[3]));
    header = 4;
  } else if (len == 127) {
    if (rx->size() < 10) {
      return false;
    }
    len = 0;
    for (int i = 0; i < 8; ++i) {
      len = (len << 8) | static_cast<std::size_t>(
                             static_cast<std::uint8_t>((*rx)[static_cast<std::size_t>(2 + i)]));
    }
    header = 10;
  }
  if (rx->size() < header + len) {
    return false;
  }
  *opcode = static_cast<std::uint8_t>(b0 & 0x0Fu);
  payload->assign(rx->data() + header, len);
  rx->erase(0, header + len);
  return true;
}

TEST(WebSocketEchoTest, HandshakeTextEchoPingPongAndClose) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .SetCodecFactory([] { return std::make_unique<WebSocketServerCodec>(); })
                    .On(MakeWebSocketHandler([](RequestContext& ctx, const WsMessage& ws) {
                      return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
                    }))
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());

  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

  EventLoop pump;
  std::string rx;
  bool eof = false;
  auto pump_io = [&] {
    char buf[4096];
    for (;;) {
      const auto r = client.value().Recv(buf, sizeof(buf));
      if (!r.ok() || r.value() == 0) {
        if (r.ok() && r.value() == 0) {
          eof = true;
        }
        break;
      }
      rx.append(buf, r.value());
    }
  };
  auto send_all = [&](const std::string& data) {
    return PumpUntil(pump, [&] {
      const auto s = client.value().Send(data.data(), data.size());
      pump_io();
      return s.ok() && s.value() == data.size();
    });
  };

  // 1) 握手 → 101 + Accept
  const std::string upgrade =
      "GET /ws HTTP/1.1\r\n"
      "Host: x\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n";
  ASSERT_TRUE(send_all(upgrade));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return rx.find("\r\n\r\n") != std::string::npos;
  }));
  const std::size_t sep = rx.find("\r\n\r\n");
  const std::string head = rx.substr(0, sep);
  rx.erase(0, sep + 4);
  EXPECT_EQ(head.rfind("HTTP/1.1 101 Switching Protocols", 0), 0u);
  EXPECT_NE(head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), std::string::npos);

  // 2) 文本帧回显
  ASSERT_TRUE(send_all(MakeMaskedFrame(0x1, "ping!")));
  std::uint8_t opcode = 0;
  std::string payload;
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeServerFrame(&rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0x1u);
  EXPECT_EQ(payload, "ping!");

  // 3) ping → 自动 pong
  ASSERT_TRUE(send_all(MakeMaskedFrame(0x9, "hb")));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeServerFrame(&rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0xAu);
  EXPECT_EQ(payload, "hb");

  // 4) close → 回 close 帧并关闭连接
  ASSERT_TRUE(send_all(MakeMaskedFrame(0x8, "")));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeServerFrame(&rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0x8u);
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return eof;
  }));

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

std::unique_ptr<NetServer> MakeWsEchoServer() {
  return NetServer::Builder()
      .Listen("127.0.0.1:0")
      .IoThreads(1)
      .SignalHandlers(false)
      .SetCodecFactory([] { return std::make_unique<WebSocketServerCodec>(); })
      .On(MakeWebSocketHandler([](RequestContext& ctx, const WsMessage& ws) {
        return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
      }))
      .Build();
}

// 原始 WS 测试客户端（Pump 驱动）。
struct RawWsClient {
  Socket sock;
  EventLoop pump;
  std::string rx;
  bool eof = false;

  bool Connect(const std::string& addr) {
    const auto parsed = ParseIpv4Endpoint(addr);
    EXPECT_TRUE(parsed.ok());
    if (!parsed.ok()) {
      return false;
    }
    auto s = Socket::CreateTcp();
    EXPECT_TRUE(s.ok());
    if (!s.ok()) {
      return false;
    }
    const auto cr = s.value().Connect(parsed.value());
    EXPECT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    sock = std::move(s.value());
    return true;
  }
  void PumpIo() {
    char buf[4096];
    for (;;) {
      const auto r = sock.Recv(buf, sizeof(buf));
      if (!r.ok() || r.value() == 0) {
        if (r.ok() && r.value() == 0) {
          eof = true;
        }
        break;
      }
      rx.append(buf, r.value());
    }
  }
  bool SendAll(const std::string& data) {
    return PumpUntil(pump, [&] {
      const auto s = sock.Send(data.data(), data.size());
      PumpIo();
      return s.ok() && s.value() == data.size();
    });
  }
  // 发送标准 Upgrade 请求并校验 101 + Accept；成功后 rx 中剩余字节保留。
  bool Upgrade() {
    const std::string upgrade =
        "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!SendAll(upgrade)) {
      return false;
    }
    if (!PumpUntil(pump, [&] {
          PumpIo();
          return rx.find("\r\n\r\n") != std::string::npos;
        })) {
      return false;
    }
    const std::size_t sep = rx.find("\r\n\r\n");
    const std::string head = rx.substr(0, sep);
    rx.erase(0, sep + 4);
    return head.rfind("HTTP/1.1 101 Switching Protocols", 0) == 0 &&
           head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos;
  }
};

TEST(WebSocketEchoTest, UnsupportedVersionGets426) {
  auto server = MakeWsEchoServer();
  ASSERT_TRUE(server->Start().ok());
  RawWsClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  ASSERT_TRUE(client.SendAll(
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Version: 8\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.rx.find("\r\n\r\n") != std::string::npos && client.eof;
  }));
  EXPECT_EQ(client.rx.rfind("HTTP/1.1 426 Upgrade Required", 0), 0u);
  EXPECT_NE(client.rx.find("Sec-WebSocket-Version: 13\r\n"), std::string::npos);
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(WebSocketEchoTest, InvalidUtf8TextGetsClose1007ThenDisconnect) {
  auto server = MakeWsEchoServer();
  ASSERT_TRUE(server->Start().ok());
  RawWsClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  ASSERT_TRUE(client.Upgrade());

  ASSERT_TRUE(client.SendAll(MakeMaskedFrame(0x1, std::string("\xFF\xFE", 2))));
  std::uint8_t opcode = 0;
  std::string payload;
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeServerFrame(&client.rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0x8u);
  EXPECT_EQ(payload, std::string("\x03\xEF", 2));  // 1007 invalid payload data
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.eof;
  }));
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(WebSocketEchoTest, GracefulShutdownSendsCloseFrame1001) {
  auto server = MakeWsEchoServer();
  ASSERT_TRUE(server->Start().ok());
  RawWsClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  ASSERT_TRUE(client.Upgrade());

  ASSERT_TRUE(client.SendAll(MakeMaskedFrame(0x1, "hi")));
  std::uint8_t opcode = 0;
  std::string payload;
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeServerFrame(&client.rx, &opcode, &payload);
  }));
  EXPECT_EQ(payload, "hi");

  // T223：服务端关闭时发送 Close 1001 并等待对端 Close（完整双向关闭握手）。
  // Shutdown 在后台线程执行，主线程在此期间读 1001、回复 Close 并半关闭写方向（EOF）。
  std::thread shutdown_thread([&] { EXPECT_TRUE(server->GracefulShutdown().ok()); });
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeServerFrame(&client.rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0x8u);
  EXPECT_EQ(payload, std::string("\x03\xE9", 2));  // 1001 going away

  // 回复对端 Close 并关闭 TCP 写方向 → 服务端快速完成关闭
  ASSERT_TRUE(client.SendAll(MakeMaskedFrame(0x8, std::string("\x03\xE9", 2))));
  const auto sw = client.sock.ShutdownWrite();
  EXPECT_TRUE(sw.ok());
  shutdown_thread.join();
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.eof;
  }));
}

TEST(WebSocketEchoTest, GracefulShutdownClosesAfterHandshakeTimeoutWhenPeerSilent) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .CloseHandshakeTimeout(milliseconds(80))
                    .SetCodecFactory([] { return std::make_unique<WebSocketServerCodec>(); })
                    .On(MakeWebSocketHandler([](RequestContext& ctx, const WsMessage& ws) {
                      return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
                    }))
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  RawWsClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  ASSERT_TRUE(client.Upgrade());
  ASSERT_TRUE(client.SendAll(MakeMaskedFrame(0x1, "hi")));
  std::uint8_t opcode = 0;
  std::string payload;
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeServerFrame(&client.rx, &opcode, &payload);
  }));

  // 对端收到 1001 后不回复 Close 也不关闭 → 服务端超时（80ms）强制关闭
  std::thread shutdown_thread([&] { EXPECT_TRUE(server->GracefulShutdown().ok()); });
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeServerFrame(&client.rx, &opcode, &payload);
  }));
  EXPECT_EQ(opcode, 0x8u);
  shutdown_thread.join();
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.eof;
  }));
}

}  // namespace
}  // namespace netio

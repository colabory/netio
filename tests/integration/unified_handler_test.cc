// T201 统一 Handler 跨协议集成测试：同一个 AppHandler 函数在
// TCP(length_field) / RPC(自定义 codec 名) / HTTP / WebSocket / UDP 五条路径上被调用，
// 并按 ctx.protocol() 统一应答。（TLS 路径见 TESTS 中的 net_server_tls_test.cc。）
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/protocol/http_codec.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/websocket_codec.h"
#include "netio/sdk/net_server.h"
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

// 自定义协议名（复用 LengthField 线格式），用于验证 ctx.protocol() 来源为连接 codec 名。
class NamedLengthFieldCodec final : public Codec {
 public:
  explicit NamedLengthFieldCodec(std::string codec_name) : name_(std::move(codec_name)) {}

  std::string_view name() const noexcept override { return name_; }
  std::unique_ptr<Decoder> NewDecoder() const override { return inner_.NewDecoder(); }
  std::unique_ptr<Encoder> NewEncoder() const override { return inner_.NewEncoder(); }

 private:
  std::string name_;
  LengthFieldCodec inner_;
};

// 唯一的应用处理器：按 ctx.protocol() 前缀统一应答所有协议。
AppHandler MakeUnifiedHandler() {
  return [](RequestContext& ctx, MessagePtr msg) -> Error {
    const std::string proto(ctx.protocol());
    if (auto* req = dynamic_cast<HttpRequestMessage*>(msg.get())) {
      return ctx.Reply(std::make_unique<HttpResponseMessage>(
          HttpResponse::Ok(proto + ":" + req->request.target)));
    }
    if (auto* ws = dynamic_cast<WsMessage*>(msg.get())) {
      return ctx.Reply(std::make_unique<WsMessage>(ws->opcode, proto + ":" + ws->payload));
    }
    if (auto* b = dynamic_cast<ByteMessage*>(msg.get())) {
      return ctx.Reply(std::make_unique<ByteMessage>(proto + ":" + b->payload));
    }
    if (auto* bm = dynamic_cast<BufferMessage*>(msg.get())) {
      const auto view = bm->payload();
      return ctx.Reply(std::make_unique<ByteMessage>(proto + ":" + std::string(view)));
    }
    return Error{ErrorCode::kInvalidArgument, 0, "unified handler: unknown message"};
  };
}

std::string ConnectAddr(const std::string& addr, Socket* out) {
  const auto parsed = ParseIpv4Endpoint(addr);
  EXPECT_TRUE(parsed.ok());
  if (!parsed.ok()) {
    return "";
  }
  auto sock = Socket::CreateTcp();
  EXPECT_TRUE(sock.ok());
  if (!sock.ok()) {
    return "";
  }
  const auto cr = sock.value().Connect(parsed.value());
  EXPECT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
  *out = std::move(sock.value());
  return addr;
}

std::string LengthFieldRoundTrip(const std::string& addr, const std::string& payload) {
  Socket sock;
  if (ConnectAddr(addr, &sock).empty()) {
    return "";
  }
  EventLoop pump;
  LengthFieldCodec codec;
  auto enc = codec.NewEncoder();
  auto dec = codec.NewDecoder();
  std::string frame;
  EXPECT_TRUE(enc->Encode(ByteMessage(payload), &frame).ok());
  EXPECT_TRUE(PumpUntil(pump, [&] {
    const auto s = sock.Send(frame.data(), frame.size());
    return s.ok() && s.value() == frame.size();
  }));
  std::string reply;
  bool done = false;
  EXPECT_TRUE(PumpUntil(pump, [&] {
    char buf[512];
    for (;;) {
      const auto r = sock.Recv(buf, sizeof(buf));
      if (!r.ok() || r.value() == 0) {
        break;
      }
      auto dr = dec->Feed(BufferView(buf, r.value()));
      while (dr.status == Decoder::Status::kFrame) {
        auto* b = dynamic_cast<ByteMessage*>(dr.message.get());
        if (b != nullptr) {
          reply = b->payload;
          done = true;
        }
        dr = dec->Feed(BufferView{});
      }
    }
    return done;
  }));
  return reply;
}

std::string HttpRoundTrip(const std::string& addr, const std::string& target) {
  Socket sock;
  if (ConnectAddr(addr, &sock).empty()) {
    return "";
  }
  EventLoop pump;
  std::string rx;
  bool eof = false;
  auto pump_io = [&] {
    char buf[2048];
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
  };
  const std::string req = "GET " + target + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
  EXPECT_TRUE(PumpUntil(pump, [&] {
    const auto s = sock.Send(req.data(), req.size());
    pump_io();
    return s.ok() && s.value() == req.size();
  }));
  EXPECT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return eof;
  }));
  const std::size_t sep = rx.find("\r\n\r\n");
  if (sep == std::string::npos) {
    return "";
  }
  return rx.substr(sep + 4);
}

std::string MakeMaskedClientFrame(std::uint8_t opcode, std::string_view payload) {
  constexpr std::uint8_t kMask[4] = {0x22, 0x44, 0x66, 0x88};
  std::string out;
  out.push_back(static_cast<char>(0x80u | opcode));
  out.push_back(static_cast<char>(0x80u | payload.size()));
  out.append(reinterpret_cast<const char*>(kMask), 4);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ kMask[i % 4]));
  }
  return out;
}

std::string WsRoundTrip(const std::string& addr, const std::string& payload) {
  Socket sock;
  if (ConnectAddr(addr, &sock).empty()) {
    return "";
  }
  EventLoop pump;
  std::string rx;
  auto pump_io = [&] {
    char buf[2048];
    for (;;) {
      const auto r = sock.Recv(buf, sizeof(buf));
      if (!r.ok() || r.value() == 0) {
        break;
      }
      rx.append(buf, r.value());
    }
  };
  auto send_all = [&](const std::string& data) {
    return PumpUntil(pump, [&] {
      const auto s = sock.Send(data.data(), data.size());
      pump_io();
      return s.ok() && s.value() == data.size();
    });
  };
  const std::string upgrade =
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  EXPECT_TRUE(send_all(upgrade));
  EXPECT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return rx.find("\r\n\r\n") != std::string::npos;
  }));
  const std::size_t sep = rx.find("\r\n\r\n");
  rx.erase(0, sep + 4);

  EXPECT_TRUE(send_all(MakeMaskedClientFrame(0x1, payload)));
  std::string frame_payload;
  bool done = false;
  EXPECT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    if (rx.size() < 2) {
      return false;
    }
    const auto b1 = static_cast<std::uint8_t>(rx[1]);
    const std::size_t len = b1 & 0x7Fu;
    if (rx.size() < 2 + len) {
      return false;
    }
    frame_payload = rx.substr(2, len);
    done = true;
    return true;
  }));
  return frame_payload;
}

std::string UdpRoundTrip(EventLoop& loop, const std::string& addr, const std::string& payload) {
  const auto parsed = ParseIpv4Endpoint(addr);
  EXPECT_TRUE(parsed.ok());
  auto client = Socket::CreateUdp();
  EXPECT_TRUE(client.ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  EXPECT_TRUE(any.ok());
  EXPECT_TRUE(client.value().Bind(any.value()).ok());
  EXPECT_TRUE(client.value().SendTo(parsed.value(), payload.data(), payload.size()).ok());
  std::string reply;
  bool done = false;
  EXPECT_TRUE(PumpUntil(loop, [&] {
    char buf[256];
    const auto r = client.value().RecvFrom(buf, sizeof(buf));
    if (r.ok()) {
      reply.assign(buf, r.value());
      done = true;
      return true;
    }
    return false;
  }));
  return reply;
}

TEST(UnifiedHandlerTest, OneHandlerServesTcpRpcHttpWebSocketAndUdp) {
  const AppHandler handler = MakeUnifiedHandler();

  auto tcp = NetServer::Builder()
                 .Listen("127.0.0.1:0")
                 .IoThreads(1)
                 .SignalHandlers(false)
                 .Protocol("length_field")
                 .On(handler)
                 .Build();
  ASSERT_TRUE(tcp->Start().ok());
  EXPECT_EQ(LengthFieldRoundTrip(tcp->listen_addr(), "hi"), "length_field:hi");

  auto rpc_server =
      NetServer::Builder()
          .Listen("127.0.0.1:0")
          .IoThreads(1)
          .SignalHandlers(false)
          .SetCodecFactory([] { return std::make_unique<NamedLengthFieldCodec>("rpc"); })
          .On(handler)
          .Build();
  ASSERT_TRUE(rpc_server->Start().ok());
  EXPECT_EQ(LengthFieldRoundTrip(rpc_server->listen_addr(), "hi"), "rpc:hi");

  auto http = NetServer::Builder()
                  .Listen("127.0.0.1:0")
                  .IoThreads(1)
                  .SignalHandlers(false)
                  .SetCodecFactory([] { return std::make_unique<HttpServerCodec>(); })
                  .On(handler)
                  .Build();
  ASSERT_TRUE(http->Start().ok());
  EXPECT_EQ(HttpRoundTrip(http->listen_addr(), "/unified"), "http:/unified");

  auto ws = NetServer::Builder()
                .Listen("127.0.0.1:0")
                .IoThreads(1)
                .SignalHandlers(false)
                .SetCodecFactory([] { return std::make_unique<WebSocketServerCodec>(); })
                .On(handler)
                .Build();
  ASSERT_TRUE(ws->Start().ok());
  EXPECT_EQ(WsRoundTrip(ws->listen_addr(), "hi"), "websocket:hi");

  EventLoop loop;
  UdpServer udp(&loop, "127.0.0.1:0");
  ASSERT_TRUE(udp.Start(handler).ok());
  EXPECT_EQ(UdpRoundTrip(loop, udp.local_addr(), "hi"), "udp:hi");

  ASSERT_TRUE(tcp->GracefulShutdown().ok());
  ASSERT_TRUE(rpc_server->GracefulShutdown().ok());
  ASSERT_TRUE(http->GracefulShutdown().ok());
  ASSERT_TRUE(ws->GracefulShutdown().ok());
  udp.Stop();
}

}  // namespace
}  // namespace netio

// T203 HTTP/1.1 服务端集成测试：NetServer + HttpServerCodec + 统一 On(MakeHttpHandler)。
// keep-alive 同连接多请求、POST 回显、Connection: close 后连接关闭。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/protocol/http_codec.h"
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

struct RawResponse {
  std::string head;
  std::string body;
};

std::size_t ContentLengthOf(const std::string& head) {
  const std::string key = "Content-Length: ";
  const std::size_t pos = head.find(key);
  if (pos == std::string::npos) {
    return 0;
  }
  return static_cast<std::size_t>(std::stoul(head.substr(pos + key.size())));
}

// 从 rx 头部切出一个完整响应（按 Content-Length）；不足返回 false。
bool TryTakeResponse(std::string* rx, RawResponse* out) {
  const std::size_t sep = rx->find("\r\n\r\n");
  if (sep == std::string::npos) {
    return false;
  }
  const std::size_t body_len = ContentLengthOf(rx->substr(0, sep));
  if (rx->size() < sep + 4 + body_len) {
    return false;
  }
  out->head = rx->substr(0, sep);
  out->body = rx->substr(sep + 4, body_len);
  rx->erase(0, sep + 4 + body_len);
  return true;
}

TEST(HttpServerTest, KeepAlivePostEchoAndConnectionClose) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .SetCodecFactory([] { return std::make_unique<HttpServerCodec>(); })
                    .On(MakeHttpHandler([](const HttpRequest& req) -> Result<HttpResponse> {
                      if (req.method == "GET" && req.target == "/hello") {
                        return HttpResponse::Ok("world");
                      }
                      if (req.method == "POST" && req.target == "/echo") {
                        return HttpResponse::Ok(req.body);
                      }
                      return HttpResponse::Status(404, "nope");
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

  // 1) GET /hello → 200 world（keep-alive 保持）
  ASSERT_TRUE(send_all("GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"));
  RawResponse resp;
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeResponse(&rx, &resp);
  }));
  EXPECT_EQ(resp.head.rfind("HTTP/1.1 200 OK", 0), 0u);
  EXPECT_NE(resp.head.find("Connection: keep-alive"), std::string::npos);
  EXPECT_EQ(resp.body, "world");
  EXPECT_FALSE(eof);

  // 2) 同连接 POST /echo → 回显 body
  ASSERT_TRUE(send_all("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello"));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeResponse(&rx, &resp);
  }));
  EXPECT_EQ(resp.head.rfind("HTTP/1.1 200 OK", 0), 0u);
  EXPECT_EQ(resp.body, "hello");

  // 3) 未知路径 → 404
  ASSERT_TRUE(send_all("GET /missing HTTP/1.1\r\nHost: x\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeResponse(&rx, &resp);
  }));
  EXPECT_EQ(resp.head.rfind("HTTP/1.1 404 Not Found", 0), 0u);
  EXPECT_EQ(resp.body, "nope");

  // 4) Connection: close → 响应带 close 头，随后连接关闭（EOF）
  ASSERT_TRUE(send_all("GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return TryTakeResponse(&rx, &resp);
  }));
  EXPECT_NE(resp.head.find("Connection: close"), std::string::npos);
  EXPECT_EQ(resp.body, "world");
  ASSERT_TRUE(PumpUntil(pump, [&] {
    pump_io();
    return eof;
  }));

  ASSERT_TRUE(server->GracefulShutdown().ok());
  EXPECT_EQ(server->connection_count(), 0u);
}

std::unique_ptr<NetServer> MakeEchoHttpServer(std::chrono::milliseconds message_timeout) {
  std::unique_ptr<NetServer> server =
      NetServer::Builder()
          .Listen("127.0.0.1:0")
          .IoThreads(1)
          .SignalHandlers(false)
          .MessageTimeout(message_timeout)
          .SetCodecFactory([] { return std::make_unique<HttpServerCodec>(); })
          .On(MakeHttpHandler([](const HttpRequest& req) -> Result<HttpResponse> {
            if (req.method == "GET" && req.target == "/hello") {
              return HttpResponse::Ok("world");
            }
            if (req.method == "POST" && req.target == "/echo") {
              return HttpResponse::Ok(req.body);
            }
            return HttpResponse::Status(404, "nope");
          }))
          .Build();
  return server;
}

// 原始 HTTP 测试客户端（Pump 驱动）。
struct RawHttpClient {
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
};

TEST(HttpServerTest, MalformedRequestGets400AndChunkedPostWorks) {
  auto server = MakeEchoHttpServer(milliseconds(0));
  ASSERT_TRUE(server->Start().ok());

  // 1) 畸形请求 → 400 响应 + 断开（而不是静默断连）
  {
    RawHttpClient client;
    ASSERT_TRUE(client.Connect(server->listen_addr()));
    ASSERT_TRUE(client.SendAll("NOT-HTTP\r\n\r\n"));
    ASSERT_TRUE(PumpUntil(client.pump, [&] {
      client.PumpIo();
      return client.rx.find("\r\n\r\n") != std::string::npos && client.eof;
    }));
    EXPECT_EQ(client.rx.rfind("HTTP/1.1 400 Bad Request", 0), 0u);
  }
  // 2) chunked POST /echo → 200 + 回显
  {
    RawHttpClient client;
    ASSERT_TRUE(client.Connect(server->listen_addr()));
    ASSERT_TRUE(
        client.SendAll("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                       "5\r\nhello\r\n"
                       "6\r\n world\r\n"
                       "0\r\n\r\n"));
    RawResponse resp;
    ASSERT_TRUE(PumpUntil(client.pump, [&] {
      client.PumpIo();
      return TryTakeResponse(&client.rx, &resp);
    }));
    EXPECT_EQ(resp.head.rfind("HTTP/1.1 200 OK", 0), 0u);
    EXPECT_EQ(resp.body, "hello world");
  }
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(HttpServerTest, MessageTimeoutClosesSlowRequest) {
  auto server = MakeEchoHttpServer(milliseconds(80));
  ASSERT_TRUE(server->Start().ok());
  RawHttpClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));

  // 完整请求在超时内正常完成
  ASSERT_TRUE(client.SendAll("GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"));
  RawResponse resp;
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &resp);
  }));
  EXPECT_EQ(resp.body, "world");

  // 半条请求迟迟不齐 → 超时关闭（kIdleTimeout）
  ASSERT_TRUE(client.SendAll("GET /hello HTTP/1.1\r\nHost: x\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.eof;
  }));
  EXPECT_TRUE(client.eof);
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

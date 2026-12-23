// T212 HTTP 路由 + 流式响应集成测试：HttpRouter 参数/通配/405/404/指标、chunked
// 流式响应、查询解析。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/http_codec.h"
#include "netio/sdk/http_router.h"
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
  // 发送一个 Connection: close 请求并读完全部响应（原始字节）。
  std::string RequestClose(const std::string& req) {
    rx.clear();
    eof = false;
    if (!SendAll(req)) {
      return "";
    }
    PumpUntil(pump, [&] {
      PumpIo();
      return eof;
    });
    return rx;
  }
};

std::size_t ContentLengthOf(const std::string& head) {
  const std::string key = "Content-Length: ";
  const std::size_t pos = head.find(key);
  if (pos == std::string::npos) {
    return 0;
  }
  return static_cast<std::size_t>(std::stoul(head.substr(pos + key.size())));
}

// 从 rx 切出一个完整响应（按 Content-Length）。
bool TryTakeResponse(std::string* rx, std::string* head, std::string* body) {
  const std::size_t sep = rx->find("\r\n\r\n");
  if (sep == std::string::npos) {
    return false;
  }
  const std::size_t len = ContentLengthOf(rx->substr(0, sep));
  if (rx->size() < sep + 4 + len) {
    return false;
  }
  *head = rx->substr(0, sep);
  *body = rx->substr(sep + 4, len);
  rx->erase(0, sep + 4 + len);
  return true;
}

TEST(HttpRouterTest, ParamsQueryWildcard405AndMetrics) {
  MetricsRegistry registry;
  HttpRouter router(&registry);
  ASSERT_TRUE(router
                  .Get("/users/:id/profile",
                       [](RequestContext&, const HttpRequest& req,
                          const HttpPathParams& params) -> Result<HttpResponse> {
                         const auto id = params.find("id");
                         const auto query = ParseQueryString(req.query());
                         std::string out = id != params.end() ? id->second : "?";
                         out += ":";
                         const auto y = query.find("y");
                         out += y != query.end() ? y->second : "";
                         return HttpResponse::Ok(out);
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/echo",
                        [](RequestContext&, const HttpRequest& req, const HttpPathParams&)
                            -> Result<HttpResponse> { return HttpResponse::Ok(req.body); })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/static/*",
                       [](RequestContext&, const HttpRequest&,
                          const HttpPathParams& params) -> Result<HttpResponse> {
                         return HttpResponse::Ok("splat:" + params.at("*"));
                       })
                  .ok());

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("http")  // T212：内置协议名注册
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  RawHttpClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  std::string head;
  std::string body;

  // 1) GET 路径参数 + 查询串（百分号/加号解码）
  ASSERT_TRUE(
      client.SendAll("GET /users/42/profile?x=1&y=hello%20world HTTP/1.1\r\nHost: x\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &head, &body);
  }));
  EXPECT_EQ(head.rfind("HTTP/1.1 200 OK", 0), 0u);
  EXPECT_EQ(body, "42:hello world");

  // 2) POST 回显
  ASSERT_TRUE(client.SendAll("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nabc"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &head, &body);
  }));
  EXPECT_EQ(body, "abc");

  // 3) 通配捕获剩余路径
  ASSERT_TRUE(client.SendAll("GET /static/a/b/c.txt HTTP/1.1\r\nHost: x\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &head, &body);
  }));
  EXPECT_EQ(body, "splat:a/b/c.txt");

  // 4) 路径存在但方法不符 → 405 + Allow
  ASSERT_TRUE(client.SendAll("POST /users/42/profile HTTP/1.1\r\nHost: x\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &head, &body);
  }));
  EXPECT_EQ(head.rfind("HTTP/1.1 405 Method Not Allowed", 0), 0u);
  EXPECT_NE(head.find("allow: GET"), std::string::npos);

  // 5) 未命中 → 404
  ASSERT_TRUE(client.SendAll("GET /nope HTTP/1.1\r\nHost: x\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return TryTakeResponse(&client.rx, &head, &body);
  }));
  EXPECT_EQ(head.rfind("HTTP/1.1 404 Not Found", 0), 0u);
  EXPECT_EQ(body, "not found");

  // 6) 指标：GET 200 ×2、POST 200 ×1、POST 405 ×1、GET 404 ×1
  const std::string text = registry.ExportPrometheus();
  EXPECT_NE(text.find("netio_http_requests_total{method=\"GET\",status=\"200\"} 2"),
            std::string::npos);
  EXPECT_NE(text.find("netio_http_requests_total{method=\"POST\",status=\"200\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_http_requests_total{method=\"POST\",status=\"405\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_http_requests_total{method=\"GET\",status=\"404\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_http_request_duration_seconds_count 5"), std::string::npos);

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(HttpRouterTest, CustomNotFoundAndValidation) {
  HttpRouter router;
  EXPECT_EQ(router
                .Get("no-slash", [](RequestContext&, const HttpRequest&,
                                    const HttpPathParams&) { return HttpResponse::Ok(); })
                .error()
                .code,
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(router
                .Get("/a/*/b", [](RequestContext&, const HttpRequest&,
                                  const HttpPathParams&) { return HttpResponse::Ok(); })
                .error()
                .code,
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(router.Get("/x", nullptr).error().code, ErrorCode::kInvalidArgument);
  router.SetNotFound(
      [](RequestContext&, const HttpRequest&, const HttpPathParams&) -> Result<HttpResponse> {
        return HttpResponse::Status(418, "teapot");
      });

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("http")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  RawHttpClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  const std::string resp =
      client.RequestClose("GET /missing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  EXPECT_EQ(resp.rfind("HTTP/1.1 418 ", 0), 0u);
  EXPECT_NE(resp.find("teapot"), std::string::npos);
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(HttpRouterTest, StreamingChunkedResponse) {
  MetricsRegistry registry;
  HttpRouter router(&registry);
  ASSERT_TRUE(router
                  .Get("/stream",
                       [](RequestContext& ctx, const HttpRequest&,
                          const HttpPathParams&) -> Result<HttpResponse> {
                         HttpStreamWriter stream = ctx.MakeHttpStream();
                         if (!stream.Begin(HttpResponse::Ok())) {
                           return Error{ErrorCode::kInvalidState, 0, "stream begin failed"};
                         }
                         stream.Write("part1;");
                         stream.Write("part2");
                         stream.End();
                         return HttpAlreadyReplied();
                       })
                  .ok());
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("http")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  RawHttpClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  const std::string raw =
      client.RequestClose("GET /stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  const std::size_t sep = raw.find("\r\n\r\n");
  ASSERT_NE(sep, std::string::npos);
  const std::string head = raw.substr(0, sep);
  const std::string body = raw.substr(sep + 4);
  EXPECT_EQ(head.rfind("HTTP/1.1 200 OK", 0), 0u);
  EXPECT_NE(head.find("Transfer-Encoding: chunked"), std::string::npos);
  EXPECT_NE(head.find("Connection: close"), std::string::npos);
  EXPECT_EQ(head.find("content-length"), std::string::npos);
  // 6\r\npart1;\r\n5\r\npart2\r\n0\r\n\r\n
  EXPECT_EQ(body, "6\r\npart1;\r\n5\r\npart2\r\n0\r\n\r\n");

  const std::string text = registry.ExportPrometheus();
  EXPECT_NE(text.find("netio_http_requests_total{method=\"GET\",status=\"stream\"} 1"),
            std::string::npos);
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

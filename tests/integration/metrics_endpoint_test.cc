// T065 管理端点集成测试：GET /metrics、/health、404 与连接关闭语义。
#include <gtest/gtest.h>

#include <chrono>
#include <string>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/sdk/metrics_endpoint.h"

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

std::string HttpGet(EventLoop& pump, const std::string& addr, const std::string& path) {
  const auto parsed = ParseIpv4Endpoint(addr);
  if (!parsed.ok()) {
    return {};
  }
  auto client = Socket::CreateTcp();
  if (!client.ok()) {
    return {};
  }
  const auto cr = client.value().Connect(parsed.value());
  (void)cr;
  const std::string req = "GET " + path + " HTTP/1.1\r\nHost: test\r\n\r\n";
  if (!PumpUntil(
          pump,
          [&] {
            const auto s = client.value().Send(req.data(), req.size());
            return s.ok() && s.value() == req.size();
          },
          2000)) {
    return {};
  }
  std::string resp;
  bool eof = false;
  PumpUntil(
      pump,
      [&] {
        char buf[512];
        for (;;) {
          const auto rr = client.value().Recv(buf, sizeof(buf));
          if (!rr.ok()) {
            break;
          }
          if (rr.value() == 0) {
            eof = true;
            break;
          }
          resp.append(buf, rr.value());
        }
        return eof;
      },
      3000);
  return resp;
}

TEST(MetricsEndpointTest, ServesMetricsHealthAndNotFound) {
  const std::string custom_metrics = "netio_test_custom_metric 7\n";
  MetricsEndpoint endpoint("127.0.0.1:0", [&](const std::string& path) -> std::string {
    if (path == "/metrics") {
      return custom_metrics;
    }
    return {};
  });
  ASSERT_TRUE(endpoint.Start().ok());
  EXPECT_TRUE(endpoint.running());
  EXPECT_NE(endpoint.listen_addr(), "127.0.0.1:0");

  EventLoop pump;

  const std::string metrics = HttpGet(pump, endpoint.listen_addr(), "/metrics");
  EXPECT_NE(metrics.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(metrics.find("Content-Length: 27"), std::string::npos);
  EXPECT_NE(metrics.find("netio_test_custom_metric 7"), std::string::npos);
  EXPECT_NE(metrics.find("Connection: close"), std::string::npos);

  const std::string health = HttpGet(pump, endpoint.listen_addr(), "/health?probe=1");
  EXPECT_NE(health.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(health.find("\r\n\r\nOK\n"), std::string::npos);

  const std::string not_found = HttpGet(pump, endpoint.listen_addr(), "/nope");
  EXPECT_NE(not_found.find("HTTP/1.1 404 Not Found"), std::string::npos);
  EXPECT_NE(not_found.find("not found"), std::string::npos);

  endpoint.Stop();
  EXPECT_FALSE(endpoint.running());
}

TEST(MetricsEndpointTest, StartTwiceRejected) {
  MetricsEndpoint endpoint("127.0.0.1:0", [](const std::string&) { return std::string(); });
  ASSERT_TRUE(endpoint.Start().ok());
  const auto again = endpoint.Start();
  ASSERT_FALSE(again.ok());
  EXPECT_EQ(again.error().code, ErrorCode::kInvalidState);
  endpoint.Stop();
  endpoint.Stop();  // 幂等
}

TEST(MetricsEndpointTest, InvalidAddrFailsStart) {
  MetricsEndpoint endpoint("bad-addr", [](const std::string&) { return std::string(); });
  const auto r = endpoint.Start();
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(endpoint.running());
}

}  // namespace
}  // namespace netio

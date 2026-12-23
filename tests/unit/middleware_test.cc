#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "netio/obs/metrics.h"
#include "netio/runtime/middleware.h"

namespace netio {
namespace {

TEST(RateLimitMiddlewareTest, TokenBucketRefillsOverTime) {
  FakeClock clock;
  RateLimitMiddleware mw(2.0, 2.0, &clock);  // 2 token/s，突发 2

  auto pass = [&]() -> bool {
    MessagePtr out;
    const Error e = mw.OnRead(std::make_unique<ByteMessage>("m"), &out);
    return e.ok() && out != nullptr;
  };

  EXPECT_TRUE(pass());
  EXPECT_TRUE(pass());
  EXPECT_FALSE(pass());  // token 用尽
  EXPECT_EQ(mw.rejected(), 1u);

  clock.Advance(std::chrono::milliseconds(500));  // +1 token
  EXPECT_TRUE(pass());
  EXPECT_FALSE(pass());

  clock.Advance(std::chrono::seconds(10));  // 补满到突发 2
  EXPECT_TRUE(pass());
  EXPECT_TRUE(pass());
  EXPECT_FALSE(pass());
  EXPECT_EQ(mw.rejected(), 3u);
}

TEST(RateLimitMiddlewareTest, RejectionReturnsResourceExhaustedAndStopsMessage) {
  FakeClock clock;
  RateLimitMiddleware mw(1.0, 1.0, &clock);
  MessagePtr out;
  ASSERT_TRUE(mw.OnRead(std::make_unique<ByteMessage>("first"), &out).ok());
  ASSERT_NE(out, nullptr);
  out.reset();
  const Error e = mw.OnRead(std::make_unique<ByteMessage>("second"), &out);
  EXPECT_EQ(e.code, ErrorCode::kResourceExhausted);
  EXPECT_EQ(out, nullptr);
}

TEST(MetricsMiddlewareTest, CountsInboundAndOutboundMessages) {
  MetricsRegistry reg;
  MetricsMiddleware mw(reg);

  for (int i = 0; i < 2; ++i) {
    MessagePtr out;
    ASSERT_TRUE(mw.OnRead(std::make_unique<ByteMessage>("in"), &out).ok());
    ASSERT_NE(out, nullptr);
  }
  for (int i = 0; i < 3; ++i) {
    MessagePtr out;
    ASSERT_TRUE(mw.OnWrite(std::make_unique<ByteMessage>("out"), &out).ok());
    ASSERT_NE(out, nullptr);
  }
  const std::string text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_messages_in_total 2"), std::string::npos);
  EXPECT_NE(text.find("netio_messages_out_total 3"), std::string::npos);
}

TEST(LoggingMiddlewareTest, InvokesSinkOnReadAndWrite) {
  std::vector<std::string> logged;
  LoggingMiddleware mw([&](LogLevel level, std::string_view msg) {
    logged.emplace_back(std::string(LogLevelName(level)) + ":" + std::string(msg));
  });

  MessagePtr out;
  ASSERT_TRUE(mw.OnRead(std::make_unique<ByteMessage>("a"), &out).ok());
  ASSERT_NE(out, nullptr);
  ASSERT_TRUE(mw.OnWrite(std::make_unique<ByteMessage>("b"), &out).ok());
  ASSERT_TRUE(mw.OnRead(std::make_unique<ByteMessage>("c"), &out).ok());

  ASSERT_EQ(logged.size(), 3u);
  EXPECT_EQ(logged[0], "DEBUG:pipeline: message in");
  EXPECT_EQ(logged[1], "DEBUG:pipeline: message out");
}

TEST(MiddlewareTest, MiddlewarePassesMessageThrough) {
  RateLimitMiddleware mw(100.0, 100.0);
  MessagePtr out;
  ASSERT_TRUE(mw.OnRead(std::make_unique<ByteMessage>("payload"), &out).ok());
  ASSERT_NE(out, nullptr);
  auto* b = dynamic_cast<ByteMessage*>(out.get());
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->payload, "payload");
}

}  // namespace
}  // namespace netio

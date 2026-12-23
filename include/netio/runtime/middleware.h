// NetIO public API: netio/runtime/middleware.h (T081)
// 内置 Pipeline 中间件：Token Bucket 限流、消息计数指标、日志。
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>

#include "netio/base/clock.h"
#include "netio/base/error.h"
#include "netio/obs/logger.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/pipeline.h"

namespace netio {

// Token Bucket 限流（入站）：每条消息消耗 1 token；无 token 返回
// kResourceExhausted（可跨连接共享）。
class RateLimitMiddleware final : public Middleware {
 public:
  // rate_per_sec 每秒补充 token 数；burst 桶容量。clock 为空使用 SystemClock。
  RateLimitMiddleware(double rate_per_sec, double burst, Clock* clock = nullptr);

  Error OnRead(MessagePtr msg, MessagePtr* out) override;

  std::uint64_t rejected() const noexcept { return rejected_.load(std::memory_order_relaxed); }

 private:
  double rate_;
  double burst_;
  Clock* clock_;
  std::mutex mu_;
  double tokens_ = 0.0;
  Duration last_refill_ = Duration::zero();
  std::atomic<std::uint64_t> rejected_{0};
};

// 指标中间件：入站消息计 netio_messages_in_total；出站编码计 netio_messages_out_total（T060
// 接线）。
class MetricsMiddleware final : public Middleware {
 public:
  explicit MetricsMiddleware(MetricsRegistry& registry, const Labels& labels = Labels{});

  Error OnRead(MessagePtr msg, MessagePtr* out) override;
  Error OnWrite(MessagePtr msg, MessagePtr* out) override;

 private:
  Counter* in_ = nullptr;
  Counter* out_ = nullptr;
};

// 日志中间件：OnRead/OnWrite 时调用注入的 sink（如包装 AsyncLogger::Log）。
class LoggingMiddleware final : public Middleware {
 public:
  using Sink = std::function<void(LogLevel, std::string_view)>;

  explicit LoggingMiddleware(Sink sink);

  Error OnRead(MessagePtr msg, MessagePtr* out) override;
  Error OnWrite(MessagePtr msg, MessagePtr* out) override;

 private:
  Sink sink_;
};

}  // namespace netio

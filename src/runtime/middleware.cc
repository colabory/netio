#include "netio/runtime/middleware.h"

#include <utility>

#include "netio/obs/metric_names.h"

namespace netio {

RateLimitMiddleware::RateLimitMiddleware(double rate_per_sec, double burst, Clock* clock)
    : rate_(rate_per_sec > 0.0 ? rate_per_sec : 1.0),
      burst_(burst > 0.0 ? burst : 1.0),
      clock_(clock != nullptr ? clock : &SystemClock::Instance()) {
  last_refill_ = clock_->Now().time_since_epoch();
  tokens_ = burst_;
}

Error RateLimitMiddleware::OnRead(MessagePtr msg, MessagePtr* out) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    const Duration now = clock_->Now().time_since_epoch();
    const double elapsed_sec =
        std::chrono::duration_cast<std::chrono::duration<double>>(now - last_refill_).count();
    if (elapsed_sec > 0.0) {
      tokens_ += elapsed_sec * rate_;
      if (tokens_ > burst_) {
        tokens_ = burst_;
      }
    }
    last_refill_ = now;
    if (tokens_ >= 1.0) {
      tokens_ -= 1.0;
    } else {
      rejected_.fetch_add(1, std::memory_order_relaxed);
      return Error{ErrorCode::kResourceExhausted, 0, "rate limited"};
    }
  }
  *out = std::move(msg);
  return Error{};
}

MetricsMiddleware::MetricsMiddleware(MetricsRegistry& registry, const Labels& labels) {
  in_ = registry.RegisterCounter(metrics::kMessagesInTotal, labels);
  out_ = registry.RegisterCounter(metrics::kMessagesOutTotal, labels);
}

Error MetricsMiddleware::OnRead(MessagePtr msg, MessagePtr* out) {
  in_->Inc();
  *out = std::move(msg);
  return Error{};
}

Error MetricsMiddleware::OnWrite(MessagePtr msg, MessagePtr* out) {
  out_->Inc();
  *out = std::move(msg);
  return Error{};
}

LoggingMiddleware::LoggingMiddleware(Sink sink) : sink_(std::move(sink)) {}

Error LoggingMiddleware::OnRead(MessagePtr msg, MessagePtr* out) {
  if (sink_) {
    sink_(LogLevel::kDebug, "pipeline: message in");
  }
  *out = std::move(msg);
  return Error{};
}

Error LoggingMiddleware::OnWrite(MessagePtr msg, MessagePtr* out) {
  if (sink_) {
    sink_(LogLevel::kDebug, "pipeline: message out");
  }
  *out = std::move(msg);
  return Error{};
}

}  // namespace netio

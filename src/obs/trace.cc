#include "netio/obs/trace.h"

#include "netio/base/clock.h"

namespace netio {

namespace {

std::atomic<std::uint64_t>& IdCounter() {
  static std::atomic<std::uint64_t> counter{
      static_cast<std::uint64_t>(SteadyClock::now().time_since_epoch().count()) ^
      0x9E3779B97F4A7C15ULL};
  return counter;
}

// splitmix64：单调计数器混合为 64 位伪随机 id（非零）。
std::uint64_t NextId() {
  std::uint64_t x = IdCounter().fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  x ^= x >> 31;
  return x == 0 ? 1u : x;
}

thread_local TraceContext g_current{};

}  // namespace

TraceContext NewTrace() {
  return TraceContext{NextId(), NextId()};
}

TraceContext NewChildSpan(const TraceContext& parent) {
  return TraceContext{parent.trace_id != 0 ? parent.trace_id : NextId(), NextId()};
}

TraceScope::TraceScope(const TraceContext& ctx) : previous_(g_current) {
  g_current = ctx;
}

TraceScope::~TraceScope() {
  g_current = previous_;
}

TraceContext TraceScope::Current() noexcept {
  return g_current;
}

TraceSampler::TraceSampler(double sample_rate) {
  SetRate(sample_rate);
}

void TraceSampler::SetRate(double rate) noexcept {
  if (!(rate > 0.0)) {
    rate = 0.0;  // 含 NaN
  }
  if (rate > 1.0) {
    rate = 1.0;
  }
  threshold_.store(static_cast<std::uint64_t>(rate * static_cast<double>(kScale)),
                   std::memory_order_relaxed);
}

double TraceSampler::rate() const noexcept {
  return static_cast<double>(threshold_.load(std::memory_order_relaxed)) /
         static_cast<double>(kScale);
}

bool TraceSampler::ShouldSample() noexcept {
  const std::uint64_t threshold = threshold_.load(std::memory_order_relaxed);
  if (threshold == 0) {
    return false;
  }
  if (threshold >= kScale) {
    return true;
  }
  const std::uint64_t pos = counter_.fetch_add(1, std::memory_order_relaxed) % kScale;
  return pos < threshold;
}

}  // namespace netio

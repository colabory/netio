// NetIO public API: netio/base/clock.h (T013)
// 时间抽象：生产使用 SystemClock（steady_clock）；测试可注入 FakeClock。
#pragma once

#include <chrono>

namespace netio {

using SteadyClock = std::chrono::steady_clock;
using TimePoint = SteadyClock::time_point;
using Duration = SteadyClock::duration;

class Clock {
 public:
  virtual ~Clock() = default;
  virtual TimePoint Now() const = 0;
};

class SystemClock final : public Clock {
 public:
  TimePoint Now() const override { return SteadyClock::now(); }
  static SystemClock& Instance();
};

// 测试用假时钟：时间只在 Advance 时前进。
class FakeClock final : public Clock {
 public:
  explicit FakeClock(TimePoint start = TimePoint{}) : now_(start) {}
  TimePoint Now() const override { return now_; }
  void Advance(Duration d) { now_ += d; }

 private:
  TimePoint now_;
};

}  // namespace netio

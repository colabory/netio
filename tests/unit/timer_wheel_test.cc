// T022 分层时间轮单元测试：与 TimerScheduler 共用定时器契约 + 轮专属用例
// （多层级联、边界精确性、整层跳跃快路径、惰性取消、亚毫秒精确到期、与最小堆逐事件对拍）。
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "contract/timer_contract.h"
#include "netio/core/timer.h"
#include "netio/core/timer_wheel.h"

namespace netio {
namespace {

using std::chrono::microseconds;
using std::chrono::milliseconds;

TimePoint At(std::int64_t ms) {
  return TimePoint{} + milliseconds(ms);
}

TEST(TimerWheelTest, SatisfiesTimerContract) {
  contract::RunTimerSchedulerContract<TimerWheel>();
}

// 覆盖 5 层时间轮（1ms / 64ms / 4096ms / 262144ms / 16777216ms 槽宽）与最小堆兜底（>12.4 天）。
TEST(TimerWheelTest, MultiLevelCascadesAndOverflowHeap) {
  TimerWheel s(At(0));
  std::vector<std::string> fired;
  struct Case {
    const char* name;
    int ms;
    int id;
  };
  // 各层代表值 + 超出最大跨度（约 12.4 天）的兜底路径
  const std::vector<Case> cases = {
      {"L0-30ms", 30, 0},
      {"L0-63ms", 63, 1},
      {"L1-64ms", 64, 2},
      {"L1-100ms", 100, 3},
      {"L1-4000ms", 4000, 4},
      {"L2-4096ms", 4096, 5},
      {"L2-100000ms", 100000, 6},
      {"L3-262144ms", 262144, 7},
      {"L3-3600000ms", 3600000, 8},
      {"L4-16777216ms", 16777216, 9},
      {"L4-500000000ms", 500000000, 10},
      {"OVF-1500000000ms", 1500000000, 11},  // ~17.4 天 > 12.4 天 → 最小堆兜底
  };
  std::vector<TimePoint> deadlines;
  for (const auto& c : cases) {
    const TimePoint d = At(c.ms);
    deadlines.push_back(d);
    ASSERT_TRUE(s.Add(d, Duration::zero(), [&fired, name = std::string(c.name)] {
                   fired.push_back(name);
                 }).ok());
  }
  EXPECT_EQ(s.size(), cases.size());

  // 逐时间点验证：不早触发、到点恰好触发
  int expected_fired = 0;
  for (std::size_t i = 0; i < cases.size(); ++i) {
    const TimePoint d = deadlines[i];
    // 提前 1ms 不触发（可能触发之前已到期的，但此时间点按升序检查）
    const auto early = s.PopExpired(d - milliseconds(1));
    EXPECT_EQ(static_cast<int>(fired.size()), expected_fired)
        << "timer fired early at " << cases[i].name;
    EXPECT_TRUE(early.empty());
    const auto due = s.PopExpired(d);
    ASSERT_EQ(due.size(), 1u) << cases[i].name;
    due[0]();
    ++expected_fired;
    EXPECT_EQ(fired.back(), std::string(cases[i].name));
    // EarliestDeadline 不晚于下一个尚未到期的时间点
    if (i + 1 < cases.size()) {
      EXPECT_LE(s.EarliestDeadline(), deadlines[i + 1]) << "after " << cases[i].name;
    }
  }
  EXPECT_TRUE(s.empty());
  EXPECT_EQ(s.size(), 0u);
  EXPECT_EQ(s.EarliestDeadline(), TimePoint::max());
}

// 大时间跳跃：整层快路径（跨过多层周期）下所有到期定时器按顺序恰好触发一次。
TEST(TimerWheelTest, HugeJumpFiresAllInOrder) {
  TimerWheel s(At(0));
  constexpr int kTimers = 2000;
  std::vector<int> fired;
  // 确定性伪随机截止时间，分布在 [1ms, 3600s]
  std::uint64_t state = 0x2545F4914F6CDD1DULL;
  std::vector<int> order;
  for (int i = 0; i < kTimers; ++i) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    const int ms = 1 + static_cast<int>((state >> 33) % 3600000u);
    order.push_back(ms);
    ASSERT_TRUE(s.Add(At(ms), Duration::zero(), [&fired, i] { fired.push_back(i); }).ok());
  }
  const auto due = s.PopExpired(At(7200000));  // 跳 2 小时
  ASSERT_EQ(due.size(), static_cast<std::size_t>(kTimers));
  for (auto& cb : due) {
    cb();
  }
  ASSERT_EQ(fired.size(), static_cast<std::size_t>(kTimers));
  // 触发顺序应为 deadline 升序
  for (int i = 1; i < kTimers; ++i) {
    EXPECT_LE(order[static_cast<std::size_t>(fired[static_cast<std::size_t>(i - 1)])],
              order[static_cast<std::size_t>(fired[static_cast<std::size_t>(i)])]);
  }
  EXPECT_TRUE(s.empty());
}

// 惰性取消：任意层级的定时器取消后即使级联/弹出也不触发。
TEST(TimerWheelTest, CancelAcrossLevels) {
  TimerWheel s(At(0));
  bool fired_any = false;
  const auto a = s.Add(At(30), Duration::zero(), [&] { fired_any = true; });
  const auto b = s.Add(At(100), Duration::zero(), [&] { fired_any = true; });
  const auto c = s.Add(At(70000), Duration::zero(), [&] { fired_any = true; });
  const auto d = s.Add(At(1000000000), Duration::zero(), [&] { fired_any = true; });
  ASSERT_TRUE(a.ok());
  ASSERT_TRUE(b.ok());
  ASSERT_TRUE(c.ok());
  ASSERT_TRUE(d.ok());
  s.Cancel(a.value());
  s.Cancel(b.value());
  s.Cancel(c.value());
  s.Cancel(d.value());
  EXPECT_EQ(s.size(), 0u);
  int fired = 0;
  (void)s.Add(At(2000000000), Duration::zero(), [&] { ++fired; });
  auto due = s.PopExpired(At(3000000000));
  ASSERT_EQ(due.size(), 1u);
  due[0]();
  EXPECT_EQ(fired, 1);
  EXPECT_FALSE(fired_any);
  EXPECT_TRUE(s.empty());
}

// 亚毫秒精确到期：时间轮按毫秒刻度分桶，未到精确 deadline 时不得提前触发。
TEST(TimerWheelTest, SubMillisecondPrecision) {
  TimerWheel s(TimePoint{});
  std::vector<int> fired;
  const TimePoint d1 = TimePoint{} + microseconds(10400);  // 10.4ms
  const TimePoint d2 = TimePoint{} + microseconds(10900);  // 10.9ms
  ASSERT_TRUE(s.Add(d1, Duration::zero(), [&] { fired.push_back(1); }).ok());
  ASSERT_TRUE(s.Add(d2, Duration::zero(), [&] { fired.push_back(2); }).ok());

  EXPECT_TRUE(s.PopExpired(TimePoint{} + microseconds(10000)).empty());
  auto due = s.PopExpired(TimePoint{} + microseconds(10500));
  ASSERT_EQ(due.size(), 1u);
  due[0]();
  ASSERT_EQ(fired.size(), 1u);
  EXPECT_EQ(fired[0], 1);

  EXPECT_TRUE(s.PopExpired(TimePoint{} + microseconds(10800)).empty());
  due = s.PopExpired(TimePoint{} + microseconds(10900));
  ASSERT_EQ(due.size(), 1u);
  due[0]();
  ASSERT_EQ(fired.size(), 2u);
  EXPECT_EQ(fired[1], 2);
}

// 与最小堆实现逐事件对拍：随机一次性/周期/取消 + 随机时间步进，触发序列与活跃数一致。
TEST(TimerWheelTest, MatchesHeapSchedulerBehavior) {
  const TimePoint start = At(1000);
  TimerWheel wheel(start);
  TimerScheduler heap(start);
  std::vector<int> fired_wheel;
  std::vector<int> fired_heap;
  std::vector<TimerId> wheel_ids;
  std::vector<TimerId> heap_ids;

  std::uint64_t state = 0x123456789ABCDEFULL;
  auto rnd = [&state]() -> std::uint64_t {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return state >> 17;
  };
  constexpr int kTimers = 800;
  for (int i = 0; i < kTimers; ++i) {
    const int ms = static_cast<int>(rnd() % 600000u);  // [0, 10min)
    const bool periodic = (rnd() % 5u) == 0;
    const int interval_ms = periodic ? (1 + static_cast<int>(rnd() % 5000u)) : 0;
    auto w = wheel.Add(start + milliseconds(ms), milliseconds(interval_ms),
                       [&fired_wheel, i] { fired_wheel.push_back(i); });
    auto h = heap.Add(start + milliseconds(ms), milliseconds(interval_ms),
                      [&fired_heap, i] { fired_heap.push_back(i); });
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(h.ok());
    wheel_ids.push_back(w.value());
    heap_ids.push_back(h.value());
  }
  // 随机取消 15%
  for (int i = 0; i < kTimers; ++i) {
    if ((rnd() % 100u) < 15u) {
      wheel.Cancel(wheel_ids[static_cast<std::size_t>(i)]);
      heap.Cancel(heap_ids[static_cast<std::size_t>(i)]);
    }
  }
  EXPECT_EQ(wheel.size(), heap.size());

  // 逐步推进时间（含跨层边界、重复推进、大跳跃）
  const std::vector<int> steps = {10, 50, 70, 500, 1000, 4000, 5000, 60000, 300000, 900000};
  for (const int step_ms : steps) {
    const TimePoint now = start + milliseconds(step_ms);
    auto dw = wheel.PopExpired(now);
    auto dh = heap.PopExpired(now);
    ASSERT_EQ(dw.size(), dh.size()) << "at " << step_ms;
    for (auto& cb : dw) {
      cb();
    }
    for (auto& cb : dh) {
      cb();
    }
    EXPECT_EQ(fired_wheel, fired_heap) << "at " << step_ms;
    EXPECT_EQ(wheel.size(), heap.size()) << "at " << step_ms;
    // 非空时 EarliestDeadline 必为有限值（触发时机正确性已由与最小堆的逐事件对拍覆盖）
    if (!wheel.empty()) {
      EXPECT_NE(wheel.EarliestDeadline(), TimePoint::max()) << "at " << step_ms;
    } else {
      EXPECT_EQ(wheel.EarliestDeadline(), TimePoint::max()) << "at " << step_ms;
    }
  }
}

}  // namespace
}  // namespace netio

// 定时器调度器契约测试（T022）：TimerScheduler（最小堆）与 TimerWheel（分层时间轮）
// 必须通过同一组语义检查（接口、顺序、惰性取消、周期防突发、过去 deadline）。
#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <vector>

#include "netio/core/timer.h"

namespace netio {
namespace contract {

inline TimePoint TimerAt(int ms) {
  return TimePoint{} + std::chrono::milliseconds(ms);
}

template <typename Timer>
void RunTimerSchedulerContract() {
  using std::chrono::milliseconds;

  // 1) 空调度器
  {
    Timer s(TimerAt(0));
    EXPECT_TRUE(s.empty());
    EXPECT_EQ(s.size(), 0u);
    EXPECT_EQ(s.EarliestDeadline(), TimePoint::max());
    EXPECT_TRUE(s.PopExpired(TimerAt(1000)).empty());
  }

  // 2) id 递增
  {
    Timer s(TimerAt(0));
    const auto a = s.Add(TimerAt(100), Duration::zero(), [] {});
    const auto b = s.Add(TimerAt(200), Duration::zero(), [] {});
    ASSERT_TRUE(a.ok());
    ASSERT_TRUE(b.ok());
    EXPECT_NE(a.value(), kInvalidTimerId);
    EXPECT_LT(a.value(), b.value());
    EXPECT_EQ(s.size(), 2u);
  }

  // 3) 参数校验
  {
    Timer s(TimerAt(0));
    const auto null_cb = s.Add(TimerAt(10), Duration::zero(), nullptr);
    ASSERT_FALSE(null_cb.ok());
    EXPECT_EQ(null_cb.error().code, ErrorCode::kInvalidArgument);
    const auto neg = s.Add(TimerAt(10), milliseconds(-5), [] {});
    ASSERT_FALSE(neg.ok());
    EXPECT_EQ(neg.error().code, ErrorCode::kInvalidArgument);
    EXPECT_TRUE(s.empty());
  }

  // 4) 到期顺序（按 deadline 升序）与 EarliestDeadline
  {
    Timer s(TimerAt(0));
    std::vector<int> fired;
    ASSERT_TRUE(s.Add(TimerAt(300), Duration::zero(), [&] { fired.push_back(3); }).ok());
    ASSERT_TRUE(s.Add(TimerAt(100), Duration::zero(), [&] { fired.push_back(1); }).ok());
    ASSERT_TRUE(s.Add(TimerAt(200), Duration::zero(), [&] { fired.push_back(2); }).ok());
    EXPECT_LE(s.EarliestDeadline(), TimerAt(100));  // 时间轮实现可为保守下界

    auto due = s.PopExpired(TimerAt(50));
    EXPECT_TRUE(due.empty());

    due = s.PopExpired(TimerAt(250));
    ASSERT_EQ(due.size(), 2u);
    for (auto& cb : due) {
      cb();
    }
    EXPECT_EQ(fired, (std::vector<int>{1, 2}));
    EXPECT_EQ(s.size(), 1u);
    EXPECT_LE(s.EarliestDeadline(), TimerAt(300));
  }

  // 5) 取消不触发
  {
    Timer s(TimerAt(0));
    bool fired = false;
    const auto a = s.Add(TimerAt(100), Duration::zero(), [&] { fired = true; });
    ASSERT_TRUE(a.ok());
    s.Cancel(a.value());
    EXPECT_TRUE(s.empty());
    EXPECT_TRUE(s.PopExpired(TimerAt(1000)).empty());
    EXPECT_FALSE(fired);
  }

  // 6) 过去 deadline 立即到期
  {
    Timer s(TimerAt(500));
    int fired = 0;
    ASSERT_TRUE(s.Add(TimerAt(100), Duration::zero(), [&] { ++fired; }).ok());
    auto due = s.PopExpired(TimerAt(500));
    ASSERT_EQ(due.size(), 1u);
    due[0]();
    EXPECT_EQ(fired, 1);
  }

  // 7) 周期定时器重排防突发
  {
    Timer s(TimerAt(0));
    int fired = 0;
    ASSERT_TRUE(s.Add(TimerAt(100), milliseconds(100), [&] { ++fired; }).ok());

    auto due = s.PopExpired(TimerAt(100));
    ASSERT_EQ(due.size(), 1u);
    for (auto& cb : due) {
      cb();
    }
    EXPECT_LE(s.EarliestDeadline(), TimerAt(200));

    due = s.PopExpired(TimerAt(200));
    ASSERT_EQ(due.size(), 1u);
    for (auto& cb : due) {
      cb();
    }
    EXPECT_LE(s.EarliestDeadline(), TimerAt(300));

    // 落后多个周期：只触发一次，下一次重置为 now + interval
    due = s.PopExpired(TimerAt(1000));
    ASSERT_EQ(due.size(), 1u);
    EXPECT_LE(s.EarliestDeadline(), TimerAt(1100));
    for (auto& cb : due) {
      cb();
    }
    EXPECT_EQ(fired, 3);
  }

  // 8) 周期定时器在下一轮前取消
  {
    Timer s(TimerAt(0));
    int fired = 0;
    const auto id = s.Add(TimerAt(100), milliseconds(100), [&] { ++fired; });
    ASSERT_TRUE(id.ok());
    const auto due = s.PopExpired(TimerAt(100));
    ASSERT_EQ(due.size(), 1u);
    s.Cancel(id.value());
    EXPECT_TRUE(s.empty());
    EXPECT_TRUE(s.PopExpired(TimerAt(1000)).empty());
    EXPECT_EQ(fired, 0);  // 已取消的周期定时器不再触发
  }

  // 9) 取消未知 id 为空操作
  {
    Timer s(TimerAt(0));
    s.Cancel(12345);
    EXPECT_TRUE(s.empty());
  }
}

}  // namespace contract
}  // namespace netio

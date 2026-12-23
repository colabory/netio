#include <gtest/gtest.h>

#include <chrono>
#include <type_traits>

#include "netio/base/clock.h"
#include "netio/base/noncopyable.h"
#include "netio/base/version.h"

namespace netio {
namespace {

TEST(ClockTest, FakeClockStartsAtZeroAndAdvances) {
  FakeClock clk;
  EXPECT_EQ(clk.Now(), TimePoint{});
  clk.Advance(std::chrono::milliseconds(1500));
  EXPECT_EQ(clk.Now(), TimePoint{} + std::chrono::milliseconds(1500));
}

TEST(ClockTest, FakeClockCustomStart) {
  const TimePoint start = TimePoint{} + std::chrono::seconds(10);
  FakeClock clk(start);
  EXPECT_EQ(clk.Now(), start);
}

TEST(ClockTest, SystemClockIsMonotonic) {
  SystemClock& c = SystemClock::Instance();
  const TimePoint a = c.Now();
  const TimePoint b = c.Now();
  EXPECT_LE(a, b);
}

TEST(VersionTest, VersionStringMatchesComponents) {
  EXPECT_EQ(kVersionString, "1.0.0");
  EXPECT_EQ(kVersionMajor, 1);
  EXPECT_EQ(kVersionMinor, 0);
  EXPECT_EQ(kVersionPatch, 0);
}

class NonCopyableDerived : public NonCopyable {};

TEST(NonCopyableTest, DerivedIsNeitherCopyableNorAssignable) {
  static_assert(!std::is_copy_constructible_v<NonCopyableDerived>);
  static_assert(!std::is_copy_assignable_v<NonCopyableDerived>);
  static_assert(std::is_default_constructible_v<NonCopyableDerived>);
  NonCopyableDerived obj;
  (void)obj;
}

}  // namespace
}  // namespace netio

// TimerScheduler（最小堆实现）单元测试：通过共享定时器契约（tests/contract/timer_contract.h）。
#include <gtest/gtest.h>

#include "contract/timer_contract.h"
#include "netio/core/timer.h"

namespace netio {
namespace {

TEST(TimerSchedulerTest, SatisfiesTimerContract) {
  contract::RunTimerSchedulerContract<TimerScheduler>();
}

}  // namespace
}  // namespace netio

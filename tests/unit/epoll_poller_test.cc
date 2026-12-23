#include <gtest/gtest.h>

#include <vector>

#include "contract/poller_contract.h"
#include "netio/core/epoll_poller.h"

namespace netio {
namespace {

TEST(EpollPollerTest, SatisfiesPollerContract) {
  contract::RunPollerContract<EpollPoller>();
}

TEST(EpollPollerTest, WakeupProducesNoVisibleEventsAndDrains) {
  EpollPoller poller;
  poller.Wakeup();
  poller.Wakeup();
  std::vector<Poller::Event> out;
  const auto n = poller.Wait(0, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);
  EXPECT_TRUE(out.empty());

  // 唤醒计数已被排空：再等仍然安静
  out.clear();
  const auto n2 = poller.Wait(10, &out);
  ASSERT_TRUE(n2.ok());
  EXPECT_EQ(n2.value(), 0);
}

TEST(EpollPollerTest, WaitRejectsNullOut) {
  EpollPoller poller;
  const auto r = poller.Wait(0, nullptr);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace netio

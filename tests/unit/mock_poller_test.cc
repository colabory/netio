#include <gtest/gtest.h>

#include <vector>

#include "mock_poller.h"
#include "netio/core/poller.h"

namespace netio {
namespace {

struct DummyChannel {
  int tag = 0;
};

TEST(MockPollerTest, AddModDelLifecycle) {
  MockPoller poller;
  DummyChannel dummy;
  Channel* const ch = reinterpret_cast<Channel*>(&dummy);

  ASSERT_TRUE(poller.Add(3, Poller::kReadable, ch).ok());
  EXPECT_TRUE(poller.Has(3));
  EXPECT_EQ(poller.EventsOf(3), Poller::kReadable);
  EXPECT_EQ(poller.ChannelOf(3), ch);
  EXPECT_EQ(poller.size(), 1u);

  const auto dup = poller.Add(3, Poller::kReadable, ch);
  ASSERT_FALSE(dup.ok());
  EXPECT_EQ(dup.error().code, ErrorCode::kInvalidState);

  ASSERT_TRUE(poller.Mod(3, Poller::kReadable | Poller::kWritable, ch).ok());
  EXPECT_EQ(poller.EventsOf(3), Poller::kReadable | Poller::kWritable);

  ASSERT_TRUE(poller.Del(3).ok());
  EXPECT_FALSE(poller.Has(3));
  const auto again = poller.Del(3);
  ASSERT_FALSE(again.ok());
  EXPECT_EQ(again.error().code, ErrorCode::kInvalidArgument);

  const auto mod_unknown = poller.Mod(3, Poller::kReadable, ch);
  ASSERT_FALSE(mod_unknown.ok());
  EXPECT_EQ(mod_unknown.error().code, ErrorCode::kInvalidArgument);
}

TEST(MockPollerTest, AddRejectsInvalidArguments) {
  MockPoller poller;
  DummyChannel dummy;
  Channel* const ch = reinterpret_cast<Channel*>(&dummy);
  EXPECT_EQ(poller.Add(-1, Poller::kReadable, ch).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(poller.Add(1, Poller::kReadable, nullptr).error().code, ErrorCode::kInvalidArgument);
}

TEST(MockPollerTest, WaitDeliversInjectedEventsForRegisteredFds) {
  MockPoller poller;
  DummyChannel d1;
  DummyChannel d2;
  Channel* const ch1 = reinterpret_cast<Channel*>(&d1);
  Channel* const ch2 = reinterpret_cast<Channel*>(&d2);
  ASSERT_TRUE(poller.Add(5, Poller::kReadable, ch1).ok());

  poller.Inject(5, Poller::kReadable);
  poller.Inject(7, Poller::kReadable);  // 未注册的 fd 不投递

  std::vector<Poller::Event> out;
  const auto n = poller.Wait(0, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].fd, 5);
  EXPECT_EQ(out[0].events, Poller::kReadable);
  EXPECT_EQ(out[0].channel, ch1);

  // 第二轮：事件队列已清空
  out.clear();
  const auto empty = poller.Wait(0, &out);
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty.value(), 0);
  EXPECT_TRUE(out.empty());

  (void)ch2;
}

TEST(MockPollerTest, WakeupCounts) {
  MockPoller poller;
  EXPECT_EQ(poller.wakeups(), 0);
  poller.Wakeup();
  poller.Wakeup();
  EXPECT_EQ(poller.wakeups(), 2);
}

TEST(MockPollerTest, WaitRejectsNullOut) {
  MockPoller poller;
  const auto r = poller.Wait(0, nullptr);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace netio

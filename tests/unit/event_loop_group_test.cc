#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "netio/core/event_loop_group.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

template <typename Fn>
bool WaitUntil(Fn&& fn) {
  for (int i = 0; i < 3000; ++i) {
    if (fn()) {
      return true;
    }
    std::this_thread::sleep_for(milliseconds(1));
  }
  return false;
}

TEST(EventLoopGroupTest, ZeroThreadsClampsToOne) {
  EventLoopGroup group(0);
  EXPECT_EQ(group.size(), 1u);
  ASSERT_NE(group.LoopAt(0), nullptr);
}

TEST(EventLoopGroupTest, LoopAtReturnsNullWhenOutOfRange) {
  EventLoopGroup group(2);
  EXPECT_EQ(group.size(), 2u);
  ASSERT_NE(group.LoopAt(0), nullptr);
  ASSERT_NE(group.LoopAt(1), nullptr);
  EXPECT_EQ(group.LoopAt(2), nullptr);
}

TEST(EventLoopGroupTest, StartStopJoinLifecycle) {
  EventLoopGroup group(2);
  EXPECT_FALSE(group.started());
  group.Start();
  EXPECT_TRUE(group.started());
  group.Start();  // 幂等
  EXPECT_TRUE(group.started());
  group.Stop();
  group.Join();
  EXPECT_FALSE(group.started());
}

TEST(EventLoopGroupTest, PickLoopRoundRobin) {
  EventLoopGroup group(3);
  EventLoop* const a = group.PickLoop();
  EventLoop* const b = group.PickLoop();
  EventLoop* const c = group.PickLoop();
  EventLoop* const d = group.PickLoop();
  EXPECT_NE(a, b);
  EXPECT_NE(b, c);
  EXPECT_NE(a, c);
  EXPECT_EQ(a, d);
}

TEST(EventLoopGroupTest, LoopsRunOnDistinctThreads) {
  EventLoopGroup group(2);
  group.Start();

  std::thread::id ids[2];
  std::atomic<bool> done0{false};
  std::atomic<bool> done1{false};
  ASSERT_TRUE(group.LoopAt(0)
                  ->Post([&] {
                    ids[0] = std::this_thread::get_id();
                    done0.store(true);
                  })
                  .ok());
  ASSERT_TRUE(group.LoopAt(1)
                  ->Post([&] {
                    ids[1] = std::this_thread::get_id();
                    done1.store(true);
                  })
                  .ok());

  ASSERT_TRUE(WaitUntil([&] { return done0.load() && done1.load(); }));
  EXPECT_NE(ids[0], ids[1]);
  EXPECT_NE(ids[0], std::this_thread::get_id());

  group.Stop();
  group.Join();
}

TEST(EventLoopGroupTest, RunOnAllExecutesOnEveryLoop) {
  EventLoopGroup group(3);
  group.Start();
  std::atomic<int> count{0};
  std::mutex mu;
  std::vector<std::thread::id> ids;

  const auto r = group.RunOnAll(
      [&] {
        {
          std::lock_guard<std::mutex> lock(mu);
          ids.push_back(std::this_thread::get_id());
        }
        ++count;
      },
      milliseconds(3000));
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(count.load(), 3);
  ASSERT_EQ(ids.size(), 3u);
  EXPECT_NE(ids[0], ids[1]);
  EXPECT_NE(ids[1], ids[2]);
  EXPECT_NE(ids[0], ids[2]);

  group.Stop();
  group.Join();
}

TEST(EventLoopGroupTest, RunOnAllTimesOutWhenNotStarted) {
  EventLoopGroup group(2);
  const auto r = group.RunOnAll([] {}, milliseconds(50));
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kTimeout);
}

TEST(EventLoopGroupTest, RunOnAllRejectsNull) {
  EventLoopGroup group(1);
  const auto r = group.RunOnAll(nullptr, milliseconds(10));
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace netio

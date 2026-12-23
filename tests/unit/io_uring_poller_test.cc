// T091 io_uring 就绪复用后端测试：Poller 契约测试（与 epoll 同一契约矩阵，QAS-09）+
// EventLoop 注入集成（Channel 读 / 定时器 / Post 跨线程任务 / Wakeup 跨线程阻塞唤醒）。
#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "contract/poller_contract.h"
#include "netio/base/clock.h"
#include "netio/core/channel.h"
#include "netio/core/event_loop.h"
#include "netio/core/io_uring_poller.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

void RequireSupported() {
  if (!IoUringPoller::IsSupported()) {
    GTEST_SKIP() << "io_uring unavailable on this kernel/environment";
  }
}

TEST(IoUringPollerTest, SatisfiesPollerContract) {
  RequireSupported();
  contract::RunPollerContract<IoUringPoller>();
}

TEST(IoUringPollerTest, WakeupProducesNoVisibleEventsAndDrains) {
  RequireSupported();
  IoUringPoller poller;
  ASSERT_TRUE(poller.initialized());
  poller.Wakeup();
  poller.Wakeup();
  std::vector<Poller::Event> out;
  const auto n = poller.Wait(0, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);
  EXPECT_TRUE(out.empty());

  out.clear();
  const auto n2 = poller.Wait(10, &out);
  ASSERT_TRUE(n2.ok());
  EXPECT_EQ(n2.value(), 0);
  EXPECT_TRUE(out.empty());
}

TEST(IoUringPollerTest, WaitRejectsNullOut) {
  RequireSupported();
  IoUringPoller poller;
  const auto r = poller.Wait(0, nullptr);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

// timerfd 超时路径：无注册 fd 时 Wait(timeout) 应在超时后返回 0 事件。
TEST(IoUringPollerTest, TimeoutReturnsZeroEvents) {
  RequireSupported();
  IoUringPoller poller;
  ASSERT_TRUE(poller.initialized());
  std::vector<Poller::Event> out;
  const auto begin = std::chrono::steady_clock::now();
  const auto n = poller.Wait(30, &out);
  const auto elapsed_ms =
      std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - begin).count();
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);
  EXPECT_TRUE(out.empty());
  EXPECT_GE(elapsed_ms, 20);
  EXPECT_LT(elapsed_ms, 1000);
}

// eventfd 唤醒路径：另一线程调用 Wakeup() 解除 Wait(-1) 的阻塞。
TEST(IoUringPollerTest, WakeupUnblocksInfiniteWaitFromOtherThread) {
  RequireSupported();
  IoUringPoller poller;
  ASSERT_TRUE(poller.initialized());
  std::thread waker([&poller] {
    std::this_thread::sleep_for(milliseconds(20));
    poller.Wakeup();
  });
  std::vector<Poller::Event> out;
  const auto begin = std::chrono::steady_clock::now();
  const auto n = poller.Wait(-1, &out);
  const auto elapsed_ms =
      std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - begin).count();
  waker.join();
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);
  EXPECT_TRUE(out.empty());
  EXPECT_GE(elapsed_ms, 10);
}

// EventLoop 注入：Channel 读回调、定时器到期、跨线程 Post 任务在同一后端上协同工作。
TEST(IoUringPollerTest, EventLoopIntegrationReadTimerAndPost) {
  RequireSupported();
  auto poller = std::make_unique<IoUringPoller>();
  ASSERT_TRUE(poller->initialized()) << "io_uring_setup errno=" << poller->init_errno();
  EventLoop loop(std::move(poller), &SystemClock::Instance());

  int fds[2] = {-1, -1};
  ASSERT_EQ(::pipe2(fds, O_NONBLOCK | O_CLOEXEC), 0);
  Channel ch(&loop, fds[0]);
  int reads = 0;
  ch.SetReadCallback([&] {
    char buf[16];
    while (true) {
      const ssize_t n = ::read(fds[0], buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      ++reads;
    }
  });
  ch.EnableReading();
  int timer_fired = 0;
  bool posted = false;
  ASSERT_TRUE(loop.ScheduleTimer(milliseconds(20), [&] { ++timer_fired; }).ok());
  ASSERT_TRUE(loop.Post([&] { posted = true; }).ok());
  ASSERT_EQ(::write(fds[1], "abc", 3), 3);

  for (int i = 0; i < 500 && !(reads > 0 && timer_fired > 0 && posted); ++i) {
    loop.RunOnce();
  }
  EXPECT_GT(reads, 0);
  EXPECT_EQ(timer_fired, 1);
  EXPECT_TRUE(posted);

  // 移除并关闭：Channel 析构/Remove 已从 poller 注销，不再触发读回调
  ch.Remove();
  ::close(fds[0]);
  ::close(fds[1]);
}

}  // namespace
}  // namespace netio

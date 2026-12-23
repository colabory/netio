#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mock_poller.h"
#include "netio/core/channel.h"
#include "netio/core/event_loop.h"
#include "netio/obs/trace.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

class EventLoopTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockPoller>();
    mock_ = mock.get();
    loop_ = std::make_unique<EventLoop>(std::move(mock), &clock_, 4);
  }

  FakeClock clock_;
  MockPoller* mock_ = nullptr;
  std::unique_ptr<EventLoop> loop_;
};

TEST_F(EventLoopTest, PostRunsInRunOnce) {
  int ran = 0;
  ASSERT_TRUE(loop_->Post([&] { ++ran; }).ok());
  EXPECT_EQ(loop_->PendingCount(), 1u);

  loop_->RunOnce();
  EXPECT_EQ(ran, 1);
  EXPECT_EQ(loop_->PendingCount(), 0u);
  EXPECT_EQ(loop_->iteration(), 1);
}

TEST_F(EventLoopTest, PostRejectsNullAndFullQueue) {
  EXPECT_EQ(loop_->Post(nullptr).error().code, ErrorCode::kInvalidArgument);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(loop_->Post([] {}).ok());
  }
  const auto full = loop_->Post([] {});
  ASSERT_FALSE(full.ok());
  EXPECT_EQ(full.error().code, ErrorCode::kQueueFull);
  EXPECT_EQ(loop_->PendingCount(), 4u);
}

TEST_F(EventLoopTest, PostFromOtherThreadWakesLoop) {
  std::atomic<int> ran{0};
  std::thread t([&] {
    const auto r = loop_->Post([&] { ++ran; });
    EXPECT_TRUE(r.ok());
  });
  t.join();
  EXPECT_GE(mock_->wakeups(), 1);

  loop_->RunOnce();
  EXPECT_EQ(ran.load(), 1);
}

TEST_F(EventLoopTest, ChannelEventDispatchedByRunOnce) {
  Channel ch(loop_.get(), 21);
  int reads = 0;
  ch.SetReadCallback([&] { ++reads; });
  ch.EnableReading();

  mock_->Inject(21, Poller::kReadable);
  loop_->RunOnce();
  EXPECT_EQ(reads, 1);

  ch.Remove();
}

TEST_F(EventLoopTest, TimersFireOnlyWhenDue) {
  int fired = 0;
  ASSERT_TRUE(loop_->ScheduleTimer(milliseconds(100), [&] { ++fired; }).ok());

  loop_->RunOnce();  // t = 0
  EXPECT_EQ(fired, 0);
  clock_.Advance(milliseconds(50));
  loop_->RunOnce();  // t = 50
  EXPECT_EQ(fired, 0);
  clock_.Advance(milliseconds(50));
  loop_->RunOnce();  // t = 100
  EXPECT_EQ(fired, 1);
  loop_->RunOnce();
  EXPECT_EQ(fired, 1);
}

TEST_F(EventLoopTest, CancelTimerPreventsFiring) {
  int fired = 0;
  const auto id = loop_->ScheduleTimer(milliseconds(10), [&] { ++fired; });
  ASSERT_TRUE(id.ok());
  loop_->CancelTimer(id.value());

  clock_.Advance(milliseconds(100));
  loop_->RunOnce();
  EXPECT_EQ(fired, 0);
}

TEST_F(EventLoopTest, RepeatingTimerFiresEachInterval) {
  int fired = 0;
  ASSERT_TRUE(loop_->ScheduleRepeating(milliseconds(100), [&] { ++fired; }).ok());

  clock_.Advance(milliseconds(100));
  loop_->RunOnce();
  EXPECT_EQ(fired, 1);
  clock_.Advance(milliseconds(100));
  loop_->RunOnce();
  EXPECT_EQ(fired, 2);
}

TEST_F(EventLoopTest, ScheduleRepeatingRejectsNonPositiveInterval) {
  const auto r = loop_->ScheduleRepeating(Duration::zero(), [] {});
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST_F(EventLoopTest, InLoopThreadTrueOnCreatingThread) {
  EXPECT_TRUE(loop_->InLoopThread());
}

TEST_F(EventLoopTest, SlowIterationTriggersStallCallbackAndCount) {
  int calls = 0;
  std::int64_t last_ms = 0;
  std::string last_label;
  loop_->SetStallCallback([&](std::int64_t ms, const char* label) {
    ++calls;
    last_ms = ms;
    last_label = label != nullptr ? label : "";
  });
  // 在任务中推进假时钟 120ms → 本轮迭代 elapsed > kLoopStallWarnMs(50)
  ASSERT_TRUE(loop_->Post([&] { clock_.Advance(milliseconds(120)); }).ok());
  loop_->RunOnce();
  EXPECT_EQ(calls, 1);
  EXPECT_GE(last_ms, 120);
  EXPECT_EQ(last_label, "loop_iteration");
  EXPECT_EQ(loop_->loop_stall_count(), 1u);

  // 正常迭代不触发
  loop_->RunOnce();
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(loop_->loop_stall_count(), 1u);
}

TEST_F(EventLoopTest, LoopStallProbeReportsOnlySlowSections) {
  std::vector<std::string> labels;
  loop_->SetStallCallback([&](std::int64_t /*ms*/, const char* label) {
    labels.emplace_back(label != nullptr ? label : "");
  });
  {
    LoopStallProbe probe(*loop_, "fast_section");
    clock_.Advance(milliseconds(10));
  }
  EXPECT_TRUE(labels.empty());

  {
    LoopStallProbe probe(*loop_, "slow_handler");
    clock_.Advance(milliseconds(80));  // > 50ms
  }
  ASSERT_EQ(labels.size(), 1u);
  EXPECT_EQ(labels[0], "slow_handler");
  EXPECT_EQ(loop_->loop_stall_count(), 1u);

  // 非 loop 线程调用为空操作
  std::thread t([&] { LoopStallProbe probe(*loop_, "other_thread"); });
  t.join();
  EXPECT_EQ(labels.size(), 1u);
}

TEST_F(EventLoopTest, PostCapturesTraceContextFromSubmitter) {
  const TraceContext ctx = NewTrace();
  TraceContext observed;
  TraceContext observed_without_scope;
  {
    TraceScope scope(ctx);
    ASSERT_TRUE(loop_->Post([&] { observed = TraceScope::Current(); }).ok());
  }
  ASSERT_TRUE(loop_->Post([&] { observed_without_scope = TraceScope::Current(); }).ok());
  loop_->RunOnce();
  EXPECT_EQ(observed, ctx);
  EXPECT_FALSE(observed_without_scope.valid());
}

// ---- 真实 EpollPoller 的 Run/Post/Stop ----

TEST(EventLoopEpollTest, RunPostAndStop) {
  EventLoop loop;
  std::atomic<int> ran{0};
  std::thread t([&] { loop.Run(); });

  for (int i = 0; i < 500 && !loop.running(); ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_TRUE(loop.running());
  ASSERT_TRUE(loop.Post([&] { ++ran; }).ok());

  for (int i = 0; i < 500 && ran.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  EXPECT_EQ(ran.load(), 1);

  loop.Stop();
  t.join();
  EXPECT_FALSE(loop.running());
}

TEST(EventLoopEpollTest, TimerScheduledOnLoopThreadFires) {
  EventLoop loop;
  std::atomic<int> fired{0};
  std::thread t([&] { loop.Run(); });

  for (int i = 0; i < 500 && !loop.running(); ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_TRUE(loop.Post([&] {
                    const auto r = loop.ScheduleTimer(milliseconds(5), [&] { ++fired; });
                    EXPECT_TRUE(r.ok());
                  })
                  .ok());

  for (int i = 0; i < 1000 && fired.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  EXPECT_EQ(fired.load(), 1);

  loop.Stop();
  t.join();
}

TEST(EventLoopEpollTest, SchedulingFromOtherThreadReturnsInvalidState) {
  EventLoop loop;
  std::atomic<int> code{static_cast<int>(ErrorCode::kOk)};
  std::thread t([&] {
    const auto r = loop.ScheduleTimer(milliseconds(5), [] {});
    code.store(r.ok() ? static_cast<int>(ErrorCode::kOk) : static_cast<int>(r.error().code));
  });
  t.join();
  EXPECT_EQ(code.load(), static_cast<int>(ErrorCode::kInvalidState));
}

}  // namespace
}  // namespace netio

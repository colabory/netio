#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "mock_poller.h"
#include "netio/core/event_loop.h"
#include "netio/obs/trace.h"
#include "netio/runtime/strand.h"

namespace netio {
namespace {

class StrandTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockPoller>();
    mock_ = mock.get();
    loop_ = std::make_unique<EventLoop>(std::move(mock), &clock_, 1024);
  }

  FakeClock clock_;
  MockPoller* mock_ = nullptr;
  std::unique_ptr<EventLoop> loop_;
};

TEST_F(StrandTest, PostExecutesInOrderOnRunOnce) {
  auto strand = Strand::Create(loop_.get());
  std::vector<int> order;
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(strand->Post([&, i] { order.push_back(i); }).ok());
  }
  EXPECT_EQ(strand->pending(), 5u);
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3, 4}));
  EXPECT_EQ(strand->pending(), 0u);
}

TEST_F(StrandTest, MaxBatchYieldsBetweenRunOnces) {
  auto strand = Strand::Create(loop_.get(), 2, 16);
  std::vector<int> order;
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(strand->Post([&, i] { order.push_back(i); }).ok());
  }
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{0, 1}));
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3}));
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3, 4}));
  EXPECT_EQ(strand->pending(), 0u);
}

TEST_F(StrandTest, PostFromOtherThreadIsExecutedAndWakesLoop) {
  auto strand = Strand::Create(loop_.get());
  std::vector<int> order;
  std::thread t([&] {
    for (int i = 0; i < 3; ++i) {
      const auto r = strand->Post([&, i] { order.push_back(i); });
      ASSERT_TRUE(r.ok());
    }
  });
  t.join();
  EXPECT_GE(mock_->wakeups(), 1);
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{0, 1, 2}));
}

TEST_F(StrandTest, ConcurrentProducersPreservePerProducerOrder) {
  auto strand = Strand::Create(loop_.get(), 32, 4096);
  std::mutex mu;
  std::vector<int> executed[2];
  auto producer = [&](int which) {
    for (int i = 0; i < 200; ++i) {
      const auto r = strand->Post([&, which, i] {
        std::lock_guard<std::mutex> lock(mu);
        executed[which].push_back(i);
      });
      ASSERT_TRUE(r.ok());
    }
  };
  std::thread p0(producer, 0);
  std::thread p1(producer, 1);
  p0.join();
  p1.join();

  for (int i = 0; i < 20; ++i) {
    loop_->RunOnce();
  }
  ASSERT_EQ(executed[0].size(), 200u);
  ASSERT_EQ(executed[1].size(), 200u);
  for (int i = 0; i < 200; ++i) {
    EXPECT_EQ(executed[0][static_cast<std::size_t>(i)], i);
    EXPECT_EQ(executed[1][static_cast<std::size_t>(i)], i);
  }
}

TEST_F(StrandTest, QueueFullReturnsErrorAndRecoversAfterDrain) {
  auto strand = Strand::Create(loop_.get(), 32, 2);
  ASSERT_TRUE(strand->Post([] {}).ok());
  ASSERT_TRUE(strand->Post([] {}).ok());
  const auto full = strand->Post([] {});
  ASSERT_FALSE(full.ok());
  EXPECT_EQ(full.error().code, ErrorCode::kQueueFull);
  EXPECT_EQ(strand->pending(), 2u);

  loop_->RunOnce();
  EXPECT_EQ(strand->pending(), 0u);
  EXPECT_TRUE(strand->Post([] {}).ok());
}

TEST_F(StrandTest, NullTaskRejected) {
  auto strand = Strand::Create(loop_.get());
  EXPECT_EQ(strand->Post(nullptr).error().code, ErrorCode::kInvalidArgument);
}

TEST_F(StrandTest, TaskPostingMoreTasksRunsInFifoOrder) {
  auto strand = Strand::Create(loop_.get());
  std::vector<int> order;
  ASSERT_TRUE(strand
                  ->Post([&] {
                    order.push_back(1);
                    const auto r = strand->Post([&] { order.push_back(3); });
                    ASSERT_TRUE(r.ok());
                  })
                  .ok());
  ASSERT_TRUE(strand->Post([&] { order.push_back(2); }).ok());
  loop_->RunOnce();
  loop_->RunOnce();
  EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
}

TEST_F(StrandTest, PostPropagatesTraceContextToLoopThread) {
  auto strand = Strand::Create(loop_.get());
  const TraceContext ctx = NewTrace();
  TraceContext observed;
  {
    TraceScope scope(ctx);
    ASSERT_TRUE(strand->Post([&] { observed = TraceScope::Current(); }).ok());
  }
  loop_->RunOnce();
  EXPECT_EQ(observed, ctx);
}

}  // namespace
}  // namespace netio

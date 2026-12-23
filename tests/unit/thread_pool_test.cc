#include <gtest/gtest.h>

#include <atomic>
#include <future>

#include "netio/obs/trace.h"
#include "netio/runtime/thread_pool.h"

namespace netio {
namespace {

TEST(ThreadPoolTest, ZeroArgsClampToOnes) {
  ThreadPool pool(0, 0);
  EXPECT_EQ(pool.worker_count(), 1u);
}

TEST(ThreadPoolTest, ExecutesAllSubmittedTasks) {
  ThreadPool pool(4, 1024);
  std::atomic<int> counter{0};
  for (int i = 0; i < 1000; ++i) {
    ASSERT_TRUE(pool.Submit([&] { counter.fetch_add(1); }).ok());
  }
  pool.Shutdown();
  EXPECT_EQ(counter.load(), 1000);
}

TEST(ThreadPoolTest, SubmitRejectsNullAndAfterShutdown) {
  ThreadPool pool(1);
  EXPECT_EQ(pool.Submit(nullptr).error().code, ErrorCode::kInvalidArgument);

  pool.Shutdown();
  EXPECT_TRUE(pool.shutting_down());
  EXPECT_EQ(pool.Submit([] {}).error().code, ErrorCode::kShutdownInProgress);
  pool.Shutdown();  // 幂等
}

TEST(ThreadPoolTest, QueueFullReturnsQueueFullError) {
  ThreadPool pool(1, 4);
  std::promise<void> started;
  std::promise<void> release;
  auto release_future = release.get_future();

  ASSERT_TRUE(pool.Submit([&] {
                    started.set_value();
                    release_future.wait();
                  })
                  .ok());
  started.get_future().wait();  // 唯一 worker 被占用并阻塞

  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(pool.Submit([] {}).ok());  // 填满队列（容量 4）
  }
  const auto full = pool.Submit([] {});
  ASSERT_FALSE(full.ok());
  EXPECT_EQ(full.error().code, ErrorCode::kQueueFull);
  EXPECT_EQ(pool.pending(), 4u);

  release.set_value();
  pool.Shutdown();
}

TEST(ThreadPoolTest, ShutdownDrainsQueuedTasks) {
  std::atomic<int> counter{0};
  {
    ThreadPool pool(1, 256);
    for (int i = 0; i < 100; ++i) {
      ASSERT_TRUE(pool.Submit([&] { counter.fetch_add(1); }).ok());
    }
    pool.Shutdown();  // 返回时已排空
  }
  EXPECT_EQ(counter.load(), 100);
}

TEST(ThreadPoolTest, SubmitPropagatesTraceContextToWorker) {
  ThreadPool pool(1, 16);
  const TraceContext ctx = NewTrace();
  std::promise<TraceContext> observed;
  {
    TraceScope scope(ctx);
    ASSERT_TRUE(pool.Submit([&] { observed.set_value(TraceScope::Current()); }).ok());
  }
  const TraceContext seen = observed.get_future().get();
  pool.Shutdown();
  EXPECT_EQ(seen, ctx);
}

}  // namespace
}  // namespace netio

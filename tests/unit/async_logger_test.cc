#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "netio/obs/logger.h"

namespace netio {
namespace {

class RecordingSink final : public LogSink {
 public:
  void Write(LogLevel level, std::string_view message) override {
    std::lock_guard<std::mutex> lock(mu_);
    entries_->emplace_back(std::string(LogLevelName(level)) + ":" + std::string(message));
  }
  explicit RecordingSink(std::vector<std::string>* entries) : entries_(entries) {}

 private:
  std::mutex mu_;
  std::vector<std::string>* entries_;
};

// 可阻塞的 sink：用于确定性制造队列满
class GatedSink final : public LogSink {
 public:
  void Write(LogLevel /*level*/, std::string_view message) override {
    {
      std::unique_lock<std::mutex> lock(mu_);
      entered_ = true;
      cv_.notify_all();
      cv_.wait(lock, [this] { return released_; });
    }
    std::lock_guard<std::mutex> lock(mu_);
    written_.emplace_back(message);
  }
  void WaitEntered() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return entered_; });
  }
  void Release() {
    std::lock_guard<std::mutex> lock(mu_);
    released_ = true;
    cv_.notify_all();
  }
  std::size_t written_count() {
    std::lock_guard<std::mutex> lock(mu_);
    return written_.size();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool entered_ = false;
  bool released_ = false;
  std::vector<std::string> written_;
};

TEST(AsyncLoggerTest, WritesMessagesInOrderAfterFlush) {
  std::vector<std::string> entries;
  RecordingSink sink(&entries);
  AsyncLogger logger(&sink);
  for (int i = 0; i < 100; ++i) {
    logger.Log(LogLevel::kInfo, "msg-" + std::to_string(i));
  }
  logger.Flush();
  ASSERT_EQ(entries.size(), 100u);
  EXPECT_EQ(entries.front(), "INFO:msg-0");
  EXPECT_EQ(entries.back(), "INFO:msg-99");
  for (std::size_t i = 0; i < entries.size(); ++i) {
    EXPECT_EQ(entries[i], "INFO:msg-" + std::to_string(i));
  }
}

TEST(AsyncLoggerTest, LevelFilteringAndHotUpdate) {
  std::vector<std::string> entries;
  RecordingSink sink(&entries);
  AsyncLogger::Options opt;
  opt.min_level = LogLevel::kWarn;
  AsyncLogger logger(&sink, opt);

  logger.Log(LogLevel::kInfo, "dropped-by-level");
  logger.Log(LogLevel::kDebug, "dropped-by-level");
  logger.Log(LogLevel::kWarn, "kept-warn");
  logger.Flush();
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries[0], "WARN:kept-warn");

  logger.SetMinLevel(LogLevel::kDebug);
  logger.Log(LogLevel::kDebug, "now-kept");
  logger.Flush();
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries[1], "DEBUG:now-kept");
}

TEST(AsyncLoggerTest, DropsWhenQueueFullWhileWorkerBlocked) {
  GatedSink sink;
  AsyncLogger::Options opt;
  opt.queue_capacity = 2;
  opt.batch_size = 1;
  opt.min_level = LogLevel::kDebug;
  AsyncLogger logger(&sink, opt);

  logger.Log(LogLevel::kInfo, "in-flight");  // worker 取走并阻塞在 sink 写
  sink.WaitEntered();                        // 此时 queue 为空、processing_ = true

  logger.Log(LogLevel::kInfo, "q1");
  logger.Log(LogLevel::kInfo, "q2");
  logger.Log(LogLevel::kInfo, "q3");  // 队列满 → 丢弃
  EXPECT_EQ(logger.dropped(), 1u);

  sink.Release();
  logger.Flush();
  EXPECT_EQ(sink.written_count(), 3u);  // in-flight + q1 + q2
}

TEST(AsyncLoggerTest, DestructorDrainsPendingMessages) {
  std::vector<std::string> entries;
  {
    RecordingSink sink(&entries);
    AsyncLogger logger(&sink);
    for (int i = 0; i < 50; ++i) {
      logger.Log(LogLevel::kError, "drain-" + std::to_string(i));
    }
    // 不显式 Flush：析构应排空
  }
  EXPECT_EQ(entries.size(), 50u);
}

TEST(AsyncLoggerTest, ConcurrentLoggersAndFlush) {
  class CountingSink final : public LogSink {
   public:
    explicit CountingSink(std::atomic<int>* counter) : counter_(counter) {}
    void Write(LogLevel, std::string_view) override { counter_->fetch_add(1); }

   private:
    std::atomic<int>* counter_;
  };
  std::atomic<int> count{0};
  CountingSink sink(&count);
  AsyncLogger logger(&sink);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 200; ++i) {
        logger.Log(LogLevel::kInfo, "x");
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  logger.Flush();
  EXPECT_EQ(count.load(), 800);
}

}  // namespace
}  // namespace netio

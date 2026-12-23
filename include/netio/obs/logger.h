// NetIO public API: netio/obs/logger.h (T061)
// 轻量异步日志：有界队列 + 后台刷盘线程；队列满时丢弃并计数（不阻塞热路径）。
// 级别可热更新（SetMinLevel）。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace netio {

enum class LogLevel : std::uint8_t {
  kDebug = 0,
  kInfo = 1,
  kWarn = 2,
  kError = 3,
};

const char* LogLevelName(LogLevel level) noexcept;

// 日志落地点（由使用方实现；AsyncLogger 在后台线程调用 Write）。
class LogSink {
 public:
  virtual ~LogSink() = default;
  virtual void Write(LogLevel level, std::string_view message) = 0;
};

// 便利实现：按行写 stderr。
class StderrLogSink final : public LogSink {
 public:
  void Write(LogLevel level, std::string_view message) override;
};

class AsyncLogger {
 public:
  struct Options {
    std::size_t queue_capacity = 8192;  // 有界队列容量（满则丢弃并计数）
    LogLevel min_level = LogLevel::kInfo;
    std::size_t batch_size = 64;  // 每次批量取出写盘条数
  };

  // sink 非拥有，生命周期须长于 AsyncLogger。构造即启动后台线程。
  explicit AsyncLogger(LogSink* sink, const Options& opt);
  explicit AsyncLogger(LogSink* sink);
  ~AsyncLogger();  // 排空已入队日志后停止后台线程

  AsyncLogger(const AsyncLogger&) = delete;
  AsyncLogger& operator=(const AsyncLogger&) = delete;

  // 任意线程可调用。低于 min_level 直接返回（一次原子读）；队列满丢弃并计入 dropped()。
  void Log(LogLevel level, std::string_view message);

  // 级别热更新（线程安全）。
  void SetMinLevel(LogLevel level) noexcept {
    min_level_.store(static_cast<int>(level), std::memory_order_relaxed);
  }
  LogLevel min_level() const noexcept {
    return static_cast<LogLevel>(min_level_.load(std::memory_order_relaxed));
  }

  // 阻塞直到当前已入队日志全部写出（后台线程消费完）。
  void Flush();

  std::size_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

 private:
  struct Entry {
    LogLevel level;
    std::string message;
  };

  void WorkerLoop();

  LogSink* sink_ = nullptr;
  const std::size_t capacity_;
  const std::size_t batch_size_;
  std::atomic<int> min_level_{static_cast<int>(LogLevel::kInfo)};
  std::atomic<std::size_t> dropped_{0};

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable flush_cv_;
  std::deque<Entry> queue_;
  bool stopping_ = false;
  bool processing_ = false;
  std::thread thread_;
};

}  // namespace netio

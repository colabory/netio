#include "netio/obs/logger.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace netio {

const char* LogLevelName(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::kDebug:
      return "DEBUG";
    case LogLevel::kInfo:
      return "INFO";
    case LogLevel::kWarn:
      return "WARN";
    case LogLevel::kError:
      return "ERROR";
  }
  return "LOG";
}

void StderrLogSink::Write(LogLevel level, std::string_view message) {
  std::fprintf(stderr, "[%s] %.*s\n", LogLevelName(level), static_cast<int>(message.size()),
               message.data());
}

AsyncLogger::AsyncLogger(LogSink* sink) : AsyncLogger(sink, Options{}) {}

AsyncLogger::AsyncLogger(LogSink* sink, const Options& opt)
    : sink_(sink),
      capacity_(opt.queue_capacity == 0 ? 1 : opt.queue_capacity),
      batch_size_(opt.batch_size == 0 ? 1 : opt.batch_size),
      min_level_(static_cast<int>(opt.min_level)) {
  thread_ = std::thread([this] { WorkerLoop(); });
}

AsyncLogger::~AsyncLogger() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();  // 后台线程会先排空 queue_ 再退出
  }
}

void AsyncLogger::Log(LogLevel level, std::string_view message) {
  if (static_cast<int>(level) < min_level_.load(std::memory_order_relaxed)) {
    return;
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (queue_.size() >= capacity_) {
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  queue_.push_back(Entry{level, std::string(message)});
  cv_.notify_one();
}

void AsyncLogger::Flush() {
  std::unique_lock<std::mutex> lock(mu_);
  flush_cv_.wait(lock, [this] { return queue_.empty() && !processing_; });
}

void AsyncLogger::WorkerLoop() {
  std::deque<Entry> batch;
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopping_) {
          return;  // 已排空
        }
        continue;
      }
      const std::size_t n = std::min(batch_size_, queue_.size());
      for (std::size_t i = 0; i < n; ++i) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
      processing_ = true;
    }

    for (const Entry& entry : batch) {
      if (sink_ != nullptr) {
        sink_->Write(entry.level, entry.message);
      }
    }
    batch.clear();

    {
      std::lock_guard<std::mutex> lock(mu_);
      processing_ = false;
      if (queue_.empty()) {
        flush_cv_.notify_all();
      }
    }
  }
}

}  // namespace netio

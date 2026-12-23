// NetIO public API: netio/runtime/thread_pool.h (T052)
// 业务线程池：有界任务队列、满则拒绝（kQueueFull）、关闭时排空已入队任务。
// 任务异常按进程终止处理（热路径约定不抛异常）。
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "netio/base/error.h"

namespace netio {

class MetricsRegistry;
class Gauge;
class Counter;

class ThreadPool {
 public:
  static constexpr std::size_t kDefaultQueueCapacity = 65536;

  // workers == 0 按 1 处理；queue_capacity == 0 按 1 处理。
  // metrics 非空时接线 netio_threadpool_queue_depth / netio_threadpool_rejected_total。
  explicit ThreadPool(std::size_t workers = 1, std::size_t queue_capacity = kDefaultQueueCapacity,
                      MetricsRegistry* metrics = nullptr);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // 提交任务：空任务 → kInvalidArgument；队列满 → kQueueFull；已关闭 → kShutdownInProgress。
  Result<void> Submit(std::function<void()> task);

  // 停止接收新任务 → 排空已入队任务 → 回收线程。幂等（不可并发调用）。
  void Shutdown();

  std::size_t worker_count() const noexcept { return workers_; }
  std::size_t pending() const;
  bool shutting_down() const;

 private:
  void WorkerLoop();

  const std::size_t workers_;
  const std::size_t queue_capacity_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::vector<std::thread> threads_;

  MetricsRegistry* metrics_ = nullptr;
  Gauge* queue_depth_metrics_ = nullptr;
  Counter* rejected_metrics_ = nullptr;
};

}  // namespace netio

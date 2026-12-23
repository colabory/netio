#include "netio/runtime/thread_pool.h"

#include <utility>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"
#include "netio/obs/trace.h"

namespace netio {

ThreadPool::ThreadPool(std::size_t workers, std::size_t queue_capacity, MetricsRegistry* metrics)
    : workers_(workers == 0 ? 1 : workers),
      queue_capacity_(queue_capacity == 0 ? 1 : queue_capacity),
      metrics_(metrics) {
  if (metrics_ != nullptr) {
    queue_depth_metrics_ = metrics_->RegisterGauge(metrics::kThreadPoolQueueDepth);
    rejected_metrics_ = metrics_->RegisterCounter(metrics::kThreadPoolRejectedTotal);
  }
  threads_.reserve(workers_);
  for (std::size_t i = 0; i < workers_; ++i) {
    threads_.emplace_back([this] { WorkerLoop(); });
  }
}

ThreadPool::~ThreadPool() {
  Shutdown();
}

Result<void> ThreadPool::Submit(std::function<void()> task) {
  if (!task) {
    return Error{ErrorCode::kInvalidArgument, 0, "ThreadPool::Submit null task"};
  }
  // T054：捕获提交线程的 TraceContext，在工作线程执行任务前恢复。
  const TraceContext trace = TraceScope::Current();
  if (trace.valid()) {
    auto wrapped = [fn = std::move(task), trace]() mutable {
      TraceScope scope(trace);
      fn();
    };
    task = std::move(wrapped);
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (stopping_) {
    return Error{ErrorCode::kShutdownInProgress, 0, "ThreadPool is shutting down"};
  }
  if (queue_.size() >= queue_capacity_) {
    if (rejected_metrics_ != nullptr) {
      rejected_metrics_->Inc();
    }
    return Error{ErrorCode::kQueueFull, 0, "ThreadPool queue full"};
  }
  queue_.push_back(std::move(task));
  if (queue_depth_metrics_ != nullptr) {
    queue_depth_metrics_->Set(static_cast<std::int64_t>(queue_.size()));
  }
  cv_.notify_one();
  return Result<void>();
}

void ThreadPool::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stopping_ && threads_.empty()) {
      return;
    }
    stopping_ = true;
  }
  cv_.notify_all();
  for (auto& t : threads_) {
    if (t.joinable()) {
      t.join();
    }
  }
  threads_.clear();
}

std::size_t ThreadPool::pending() const {
  std::lock_guard<std::mutex> lock(mu_);
  return queue_.size();
}

bool ThreadPool::shutting_down() const {
  std::lock_guard<std::mutex> lock(mu_);
  return stopping_;
}

void ThreadPool::WorkerLoop() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopping_) {
          return;
        }
        continue;
      }
      task = std::move(queue_.front());
      queue_.pop_front();
      if (queue_depth_metrics_ != nullptr) {
        queue_depth_metrics_->Set(static_cast<std::int64_t>(queue_.size()));
      }
    }
    if (task) {
      task();
    }
  }
}

}  // namespace netio

#include "netio/runtime/strand.h"

#include <utility>

#include "netio/core/event_loop.h"
#include "netio/obs/trace.h"

namespace netio {

std::shared_ptr<Strand> Strand::Create(EventLoop* loop, std::size_t max_batch,
                                       std::size_t queue_capacity) {
  return std::shared_ptr<Strand>(new Strand(loop, max_batch, queue_capacity));
}

Strand::Strand(EventLoop* loop, std::size_t max_batch, std::size_t queue_capacity)
    : loop_(loop),
      max_batch_(max_batch == 0 ? 1 : max_batch),
      queue_capacity_(queue_capacity == 0 ? 1 : queue_capacity) {}

Strand::~Strand() = default;

Result<void> Strand::Post(std::function<void()> task) {
  if (!task) {
    return Error{ErrorCode::kInvalidArgument, 0, "Strand::Post null task"};
  }
  if (loop_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "Strand: null loop"};
  }
  // T054：捕获提交线程的 TraceContext，在 loop 线程执行任务前恢复。
  const TraceContext trace = TraceScope::Current();
  if (trace.valid()) {
    auto wrapped = [fn = std::move(task), trace]() mutable {
      TraceScope scope(trace);
      fn();
    };
    task = std::move(wrapped);
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (queue_.size() >= queue_capacity_) {
    return Error{ErrorCode::kQueueFull, 0, "Strand queue full"};
  }
  queue_.push_back(std::move(task));
  if (!scheduled_) {
    scheduled_ = true;
    const auto r = loop_->Post([self = shared_from_this()] { self->Drain(); });
    if (!r.ok()) {
      scheduled_ = false;
      queue_.pop_back();
      return r.error();
    }
  }
  return Result<void>();
}

std::size_t Strand::pending() const {
  std::lock_guard<std::mutex> lock(mu_);
  return queue_.size();
}

void Strand::Drain() {
  std::deque<std::function<void()>> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const std::size_t n = max_batch_ < queue_.size() ? max_batch_ : queue_.size();
    for (std::size_t i = 0; i < n; ++i) {
      batch.push_back(std::move(queue_.front()));
      queue_.pop_front();
    }
  }

  for (auto& task : batch) {
    if (task) {
      task();
    }
  }

  bool rearm = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_.empty()) {
      scheduled_ = false;
    } else {
      rearm = true;  // scheduled_ 保持 true：投递下一批 Drain（让出给 loop 其他事件）
    }
  }
  if (rearm) {
    const auto r = loop_->Post([self = shared_from_this()] { self->Drain(); });
    if (!r.ok()) {
      std::lock_guard<std::mutex> lock(mu_);
      scheduled_ = false;  // 投递失败：等待下次 Post 重新拉起
    }
  }
}

}  // namespace netio

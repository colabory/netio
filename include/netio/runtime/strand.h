// NetIO public API: netio/runtime/strand.h (T053)
// 每连接串行调度器：任务在所属 EventLoop 线程按 FIFO 串行执行，每次最多处理 max_batch 个
// 后让出给 loop 的其他事件（防饥饿）。Post 可跨线程调用。
#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

#include "netio/base/error.h"

namespace netio {

class EventLoop;

class Strand : public std::enable_shared_from_this<Strand> {
 public:
  static constexpr std::size_t kDefaultMaxBatch = 32;
  static constexpr std::size_t kDefaultQueueCapacity = 65536;

  // 必须由 shared_ptr 管理（内部通过 shared_from_this 保持调度存活）。
  static std::shared_ptr<Strand> Create(EventLoop* loop, std::size_t max_batch = kDefaultMaxBatch,
                                        std::size_t queue_capacity = kDefaultQueueCapacity);

  ~Strand();

  Strand(const Strand&) = delete;
  Strand& operator=(const Strand&) = delete;

  // 线程安全：任务入队并在 loop 线程串行执行。
  // 空任务 → kInvalidArgument；队列满 → kQueueFull；loop 投递失败 → 原样返回错误且不入队。
  Result<void> Post(std::function<void()> task);

  // 队列中待执行任务数（含正在等待让出后继续执行的）。
  std::size_t pending() const;

 private:
  Strand(EventLoop* loop, std::size_t max_batch, std::size_t queue_capacity);
  void Drain();

  EventLoop* loop_;
  const std::size_t max_batch_;
  const std::size_t queue_capacity_;
  mutable std::mutex mu_;
  std::deque<std::function<void()>> queue_;
  bool scheduled_ = false;
};

}  // namespace netio

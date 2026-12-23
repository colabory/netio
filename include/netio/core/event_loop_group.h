// NetIO public API: netio/core/event_loop_group.h (T024)
// 多 EventLoop 线程组：每线程一个 loop（one loop per thread）；轮询分发；
// 支持在所有 loop 上同步执行任务（RunOnAll，带超时）。
#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "netio/base/clock.h"
#include "netio/base/error.h"
#include "netio/core/event_loop.h"

namespace netio {

class MetricsRegistry;

class EventLoopGroup {
 public:
  // num_threads == 0 时按 1 处理；metrics 非空时传给每个 EventLoop（T060）。
  explicit EventLoopGroup(std::size_t num_threads, MetricsRegistry* metrics = nullptr);
  // 析构时自动 Stop + Join。
  ~EventLoopGroup();

  EventLoopGroup(const EventLoopGroup&) = delete;
  EventLoopGroup& operator=(const EventLoopGroup&) = delete;

  // 启动 N 个线程，每个运行一个 EventLoop::Run()。幂等。
  void Start();
  // 线程安全：请求所有 loop 停止（不 join）。
  void Stop();
  // 等待所有 loop 线程退出。幂等。
  void Join();

  // 轮询分发（线程安全）。
  EventLoop* PickLoop();
  // 越界返回 nullptr。
  EventLoop* LoopAt(std::size_t index) const noexcept;

  std::size_t size() const noexcept { return loops_.size(); }
  bool started() const noexcept { return started_.load(std::memory_order_acquire); }

  // 在组内每个 loop 线程上执行 fn 并等待全部完成。
  // 超时返回 kTimeout；fn 为空返回 kInvalidArgument。
  Result<void> RunOnAll(const std::function<void()>& fn, Duration timeout);

 private:
  std::vector<std::unique_ptr<EventLoop>> loops_;
  std::vector<std::thread> threads_;
  std::atomic<std::size_t> next_{0};
  std::atomic<bool> started_{false};
};

}  // namespace netio

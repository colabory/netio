// NetIO public API: netio/core/event_loop.h (T023)
// 单线程事件循环：驱动 Poller 事件、跨线程任务投递（有界）与定时器。
// 约定：一个 EventLoop 绑定运行它的线程；IO 回调与定时器回调均在该线程执行。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "netio/base/clock.h"
#include "netio/base/error.h"
#include "netio/core/poller.h"
#include "netio/core/timer.h"

namespace netio {

class MetricsRegistry;
class Histogram;
class Counter;
class Gauge;

class EventLoop {
 public:
  static constexpr std::size_t kDefaultMaxPendingTasks = 65536;
  // 单次事件循环迭代耗时超过该阈值计为一次 stall（T060 接入指标 netio_loop_stall_total）。
  static constexpr int kLoopStallWarnMs = 50;

  // 默认：EpollPoller + SystemClock。
  EventLoop();
  // 默认后端 + 可选指标接线（T060）。
  explicit EventLoop(MetricsRegistry* metrics);
  // 可注入版本（测试/自定义后端）；metrics 非空时接线 netio_loop_latency_seconds
  // 与 netio_loop_stall_total（非拥有，生命周期须长于 EventLoop）。
  EventLoop(std::unique_ptr<Poller> poller, Clock* clock,
            std::size_t max_pending_tasks = kDefaultMaxPendingTasks,
            MetricsRegistry* metrics = nullptr);
  ~EventLoop();

  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  // 在所属线程调用；阻塞直到 Stop()。返回后本 loop 不可再次 Run。
  void Run();
  // 执行一轮：Wait → 分发事件 → 执行跨线程任务 → 执行到期定时器。便于测试与嵌入。
  void RunOnce();

  // 线程安全：请求停止并唤醒。
  void Stop();
  // 线程安全：唤醒阻塞在 Wait 的线程。
  void Wakeup();

  bool InLoopThread() const noexcept;
  bool running() const noexcept { return looping_.load(std::memory_order_acquire); }
  std::size_t PendingCount() const noexcept;

  // 线程安全：投递任务到 loop 线程。队列有界；满返回 kQueueFull；空任务返回 kInvalidArgument。
  Result<void> Post(std::function<void()> fn);

  // 仅 loop 线程调用（否则返回 kInvalidState）。
  Result<TimerId> ScheduleTimer(Duration delay, std::function<void()> cb);
  Result<TimerId> ScheduleRepeating(Duration interval, std::function<void()> cb);
  void CancelTimer(TimerId id);

  // ---- 阻塞检测（T027/T056） ----
  // 单轮迭代或探针耗时超过 kLoopStallWarnMs 时回调（告警注入点，例如转发到日志/指标）。
  using StallCallback = std::function<void(std::int64_t elapsed_ms, const char* label)>;
  void SetStallCallback(StallCallback cb);
  // 上报一次 stall：计数 + netio_loop_stall_total + 回调（RunOnce 内部与 LoopStallProbe 使用）。
  void ReportStall(std::int64_t elapsed_ms, const char* label);

  Poller* poller() noexcept { return poller_.get(); }
  const Poller* poller() const noexcept { return poller_.get(); }
  std::int64_t iteration() const noexcept { return iteration_; }
  std::size_t loop_stall_count() const noexcept { return loop_stall_count_; }
  Clock& clock() noexcept { return *clock_; }

 private:
  int ComputeTimeoutMs();
  void DoPendingFunctors();
  void RunExpiredTimers();

  std::unique_ptr<Poller> poller_;
  Clock* clock_ = nullptr;
  TimerScheduler timers_;

  std::atomic<bool> stop_{false};
  std::atomic<bool> looping_{false};

  mutable std::mutex thread_mu_;
  std::thread::id thread_id_;

  mutable std::mutex pending_mu_;
  std::deque<std::function<void()>> pending_;
  std::size_t max_pending_tasks_ = kDefaultMaxPendingTasks;

  std::int64_t iteration_ = 0;
  std::size_t loop_stall_count_ = 0;
  std::vector<Poller::Event> events_;

  MetricsRegistry* metrics_ = nullptr;
  Histogram* loop_latency_metrics_ = nullptr;
  Counter* loop_stall_metrics_ = nullptr;
  Gauge* timer_pending_metrics_ = nullptr;
  std::size_t timer_pending_last_ = 0;
  void UpdateTimerPendingGauge();

  mutable std::mutex stall_mu_;
  StallCallback stall_cb_;
};

// Debug 辅助（T027/T056）：在 loop 线程内标记一段可能阻塞的代码；
// 析构时若耗时超过 EventLoop::kLoopStallWarnMs 则上报 stall（计数 + 指标 + 回调）。
// 非 loop 线程调用时为空操作。
class LoopStallProbe {
 public:
  explicit LoopStallProbe(EventLoop& loop, const char* label = nullptr);
  ~LoopStallProbe();
  LoopStallProbe(const LoopStallProbe&) = delete;
  LoopStallProbe& operator=(const LoopStallProbe&) = delete;

 private:
  EventLoop* loop_;
  const char* label_;
  TimePoint start_;
  bool active_ = false;
};

}  // namespace netio

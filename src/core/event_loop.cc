#include "netio/core/event_loop.h"

#include <chrono>
#include <utility>

#include "netio/core/channel.h"
#include "netio/core/epoll_poller.h"
#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"
#include "netio/obs/trace.h"

namespace netio {

namespace {
constexpr auto kMaxWaitMs = 24 * 3600 * 1000;
}  // namespace

EventLoop::EventLoop() : EventLoop(std::make_unique<EpollPoller>(), &SystemClock::Instance()) {}

EventLoop::EventLoop(MetricsRegistry* metrics)
    : EventLoop(std::make_unique<EpollPoller>(), &SystemClock::Instance(), kDefaultMaxPendingTasks,
                metrics) {}

EventLoop::EventLoop(std::unique_ptr<Poller> poller, Clock* clock, std::size_t max_pending_tasks,
                     MetricsRegistry* metrics)
    : poller_(std::move(poller)),
      clock_(clock),
      timers_(clock_->Now()),
      thread_id_(std::this_thread::get_id()),
      max_pending_tasks_(max_pending_tasks),
      metrics_(metrics) {
  events_.reserve(64);
  if (metrics_ != nullptr) {
    loop_latency_metrics_ = metrics_->RegisterHistogram(metrics::kLoopLatencySeconds);
    loop_stall_metrics_ = metrics_->RegisterCounter(metrics::kLoopStallTotal);
    timer_pending_metrics_ = metrics_->RegisterGauge(metrics::kTimerPending);
    timer_pending_metrics_->Set(0);
  }
}

void EventLoop::UpdateTimerPendingGauge() {
  if (timer_pending_metrics_ == nullptr) {
    return;
  }
  const std::size_t n = timers_.size();
  if (n != timer_pending_last_) {  // 仅在变化时写原子 gauge（降低每轮热开销）
    timer_pending_last_ = n;
    timer_pending_metrics_->Set(static_cast<std::int64_t>(n));
  }
}

EventLoop::~EventLoop() = default;

void EventLoop::Run() {
  looping_.store(true, std::memory_order_release);
  while (!stop_.load(std::memory_order_acquire)) {
    RunOnce();
  }
  looping_.store(false, std::memory_order_release);
}

void EventLoop::RunOnce() {
  {
    std::lock_guard<std::mutex> lock(thread_mu_);
    thread_id_ = std::this_thread::get_id();
  }
  const TimePoint begin = clock_->Now();

  events_.clear();
  const auto wait_result = poller_->Wait(ComputeTimeoutMs(), &events_);
  if (wait_result.ok()) {
    for (const Poller::Event& ev : events_) {
      if (ev.channel != nullptr) {
        ev.channel->HandleEvent(ev.events);
      }
    }
  }

  DoPendingFunctors();
  RunExpiredTimers();
  ++iteration_;

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(clock_->Now() - begin).count();
  if (elapsed_ms > kLoopStallWarnMs) {
    ReportStall(static_cast<std::int64_t>(elapsed_ms), "loop_iteration");
  }
  if (loop_latency_metrics_ != nullptr) {
    const double seconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(clock_->Now() - begin).count();
    loop_latency_metrics_->Observe(seconds);
  }
}

void EventLoop::Stop() {
  stop_.store(true, std::memory_order_release);
  Wakeup();
}

void EventLoop::Wakeup() {
  poller_->Wakeup();
}

bool EventLoop::InLoopThread() const noexcept {
  std::lock_guard<std::mutex> lock(thread_mu_);
  return thread_id_ == std::this_thread::get_id();
}

std::size_t EventLoop::PendingCount() const noexcept {
  std::lock_guard<std::mutex> lock(pending_mu_);
  return pending_.size();
}

Result<void> EventLoop::Post(std::function<void()> fn) {
  if (!fn) {
    return Error{ErrorCode::kInvalidArgument, 0, "EventLoop::Post null task"};
  }
  // T054：自动捕获提交线程的 TraceContext，在 loop 线程执行任务前恢复。
  const TraceContext trace = TraceScope::Current();
  if (trace.valid()) {
    auto wrapped = [task = std::move(fn), trace]() mutable {
      TraceScope scope(trace);
      task();
    };
    fn = std::move(wrapped);
  }
  {
    std::lock_guard<std::mutex> lock(pending_mu_);
    if (pending_.size() >= max_pending_tasks_) {
      return Error{ErrorCode::kQueueFull, 0, "EventLoop::Post queue full"};
    }
    pending_.push_back(std::move(fn));
  }
  if (!InLoopThread()) {
    Wakeup();
  }
  return Result<void>();
}

Result<TimerId> EventLoop::ScheduleTimer(Duration delay, std::function<void()> cb) {
  if (!InLoopThread()) {
    return Error{ErrorCode::kInvalidState, 0, "ScheduleTimer must be called in loop thread"};
  }
  if (delay < Duration::zero()) {
    delay = Duration::zero();
  }
  auto r = timers_.Add(clock_->Now() + delay, Duration::zero(), std::move(cb));
  UpdateTimerPendingGauge();
  return r;
}

Result<TimerId> EventLoop::ScheduleRepeating(Duration interval, std::function<void()> cb) {
  if (!InLoopThread()) {
    return Error{ErrorCode::kInvalidState, 0, "ScheduleRepeating must be called in loop thread"};
  }
  if (interval <= Duration::zero()) {
    return Error{ErrorCode::kInvalidArgument, 0, "ScheduleRepeating interval must be > 0"};
  }
  auto r = timers_.Add(clock_->Now() + interval, interval, std::move(cb));
  UpdateTimerPendingGauge();
  return r;
}

void EventLoop::CancelTimer(TimerId id) {
  timers_.Cancel(id);
  UpdateTimerPendingGauge();
}

int EventLoop::ComputeTimeoutMs() {
  if (PendingCount() > 0) {
    return 0;
  }
  const TimePoint earliest = timers_.EarliestDeadline();
  if (earliest == TimePoint::max()) {
    return -1;  // 无限等待，直到 IO 事件或 Wakeup
  }
  const TimePoint now = clock_->Now();
  if (earliest <= now) {
    return 0;
  }
  const auto ms = std::chrono::ceil<std::chrono::milliseconds>(earliest - now).count();
  if (ms > kMaxWaitMs) {
    return static_cast<int>(kMaxWaitMs);
  }
  return static_cast<int>(ms);
}

void EventLoop::DoPendingFunctors() {
  std::deque<std::function<void()>> local;
  {
    std::lock_guard<std::mutex> lock(pending_mu_);
    local.swap(pending_);
  }
  for (auto& fn : local) {
    if (fn) {
      fn();
    }
  }
}

void EventLoop::RunExpiredTimers() {
  auto due = timers_.PopExpired(clock_->Now());
  UpdateTimerPendingGauge();
  for (auto& cb : due) {
    if (cb) {
      cb();
    }
  }
}

void EventLoop::SetStallCallback(StallCallback cb) {
  std::lock_guard<std::mutex> lock(stall_mu_);
  stall_cb_ = std::move(cb);
}

void EventLoop::ReportStall(std::int64_t elapsed_ms, const char* label) {
  ++loop_stall_count_;
  if (loop_stall_metrics_ != nullptr) {
    loop_stall_metrics_->Inc();
  }
  StallCallback cb;
  {
    std::lock_guard<std::mutex> lock(stall_mu_);
    cb = stall_cb_;
  }
  if (cb) {
    cb(elapsed_ms, label != nullptr ? label : "stall");
  }
}

LoopStallProbe::LoopStallProbe(EventLoop& loop, const char* label) : loop_(&loop), label_(label) {
  if (loop_->InLoopThread()) {
    active_ = true;
    start_ = loop_->clock().Now();
  }
}

LoopStallProbe::~LoopStallProbe() {
  if (!active_) {
    return;
  }
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(loop_->clock().Now() - start_).count();
  if (elapsed_ms > EventLoop::kLoopStallWarnMs) {
    loop_->ReportStall(static_cast<std::int64_t>(elapsed_ms), label_ != nullptr ? label_ : "probe");
  }
}

}  // namespace netio

// NetIO public contract: event_loop.h / poller.h / timer.h
// 实现时落地到 include/netio/core/
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "error.h"

namespace netio {

using SteadyClock = std::chrono::steady_clock;
using TimePoint = SteadyClock::time_point;
using Duration = SteadyClock::duration;
using TimerId = std::uint64_t;
inline constexpr TimerId kInvalidTimerId = 0;

class EventLoop;
class Channel;

// ---- Poller 抽象（可插拔传输后端） ----
class Poller {
 public:
  struct Event {
    int fd;
    std::uint32_t events;  // kReadable | kWritable | kError | kHangup
    Channel* channel;
  };
  enum EventBits : std::uint32_t {
    kReadable = 1u << 0,
    kWritable = 1u << 1,
    kError = 1u << 2,
    kHangup = 1u << 3,
  };

  virtual ~Poller() = default;
  // 以下方法仅在所属 EventLoop 线程调用。
  virtual Result<void> Add(int fd, std::uint32_t events, Channel* ch) = 0;
  virtual Result<void> Mod(int fd, std::uint32_t events, Channel* ch) = 0;
  virtual Result<void> Del(int fd) = 0;
  // 返回就绪事件数量；timeout_ms < 0 表示无限等待。
  virtual Result<int> Wait(int timeout_ms, std::vector<Event>* out) = 0;
  virtual void Wakeup() = 0;  // 通常写 eventfd
};

// ---- Channel：fd 的事件绑定 ----
class Channel {
 public:
  using Callback = std::function<void()>;

  Channel(EventLoop* loop, int fd) noexcept;
  ~Channel();  // 自动从 loop 移除

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  int fd() const noexcept;
  std::uint32_t events() const noexcept;

  void EnableReading();
  void DisableReading();
  void EnableWriting();
  void DisableWriting();
  void DisableAll();

  void SetReadCallback(Callback cb);
  void SetWriteCallback(Callback cb);
  void SetErrorCallback(Callback cb);
  void SetCloseCallback(Callback cb);

  void Tie(const std::shared_ptr<void>& owner);  // 防析构竞态

 private:
  void HandleEvent(std::uint32_t revents);  // EventLoop 调用
  friend class EventLoop;
};

// ---- EventLoop ----
class EventLoop {
 public:
  EventLoop();   // 创建 poller + eventfd
  ~EventLoop();  // 必须先 Stop 且 run() 已返回

  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  // 在拥有该 loop 的线程中调用；阻塞直到 Stop()。返回后 loop 不可再次运行。
  void Run();
  void RunOnce();       // 便于测试；返回后调用方决定是否继续
  void Stop();          // 线程安全
  void Wakeup();        // 线程安全

  bool InLoopThread() const noexcept;
  std::size_t PendingCount() const noexcept;

  // 线程安全：投递任务到 loop 线程（有界；满则返回 kQueueFull）。
  Result<void> Post(std::function<void()> fn);

  // 仅 loop 线程调用（断言）。
  Result<TimerId> ScheduleTimer(Duration delay, std::function<void()> cb);
  Result<TimerId> ScheduleRepeating(Duration interval, std::function<void()> cb);
  void CancelTimer(TimerId id);

  Poller* poller() noexcept;
  std::int64_t iteration() const noexcept;

 private:
  void HandleWakeup();
  void DoPendingFunctors();
  void RunExpiredTimers();
};

// ---- EventLoopGroup ----
class EventLoopGroup {
 public:
  explicit EventLoopGroup(std::size_t num_threads);
  ~EventLoopGroup();  // 析构前必须 Stop + Join

  void Start();
  void Stop();
  void Join();

  // 轮询 / 最少连接 分发（具体策略在实现中提供）。
  EventLoop* PickLoop();
  EventLoop* LoopAt(std::size_t index) const noexcept;
  std::size_t size() const noexcept;

  // 线程安全：所有 loop 执行完 fn 后返回。
  Result<void> RunOnAll(std::function<void()> fn, Duration timeout);
};

// ---- TimerScheduler（内部接口，供实现参考） ----
class TimerScheduler {
 public:
  explicit TimerScheduler(TimePoint now);
  Result<TimerId> Add(TimePoint deadline, Duration interval,
                      std::function<void()> cb);
  void Cancel(TimerId id);
  TimePoint EarliestDeadline() const noexcept;
  std::vector<std::function<void()>> PopExpired(TimePoint now);
};

}  // namespace netio

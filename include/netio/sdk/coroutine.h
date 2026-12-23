// NetIO public API: netio/sdk/coroutine.h (T075/T076，C++20)
// 最小协程适配层（独立 C++20 编译目标，不进入核心头）：
//   - Task<T> / Task<void>：lazy 协程类型，co_await 链接子任务；
//   - SleepFor(loop, delay)：在所属 EventLoop 上等待定时器到期；
//   - RequestAsync(session, id, msg, timeout)：等待 Session 请求-响应（含超时/同步失败）。
// 线程约定：所有 awaiter 均要求在所属 EventLoop 线程恢复（loop 线程内启动/响应），
// 因此 Task 不应跨线程 co_await；根任务须由调用方持有直到 done()。
#pragma once

#if __cplusplus < 202002L
#error "netio/sdk/coroutine.h requires C++20 (build as separate C++20 target)"
#endif

#include <chrono>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <utility>

#include "netio/base/clock.h"
#include "netio/base/error.h"
#include "netio/core/event_loop.h"
#include "netio/protocol/codec.h"
#include "netio/protocol/session.h"

namespace netio {

namespace detail {

// final_suspend 的 awaiter：恢复等待本任务的 continuation（若有），否则以 noop 结束。
struct TaskFinalAwaiter {
  bool await_ready() noexcept { return false; }
  template <typename Promise>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> self) noexcept {
    return self.promise().continuation != nullptr ? self.promise().continuation
                                                  : std::noop_coroutine();
  }
  void await_resume() noexcept {}
};

struct TaskPromiseBase {
  std::coroutine_handle<> continuation;
  std::suspend_always initial_suspend() noexcept { return {}; }
  TaskFinalAwaiter final_suspend() noexcept { return {}; }
  void unhandled_exception() { std::terminate(); }
};

}  // namespace detail

// Task<T>：可 co_await 的 lazy 协程。
template <typename T>
class Task {
 public:
  struct promise_type : detail::TaskPromiseBase {
    std::optional<T> value;
    Task get_return_object() noexcept {
      return Task(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    void return_value(T v) { value.emplace(std::move(v)); }
  };

  Task(Task&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  Task& operator=(Task&&) = delete;
  ~Task() {
    if (handle_ != nullptr) {
      handle_.destroy();
    }
  }

  // 启动根任务。调用方须保持 Task 存活直到 done() 返回 true。
  void Start() {
    if (handle_ != nullptr) {
      handle_.resume();
    }
  }
  bool done() const noexcept { return handle_ != nullptr && handle_.done(); }
  // 根任务完成后取出结果。
  T TakeResult() { return std::move(*handle_.promise().value); }

  // co_await Task<T>：挂起当前协程；本任务在 final_suspend 恢复 continuation。
  bool await_ready() const noexcept { return handle_ == nullptr || handle_.done(); }
  void await_suspend(std::coroutine_handle<> awaiter) noexcept {
    handle_.promise().continuation = awaiter;
    handle_.resume();
  }
  T await_resume() { return std::move(*handle_.promise().value); }

 private:
  explicit Task(std::coroutine_handle<promise_type> h) noexcept : handle_(h) {}
  std::coroutine_handle<promise_type> handle_;
};

template <>
class Task<void> {
 public:
  struct promise_type : detail::TaskPromiseBase {
    Task get_return_object() noexcept {
      return Task(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    void return_void() noexcept {}
  };

  Task(Task&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  Task& operator=(Task&&) = delete;
  ~Task() {
    if (handle_ != nullptr) {
      handle_.destroy();
    }
  }

  void Start() {
    if (handle_ != nullptr) {
      handle_.resume();
    }
  }
  bool done() const noexcept { return handle_ != nullptr && handle_.done(); }

  bool await_ready() const noexcept { return handle_ == nullptr || handle_.done(); }
  void await_suspend(std::coroutine_handle<> awaiter) noexcept {
    handle_.promise().continuation = awaiter;
    handle_.resume();
  }
  void await_resume() noexcept {}

 private:
  explicit Task(std::coroutine_handle<promise_type> h) noexcept : handle_(h) {}
  std::coroutine_handle<promise_type> handle_;
};

namespace detail {

// 等待 loop 定时器到期后恢复协程。必须在所属 loop 线程调度（否则 ScheduleTimer 失败不会恢复）。
class SleepAwaiter {
 public:
  SleepAwaiter(EventLoop& loop, Duration delay) : loop_(loop), delay_(delay) {}
  bool await_ready() const noexcept { return delay_ <= Duration::zero(); }
  void await_suspend(std::coroutine_handle<> handle) {
    auto resumed = std::make_shared<std::coroutine_handle<>>(handle);
    const auto r = loop_.ScheduleTimer(delay_, [resumed] {
      if (*resumed) {
        resumed->resume();
      }
    });
    (void)r;
  }
  void await_resume() noexcept {}

 private:
  EventLoop& loop_;
  Duration delay_;
};

// 等待 Session 请求-响应：响应/超时/连接失败都会恢复协程并给出 Result<MessagePtr>。
class SessionRequestAwaiter {
 public:
  SessionRequestAwaiter(Session& session, std::uint64_t request_id, MessagePtr msg,
                        std::chrono::milliseconds timeout)
      : session_(session), request_id_(request_id), msg_(std::move(msg)), timeout_(timeout) {}

  bool await_ready() const noexcept { return false; }

  // 返回 true：已挂起等待回调；false：同步失败，立即继续（await_resume 返回错误）。
  bool await_suspend(std::coroutine_handle<> handle) {
    auto resumed = std::make_shared<std::coroutine_handle<>>(handle);
    result_ = std::make_shared<std::optional<Result<MessagePtr>>>();
    const auto result = result_;
    const Error e = session_.Request(request_id_, std::move(msg_), timeout_,
                                     [resumed, result](Result<MessagePtr> r) {
                                       result->emplace(std::move(r));
                                       if (*resumed) {
                                         resumed->resume();
                                       }
                                     });
    if (!e.ok()) {
      sync_error_ = e;
      return false;
    }
    return true;
  }

  Result<MessagePtr> await_resume() {
    if (!sync_error_.ok()) {
      return Result<MessagePtr>(sync_error_);
    }
    return std::move(**result_);
  }

 private:
  Session& session_;
  std::uint64_t request_id_;
  MessagePtr msg_;
  std::chrono::milliseconds timeout_;
  Error sync_error_{};
  std::shared_ptr<std::optional<Result<MessagePtr>>> result_;
};

}  // namespace detail

// 等待 delay 后返回。
inline detail::SleepAwaiter SleepFor(EventLoop& loop, Duration delay) {
  return detail::SleepAwaiter(loop, delay);
}

// 发起 Session 请求并等待其响应（结果含超时/发送失败）。
inline detail::SessionRequestAwaiter RequestAsync(Session& session, std::uint64_t request_id,
                                                  MessagePtr msg,
                                                  std::chrono::milliseconds timeout) {
  return detail::SessionRequestAwaiter(session, request_id, std::move(msg), timeout);
}

}  // namespace netio

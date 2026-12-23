#include "netio/core/event_loop_group.h"

#include <condition_variable>
#include <mutex>

namespace netio {

EventLoopGroup::EventLoopGroup(std::size_t num_threads, MetricsRegistry* metrics) {
  if (num_threads == 0) {
    num_threads = 1;
  }
  loops_.reserve(num_threads);
  for (std::size_t i = 0; i < num_threads; ++i) {
    loops_.push_back(std::make_unique<EventLoop>(metrics));
  }
}

EventLoopGroup::~EventLoopGroup() {
  Stop();
  Join();
}

void EventLoopGroup::Start() {
  if (started_.load(std::memory_order_acquire)) {
    return;
  }
  threads_.reserve(loops_.size());
  for (auto& loop : loops_) {
    EventLoop* const raw = loop.get();
    threads_.emplace_back([raw] { raw->Run(); });
  }
  started_.store(true, std::memory_order_release);
}

void EventLoopGroup::Stop() {
  for (auto& loop : loops_) {
    loop->Stop();
  }
}

void EventLoopGroup::Join() {
  for (auto& t : threads_) {
    if (t.joinable()) {
      t.join();
    }
  }
  threads_.clear();
  started_.store(false, std::memory_order_release);
}

EventLoop* EventLoopGroup::PickLoop() {
  if (loops_.empty()) {
    return nullptr;
  }
  const std::size_t idx = next_.fetch_add(1, std::memory_order_relaxed) % loops_.size();
  return loops_[idx].get();
}

EventLoop* EventLoopGroup::LoopAt(std::size_t index) const noexcept {
  if (index >= loops_.size()) {
    return nullptr;
  }
  return loops_[index].get();
}

Result<void> EventLoopGroup::RunOnAll(const std::function<void()>& fn, Duration timeout) {
  if (!fn) {
    return Error{ErrorCode::kInvalidArgument, 0, "EventLoopGroup::RunOnAll null fn"};
  }
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    std::size_t remaining = 0;
  };
  auto state = std::make_shared<State>();
  // 必须先初始化计数再 Post：任务可能在主线程仍在 Post 其余 loop 时就已执行并递减计数。
  state->remaining = loops_.size();

  std::size_t posted = 0;
  Error post_error;
  for (auto& loop : loops_) {
    const auto r = loop->Post([state, fn] {
      fn();
      std::lock_guard<std::mutex> lock(state->mu);
      --state->remaining;
      state->cv.notify_all();
    });
    if (r.ok()) {
      ++posted;
    } else {
      std::lock_guard<std::mutex> lock(state->mu);
      --state->remaining;  // 投递失败的 loop 不会执行
      if (post_error.ok()) {
        post_error = r.error();
      }
    }
  }
  if (posted == 0) {
    return post_error.ok() ? Error{ErrorCode::kInvalidState, 0, "RunOnAll no loop"} : post_error;
  }

  std::unique_lock<std::mutex> lock(state->mu);
  const bool done = state->cv.wait_for(lock, timeout, [&] { return state->remaining == 0; });
  if (!done) {
    return Error{ErrorCode::kTimeout, 0, "EventLoopGroup::RunOnAll timeout"};
  }
  if (!post_error.ok()) {
    return post_error;
  }
  return Result<void>();
}

}  // namespace netio

#include "netio/core/timer.h"

#include <algorithm>

namespace netio {

TimerScheduler::TimerScheduler(TimePoint /*now*/) {}

void TimerScheduler::PushEntry(Entry entry) {
  heap_.push_back(std::move(entry));
  std::push_heap(heap_.begin(), heap_.end(), HeapCompare{});
}

Result<TimerId> TimerScheduler::Add(TimePoint deadline, Duration interval,
                                    std::function<void()> cb) {
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "TimerScheduler::Add null callback"};
  }
  if (interval < Duration::zero()) {
    return Error{ErrorCode::kInvalidArgument, 0, "TimerScheduler::Add negative interval"};
  }
  const TimerId id = next_id_++;
  PushEntry(Entry{deadline, id, interval, std::move(cb)});
  active_.insert(id);
  ++active_count_;
  return Result<TimerId>(id);
}

void TimerScheduler::Cancel(TimerId id) {
  if (active_.erase(id) > 0) {
    cancelled_.insert(id);
    if (active_count_ > 0) {
      --active_count_;
    }
  }
}

TimePoint TimerScheduler::EarliestDeadline() const noexcept {
  if (heap_.empty()) {
    return TimePoint::max();
  }
  return heap_.front().deadline;
}

std::vector<std::function<void()>> TimerScheduler::PopExpired(TimePoint now) {
  std::vector<std::function<void()>> due;
  while (!heap_.empty() && heap_.front().deadline <= now) {
    std::pop_heap(heap_.begin(), heap_.end(), HeapCompare{});
    Entry entry = std::move(heap_.back());
    heap_.pop_back();

    if (cancelled_.erase(entry.id) > 0) {
      continue;  // 已取消
    }

    if (entry.interval > Duration::zero()) {
      // 周期定时器：按“不漂移”重排；落后过多时重置为 now + interval，防止突发。
      TimePoint next = entry.deadline + entry.interval;
      if (next <= now) {
        next = now + entry.interval;
      }
      Entry repeat{next, entry.id, entry.interval, entry.cb};  // 拷贝回调用于重排
      PushEntry(std::move(repeat));
    } else {
      active_.erase(entry.id);
      if (active_count_ > 0) {
        --active_count_;
      }
    }
    due.push_back(std::move(entry.cb));
  }
  return due;
}

}  // namespace netio

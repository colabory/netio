// NetIO public API: netio/core/timer.h (T014)
// 最小堆定时器调度器。仅所属 EventLoop 线程访问（非线程安全）。
// 分层时间轮为后续优化（T022），本类保持同一调度语义。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "netio/base/clock.h"
#include "netio/base/error.h"

namespace netio {

using TimerId = std::uint64_t;
inline constexpr TimerId kInvalidTimerId = 0;

class TimerScheduler {
 public:
  explicit TimerScheduler(TimePoint now);

  // 添加定时器：interval == 0 为一次性；interval > 0 为周期。
  // deadline 早于当前时间时立即到期。cb 为空或 interval < 0 返回 kInvalidArgument。
  Result<TimerId> Add(TimePoint deadline, Duration interval, std::function<void()> cb);

  // 取消定时器（惰性删除，O(1)）。对已触发的 id 为空操作。
  void Cancel(TimerId id);

  // 最早到期时间；没有活跃定时器时返回 TimePoint::max()。
  // 注意：已取消但未清理的堆顶可能返回偏早时间（保守，不影响正确性）。
  TimePoint EarliestDeadline() const noexcept;

  bool empty() const noexcept { return active_count_ == 0; }
  std::size_t size() const noexcept { return active_count_; }

  // 取出所有到期回调（按 deadline 升序）；周期定时器自动重排。
  // 若周期定时器落后多个周期（如 now 远超 deadline），只触发一次并重置为 now + interval，
  // 避免定时器风暴。
  std::vector<std::function<void()>> PopExpired(TimePoint now);

 private:
  struct Entry {
    TimePoint deadline;
    TimerId id = kInvalidTimerId;
    Duration interval = Duration::zero();
    std::function<void()> cb;
  };

  // std::push_heap 生成最大堆；反转比较使堆顶为最早 deadline（同 deadline 按 id 升序）。
  struct HeapCompare {
    bool operator()(const Entry& a, const Entry& b) const noexcept {
      if (a.deadline != b.deadline) {
        return a.deadline > b.deadline;
      }
      return a.id > b.id;
    }
  };

  void PushEntry(Entry entry);

  std::vector<Entry> heap_;
  std::unordered_set<TimerId> active_;
  std::unordered_set<TimerId> cancelled_;
  TimerId next_id_ = 1;
  std::size_t active_count_ = 0;
};

}  // namespace netio

// NetIO public API: netio/core/timer_wheel.h (T022)
// 分层时间轮定时器调度器：5 层 × 64 槽（槽宽 1ms / 64ms / 4096ms / 262144ms / 16777216ms，
// 覆盖约 12.4 天）+ 最小堆兜底（近端/同毫秒/超出时间轮跨度的定时器）。
// 与 TimerScheduler（最小堆实现）保持完全一致的公开接口与调度语义：
//   - 惰性取消（O(1) 标记，级联/弹出时跳过）；
//   - 周期定时器不漂移重排，落后多个周期时重置为 now + interval（防突发）；
//   - PopExpired 按 deadline 升序返回到期回调（同 deadline 按 id 升序）。
// 仅所属 EventLoop 线程访问（非线程安全）。
// 说明：EventLoop 以 Poller::Wait 的超时参数实现“下一次到期唤醒”（等价于独立 timerfd），
//       EarliestDeadline() 返回精确下界：最小堆堆顶，或时间轮中最早非空槽窗口的起点
//       （保守偏早，最多再唤醒一次完成级联，不会晚触发）。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "netio/base/clock.h"
#include "netio/base/error.h"
#include "netio/core/timer.h"

namespace netio {

class TimerWheel {
 public:
  static constexpr std::size_t kSlots = 64;  // 每层槽数
  static constexpr std::size_t kLevels = 5;  // 层数：槽宽 64^i 毫秒

  explicit TimerWheel(TimePoint now);

  // 与 TimerScheduler 相同语义：interval == 0 为一次性；>0 为周期；deadline 早于当前时间立即到期。
  Result<TimerId> Add(TimePoint deadline, Duration interval, std::function<void()> cb);
  void Cancel(TimerId id);
  TimePoint EarliestDeadline() const noexcept;
  bool empty() const noexcept { return active_count_ == 0; }
  std::size_t size() const noexcept { return active_count_; }
  std::vector<std::function<void()>> PopExpired(TimePoint now);

 private:
  struct Entry {
    TimePoint deadline;
    TimerId id = kInvalidTimerId;
    Duration interval = Duration::zero();
    std::function<void()> cb;
  };

  // 最小堆（std::push_heap 为最大堆 → 反转比较使堆顶为最早 deadline，同 deadline 按 id 升序）。
  struct HeapCompare {
    bool operator()(const Entry& a, const Entry& b) const noexcept {
      if (a.deadline != b.deadline) {
        return a.deadline > b.deadline;
      }
      return a.id > b.id;
    }
  };

  static std::int64_t FloorMs(TimePoint tp) noexcept;
  void PushHeap(Entry entry);
  // 以 base_tick 为基准放入最合适的容器（最小堆或某一层时间轮槽）。
  void Place(Entry entry, std::int64_t base_tick);
  // 级联一层中的一个槽：把其中条目按 base_tick 重新放入下层或最小堆。
  void CascadeBucket(std::size_t level, std::size_t slot, std::int64_t base_tick);
  // 推进时间轮从 current_tick_ 到 target_tick（处理跨过的全部边界）。
  void AdvanceTo(std::int64_t target_tick);

  std::array<std::array<std::vector<Entry>, kSlots>, kLevels> wheel_;
  std::array<std::uint64_t, kLevels> slot_masks_{};  // 各层非空槽位图
  std::vector<Entry> heap_;  // 近端/同毫秒/超跨度兜底（按精确 deadline 排序）
  std::unordered_set<TimerId> active_;
  std::unordered_set<TimerId> cancelled_;
  TimerId next_id_ = 1;
  std::size_t active_count_ = 0;
  std::int64_t current_tick_ = 0;  // 毫秒刻度（自 TimePoint{} 起）
};

}  // namespace netio

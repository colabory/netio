#include "netio/core/timer_wheel.h"

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace netio {

namespace {

constexpr std::size_t kSlotShiftStep = 6;  // log2(kSlots) = 6
constexpr std::uint64_t kSlotMask = TimerWheel::kSlots - 1;

constexpr std::int64_t SpanMs(std::size_t level) noexcept {
  return std::int64_t{1} << (kSlotShiftStep * level);  // 槽宽/窗口起点步长（毫秒）
}

constexpr std::int64_t CycleMs(std::size_t level) noexcept {
  return std::int64_t{1} << (kSlotShiftStep * (level + 1));  // 整层跨度（毫秒）
}

// 该层在 current_tick 之后最近的非空窗口起点（毫秒刻度）。
// mask 非零；当前槽位对应窗口已级联（或尚未开始），跳过 bit0 后在旋转位图中取最低非空位。
std::int64_t NextWindowStart(std::uint64_t mask, std::size_t level, std::int64_t current_tick) {
  const std::size_t shift = kSlotShiftStep * level;
  const std::int64_t window = current_tick >> shift;  // 当前窗口序号（span 为 2 的幂）
  const unsigned cur_slot = static_cast<unsigned>(window) & 63U;
  const std::uint64_t rot =
      cur_slot == 0 ? mask : ((mask >> cur_slot) | (mask << (64U - cur_slot)));
  const std::uint64_t future = rot & ~std::uint64_t{1};  // bit d → 槽 (cur_slot + d) & 63
  const unsigned d = future != 0 ? static_cast<unsigned>(__builtin_ctzll(future)) : 64U;
  return (window + static_cast<std::int64_t>(d)) * SpanMs(level);
}

}  // namespace

TimerWheel::TimerWheel(TimePoint now) : current_tick_(FloorMs(now)) {}

std::int64_t TimerWheel::FloorMs(TimePoint tp) noexcept {
  return std::chrono::floor<std::chrono::milliseconds>(tp - TimePoint{}).count();
}

void TimerWheel::PushHeap(Entry entry) {
  heap_.push_back(std::move(entry));
  std::push_heap(heap_.begin(), heap_.end(), HeapCompare{});
}

void TimerWheel::Place(Entry entry, std::int64_t base_tick) {
  const std::int64_t t = FloorMs(entry.deadline);
  const std::int64_t delta = t - base_tick;
  if (delta <= 0) {
    PushHeap(std::move(entry));  // 近端/已到期/同毫秒刻度：最小堆按精确 deadline 排序
    return;
  }
  for (std::size_t level = 0; level < kLevels; ++level) {
    if (delta < CycleMs(level)) {
      const std::size_t shift = kSlotShiftStep * level;
      const std::size_t slot =
          static_cast<std::size_t>(static_cast<std::uint64_t>(t >> shift) & kSlotMask);
      wheel_[level][slot].push_back(std::move(entry));
      slot_masks_[level] |= (std::uint64_t{1} << slot);
      return;
    }
  }
  PushHeap(std::move(entry));  // 超出最大时间轮跨度（约 12.4 天）：最小堆兜底
}

void TimerWheel::CascadeBucket(std::size_t level, std::size_t slot, std::int64_t base_tick) {
  slot_masks_[level] &= ~(std::uint64_t{1} << slot);
  std::vector<Entry> entries = std::move(wheel_[level][slot]);
  wheel_[level][slot].clear();
  for (auto& e : entries) {
    Place(std::move(e), base_tick);
  }
}

void TimerWheel::AdvanceTo(std::int64_t target_tick) {
  if (target_tick <= current_tick_) {
    return;
  }
  // 事件驱动推进：直接跳到最近的非空窗口起点，只处理存在条目的边界（O(级联次数)）。
  while (current_tick_ < target_tick) {
    std::int64_t next = target_tick + 1;
    for (std::size_t level = 0; level < kLevels; ++level) {
      if (slot_masks_[level] == 0) {
        continue;
      }
      const std::int64_t cand = NextWindowStart(slot_masks_[level], level, current_tick_);
      if (cand < next) {
        next = cand;
      }
    }
    if (next > target_tick) {
      break;
    }
    // 同一 tick 可能同时是多层窗口起点：高层优先级联（新条目只会落到更低层或最小堆，
    // 且其目标窗口起点严格大于 next，不会误级联）。
    for (std::size_t idx = kLevels; idx-- > 0;) {
      const std::size_t level = idx;
      const std::int64_t span = SpanMs(level);
      if ((static_cast<std::uint64_t>(next) & static_cast<std::uint64_t>(span - 1)) != 0) {
        continue;  // 该层窗口不在 next 开始
      }
      const std::size_t shift = kSlotShiftStep * level;
      const std::size_t slot =
          static_cast<std::size_t>(static_cast<std::uint64_t>(next >> shift) & kSlotMask);
      if ((slot_masks_[level] & (std::uint64_t{1} << slot)) != 0) {
        CascadeBucket(level, slot, next);
      }
    }
    current_tick_ = next;
  }
  current_tick_ = target_tick;
}

Result<TimerId> TimerWheel::Add(TimePoint deadline, Duration interval, std::function<void()> cb) {
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "TimerWheel::Add null callback"};
  }
  if (interval < Duration::zero()) {
    return Error{ErrorCode::kInvalidArgument, 0, "TimerWheel::Add negative interval"};
  }
  const TimerId id = next_id_++;
  Entry entry{deadline, id, interval, std::move(cb)};
  active_.insert(id);
  ++active_count_;
  Place(std::move(entry), current_tick_);
  return Result<TimerId>(id);
}

void TimerWheel::Cancel(TimerId id) {
  if (active_.erase(id) > 0) {
    cancelled_.insert(id);
    if (active_count_ > 0) {
      --active_count_;
    }
  }
}

TimePoint TimerWheel::EarliestDeadline() const noexcept {
  bool any = false;
  TimePoint best = TimePoint::max();
  if (!heap_.empty()) {
    best = heap_.front().deadline;
    any = true;
  }
  for (std::size_t level = 0; level < kLevels; ++level) {
    if (slot_masks_[level] == 0) {
      continue;
    }
    const std::int64_t k = NextWindowStart(slot_masks_[level], level, current_tick_);
    const TimePoint cand = TimePoint{} + std::chrono::milliseconds(k);
    if (cand < best) {
      best = cand;
      any = true;
    }
  }
  return any ? best : TimePoint::max();
}

std::vector<std::function<void()>> TimerWheel::PopExpired(TimePoint now) {
  AdvanceTo(FloorMs(now));
  std::vector<std::function<void()>> due;
  while (!heap_.empty() && heap_.front().deadline <= now) {
    std::pop_heap(heap_.begin(), heap_.end(), HeapCompare{});
    Entry entry = std::move(heap_.back());
    heap_.pop_back();

    if (cancelled_.erase(entry.id) > 0) {
      continue;  // 已取消（惰性删除）
    }
    if (entry.interval > Duration::zero()) {
      // 周期定时器：不漂移重排；落后多周期时重置为 now + interval 防突发。
      TimePoint next = entry.deadline + entry.interval;
      if (next <= now) {
        next = now + entry.interval;
      }
      Entry repeat{next, entry.id, entry.interval, entry.cb};  // 拷贝回调用于重排
      Place(std::move(repeat), current_tick_);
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

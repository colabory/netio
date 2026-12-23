// T022/T093 定时器基准：批量插入 + 全部到期弹出的吞吐（Release）。
// 用法：bench_timer [--timers N] [--impl heap|wheel|compare] [--report out.json]
//   heap   ：TimerScheduler（最小堆，默认）
//   wheel  ：TimerWheel（5×64 分层时间轮 + 最小堆兜底，T022）
//   compare：两者依次运行并输出对比（JSON 含 heap/wheel 两组）
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "netio/core/timer.h"
#include "netio/core/timer_wheel.h"

using namespace netio;

namespace {

struct Stats {
  int timers = 0;
  std::size_t due = 0;
  double add_per_sec = 0;
  double pop_per_sec = 0;
  double total_per_sec = 0;
};

template <typename Timer>
Stats RunOne(int timers, const std::vector<TimePoint>& deadlines, const TimePoint& start_time) {
  Timer scheduler(start_time);
  const auto t0 = std::chrono::steady_clock::now();
  int noop_count = 0;
  for (int i = 0; i < timers; ++i) {
    const auto r = scheduler.Add(deadlines[static_cast<std::size_t>(i)], Duration::zero(),
                                 [&noop_count] { ++noop_count; });
    if (!r.ok()) {
      return Stats{};
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  const TimePoint pop_time = start_time + std::chrono::seconds(61);
  auto due = scheduler.PopExpired(pop_time);
  const auto t2 = std::chrono::steady_clock::now();
  const double add_sec = std::chrono::duration<double>(t1 - t0).count();
  const double pop_sec = std::chrono::duration<double>(t2 - t1).count();
  Stats st;
  st.timers = timers;
  st.due = due.size();
  st.add_per_sec = static_cast<double>(timers) / add_sec;
  st.pop_per_sec = static_cast<double>(due.size()) / pop_sec;
  st.total_per_sec = static_cast<double>(timers) / (add_sec + pop_sec);
  return st;
}

void WriteStats(std::ofstream& out, const Stats& s) {
  out << "{\n"
      << "    \"timers\": " << s.timers << ",\n"
      << "    \"due\": " << s.due << ",\n"
      << "    \"add_per_sec\": " << s.add_per_sec << ",\n"
      << "    \"pop_per_sec\": " << s.pop_per_sec << ",\n"
      << "    \"total_per_sec\": " << s.total_per_sec << "\n"
      << "  }";
}

}  // namespace

int main(int argc, char** argv) {
  int timers = 100000;
  std::string impl = "heap";
  std::string report;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--timers") == 0 && i + 1 < argc) {
      timers = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--impl") == 0 && i + 1 < argc) {
      impl = argv[++i];
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      report = argv[++i];
    }
  }
  if (timers < 1) {
    timers = 1;
  }
  if (impl != "heap" && impl != "wheel" && impl != "compare") {
    std::fprintf(stderr, "bench_timer: unknown --impl '%s' (heap|wheel|compare)\n", impl.c_str());
    return 1;
  }

  const TimePoint base{};
  const TimePoint start_time = base + std::chrono::seconds(1);

  // 确定性伪随机截止时间（[0, 60s)），避免全序/逆序最坏输入
  std::uint64_t state = 0x9E3779B97F4A7C15ULL;
  auto next_deadline = [&]() -> TimePoint {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    const auto offset_ms = static_cast<std::int64_t>((state >> 33) % 60000u);
    return start_time + std::chrono::milliseconds(offset_ms);
  };
  std::vector<TimePoint> deadlines;
  deadlines.reserve(static_cast<std::size_t>(timers));
  for (int i = 0; i < timers; ++i) {
    deadlines.push_back(next_deadline());
  }

  if (impl == "compare") {
    const Stats heap_stats = RunOne<TimerScheduler>(timers, deadlines, start_time);
    const Stats wheel_stats = RunOne<TimerWheel>(timers, deadlines, start_time);
    std::printf(
        "bench_timer: timers=%d [heap ] added=%d due=%zu add_per_sec=%.0f pop_per_sec=%.0f "
        "total_per_sec=%.0f\n",
        timers, heap_stats.timers, heap_stats.due, heap_stats.add_per_sec, heap_stats.pop_per_sec,
        heap_stats.total_per_sec);
    std::printf(
        "bench_timer: timers=%d [wheel] added=%d due=%zu add_per_sec=%.0f pop_per_sec=%.0f "
        "total_per_sec=%.0f\n",
        timers, wheel_stats.timers, wheel_stats.due, wheel_stats.add_per_sec,
        wheel_stats.pop_per_sec, wheel_stats.total_per_sec);
    if (wheel_stats.add_per_sec > 0 && heap_stats.add_per_sec > 0) {
      std::printf("bench_timer: wheel vs heap add %+.1f%% pop %+.1f%% total %+.1f%%\n",
                  (wheel_stats.add_per_sec / heap_stats.add_per_sec - 1.0) * 100.0,
                  (wheel_stats.pop_per_sec / heap_stats.pop_per_sec - 1.0) * 100.0,
                  (wheel_stats.total_per_sec / heap_stats.total_per_sec - 1.0) * 100.0);
    }
    if (!report.empty()) {
      std::ofstream out(report);
      out << "{\n  \"name\": \"bench_timer\",\n  \"impl\": \"compare\",\n  \"timers\": " << timers
          << ",\n  \"heap\": ";
      WriteStats(out, heap_stats);
      out << ",\n  \"wheel\": ";
      WriteStats(out, wheel_stats);
      out << "\n}\n";
    }
    return 0;
  }

  const Stats st = impl == "wheel" ? RunOne<TimerWheel>(timers, deadlines, start_time)
                                   : RunOne<TimerScheduler>(timers, deadlines, start_time);
  std::printf(
      "bench_timer: timers=%d added=%d due=%zu add_per_sec=%.0f pop_per_sec=%.0f "
      "total_per_sec=%.0f\n",
      timers, st.timers, st.due, st.add_per_sec, st.pop_per_sec, st.total_per_sec);
  if (!report.empty()) {
    std::ofstream out(report);
    out << "{\n  \"name\": \"bench_timer\",\n  \"impl\": \"" << impl
        << "\",\n  \"timers\": " << timers << ",\n  \"due\": " << st.due
        << ",\n  \"add_per_sec\": " << st.add_per_sec << ",\n  \"pop_per_sec\": " << st.pop_per_sec
        << ",\n  \"total_per_sec\": " << st.total_per_sec << "\n}\n";
  }
  return st.due == static_cast<std::size_t>(timers) ? 0 : 1;
}

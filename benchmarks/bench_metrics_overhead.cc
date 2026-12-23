// T063 开销 A/B 基准（QAS-07）：EventLoop 开启/关闭内置指标的迭代吞吐差 + TraceSampler 采样开销。
// 用法：bench_metrics_overhead [--iterations N] [--report out.json]
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "netio/core/event_loop.h"
#include "netio/obs/metrics.h"
#include "netio/obs/trace.h"

using namespace netio;

namespace {

double MeasureLoopIterPerSec(int iterations, EventLoop& loop, std::atomic<int>& executed) {
  for (int i = 0; i < 200; ++i) {  // 预热
    const auto r = loop.Post([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    (void)r;
    loop.RunOnce();
  }
  executed.store(0);
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < iterations; ++i) {
    const auto r = loop.Post([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    if (!r.ok()) {
      return 0.0;
    }
    loop.RunOnce();
  }
  const double sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  return static_cast<double>(iterations) / sec;
}

}  // namespace

int main(int argc, char** argv) {
  int iterations = 200000;
  std::string report;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
      iterations = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      report = argv[++i];
    }
  }
  if (iterations < 1) {
    iterations = 1;
  }

  std::atomic<int> executed{0};
  EventLoop loop_off;
  const double iter_off = MeasureLoopIterPerSec(iterations, loop_off, executed);

  MetricsRegistry registry;
  EventLoop loop_on(&registry);  // 接线 loop_latency/loop_stall/timer_pending
  const double iter_on = MeasureLoopIterPerSec(iterations, loop_on, executed);
  const double overhead_pct = iter_off > 0.0 ? (iter_off - iter_on) / iter_off * 100.0 : 0.0;

  // TraceSampler 采样决策开销（rate=0.01）
  TraceSampler sampler(0.01);
  constexpr int kSampleCalls = 1000000;
  const auto s_begin = std::chrono::steady_clock::now();
  std::uint64_t sampled = 0;
  for (int i = 0; i < kSampleCalls; ++i) {
    if (sampler.ShouldSample()) {
      ++sampled;
    }
  }
  const double s_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - s_begin).count();
  const double trace_sample_ns = s_sec * 1e9 / static_cast<double>(kSampleCalls);

  std::printf(
      "bench_metrics_overhead: iterations=%d iter_off=%.0f/s iter_on=%.0f/s overhead_pct=%.3f%% "
      "trace_sample_ns=%.2f sampled=%llu\n",
      iterations, iter_off, iter_on, overhead_pct, trace_sample_ns,
      static_cast<unsigned long long>(sampled));

  if (!report.empty()) {
    std::ofstream out(report);
    out << "{\n"
        << "  \"name\": \"bench_metrics_overhead\",\n"
        << "  \"iterations\": " << iterations << ",\n"
        << "  \"iterations_per_sec_off\": " << iter_off << ",\n"
        << "  \"iterations_per_sec_on\": " << iter_on << ",\n"
        << "  \"overhead_pct\": " << overhead_pct << ",\n"
        << "  \"trace_sample_ns\": " << trace_sample_ns << "\n"
        << "}\n";
  }
  return 0;
}

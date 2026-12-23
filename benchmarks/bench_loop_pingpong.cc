// T026 事件循环延迟基准：Post → RunOnce 执行一次空任务的往返耗时（Release）。
// 用法：bench_loop_pingpong [--iterations N] [--report out.json]
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "netio/core/event_loop.h"

using namespace netio;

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

  EventLoop loop;
  std::atomic<int> executed{0};
  // 预热
  for (int i = 0; i < 100; ++i) {
    const auto r = loop.Post([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    (void)r;
    loop.RunOnce();
  }
  executed.store(0);

  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < iterations; ++i) {
    const auto r = loop.Post([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    if (!r.ok()) {
      return 1;
    }
    loop.RunOnce();
  }
  const double elapsed_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  const double iterations_per_sec = static_cast<double>(iterations) / elapsed_sec;
  const double avg_ns = elapsed_sec * 1e9 / static_cast<double>(iterations);

  std::printf("bench_loop_pingpong: iterations=%d executed=%d iterations/sec=%.0f avg_ns=%.0f\n",
              iterations, executed.load(), iterations_per_sec, avg_ns);

  if (!report.empty()) {
    std::ofstream out(report);
    out << "{\n"
        << "  \"name\": \"bench_loop_pingpong\",\n"
        << "  \"iterations\": " << iterations << ",\n"
        << "  \"iterations_per_sec\": " << iterations_per_sec << ",\n"
        << "  \"avg_ns\": " << avg_ns << "\n"
        << "}\n";
  }
  return executed.load() == iterations ? 0 : 1;
}

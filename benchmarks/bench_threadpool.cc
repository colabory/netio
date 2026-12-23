// T058 ThreadPool 基准：提交 N 个任务并等待全部完成，输出 tasks/sec。
// 用法：bench_threadpool [--workers N] [--tasks N] [--report out.json]
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include "netio/runtime/thread_pool.h"

using namespace netio;

int main(int argc, char** argv) {
  int workers = 4;
  int tasks = 200000;
  std::string report;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
      workers = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--tasks") == 0 && i + 1 < argc) {
      tasks = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      report = argv[++i];
    }
  }
  if (workers < 1) {
    workers = 1;
  }
  if (tasks < 1) {
    tasks = 1;
  }

  ThreadPool pool(static_cast<std::size_t>(workers), 65536);
  std::atomic<std::uint64_t> counter{0};
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < tasks; ++i) {
    const auto r = pool.Submit([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
    if (!r.ok()) {
      // 队列满时短暂让出后重试
      std::this_thread::yield();
      --i;
    }
  }
  pool.Shutdown();
  const double elapsed_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  const double tasks_per_sec = static_cast<double>(counter.load()) / elapsed_sec;
  std::printf("bench_threadpool: workers=%d tasks=%llu elapsed=%.3fs tasks/sec=%.0f\n", workers,
              static_cast<unsigned long long>(counter.load()), elapsed_sec, tasks_per_sec);

  if (!report.empty()) {
    std::ofstream out(report);
    out << "{\n"
        << "  \"name\": \"bench_threadpool\",\n"
        << "  \"workers\": " << workers << ",\n"
        << "  \"tasks\": " << counter.load() << ",\n"
        << "  \"elapsed_sec\": " << elapsed_sec << ",\n"
        << "  \"tasks_per_sec\": " << tasks_per_sec << "\n"
        << "}\n";
  }
  return counter.load() == static_cast<std::uint64_t>(tasks) ? 0 : 1;
}

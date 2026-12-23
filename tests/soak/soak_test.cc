// T100/T088 浸泡测试（精简版）：多轮连接生命周期后 fd 数量回到基线、RSS 无显著增长。
#include <dirent.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

bool PumpOnce(EventLoop& loop, int ms) {
  const auto r = loop.ScheduleTimer(milliseconds(ms), [] {});
  if (!r.ok()) {
    return false;
  }
  loop.RunOnce();
  return true;
}

template <typename Fn>
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 2) {
    if (cond()) {
      return true;
    }
    if (!PumpOnce(loop, 2)) {
      return false;
    }
  }
  return cond();
}

int CountOpenFds() {
  DIR* const dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return -1;
  }
  int count = 0;
  while (::readdir(dir) != nullptr) {
    ++count;
  }
  ::closedir(dir);
  return count;
}

long ReadRssKb() {
  FILE* const f = std::fopen("/proc/self/statm", "r");
  if (f == nullptr) {
    return -1;
  }
  long total_pages = 0;
  long resident_pages = 0;
  const int matched = std::fscanf(f, "%ld %ld", &total_pages, &resident_pages);
  std::fclose(f);
  if (matched != 2) {
    return -1;
  }
  return resident_pages * static_cast<long>(::sysconf(_SC_PAGESIZE)) / 1024;
}

TEST(SoakTest, RepeatedConnectionLifecyclesLeaveNoFdOrMemoryGrowth) {
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(2)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));
                    })
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  ASSERT_TRUE(parsed.ok());

  EventLoop pump;

  auto run_round = [&](int num_conns) {
    std::vector<Socket> clients;
    clients.reserve(static_cast<std::size_t>(num_conns));
    for (int i = 0; i < num_conns; ++i) {
      auto s = Socket::CreateTcp();
      EXPECT_TRUE(s.ok());
      if (!s.ok()) {
        break;
      }
      const auto cr = s.value().Connect(parsed.value());
      EXPECT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
      clients.push_back(std::move(s.value()));
    }
    EXPECT_TRUE(
        PumpUntil(pump, [&] { return server->connection_count() == clients.size(); }, 3000));
    clients.clear();  // 客户端关闭 → 服务端感知 EOF 并关闭连接
    EXPECT_TRUE(PumpUntil(pump, [&] { return server->connection_count() == 0u; }, 3000));
  };

  // 预热（分配器/对象池/线程进入稳态）
  run_round(30);
  run_round(30);

  const int fds_baseline = CountOpenFds();
  const long rss_baseline_kb = ReadRssKb();
  ASSERT_GT(fds_baseline, 0);
  ASSERT_GT(rss_baseline_kb, 0);

  constexpr int kRounds = 15;
  constexpr int kConnsPerRound = 50;
  for (int r = 0; r < kRounds; ++r) {
    run_round(kConnsPerRound);
  }

  const int fds_final = CountOpenFds();
  const long rss_final_kb = ReadRssKb();
  const long rss_delta_kb = rss_final_kb - rss_baseline_kb;
  std::printf("soak: fds baseline=%d final=%d rss_baseline=%ldKiB rss_final=%ldKiB delta=%ldKiB\n",
              fds_baseline, fds_final, rss_baseline_kb, rss_final_kb, rss_delta_kb);

  // fd 必须严格回到基线（无泄漏的强信号）
  EXPECT_EQ(fds_final, fds_baseline);
  // RSS 允许分配器/消毒器抖动，但不应持续增长（750 次连接生命周期后 < 64MiB）
  EXPECT_LT(rss_delta_kb, 64L * 1024L);

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

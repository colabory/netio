// T088 空闲连接内存核算：启动 NetServer，建立 N 个空闲连接，测量每连接用户态内存增量（Release）。
// 用法：bench_memory [--connections N] [--spread-sources 0|1] [--report out.json]
// 说明：RSS 增量包含服务端 Connection/Pipeline/写队列 + 客户端 Socket 对象（同进程回环），
//       内核 socket 缓冲不计入；测量值为用户态近似值。
//       大规模（默认 > 16000 连接）时自动为每个客户端绑定不同回环源 IP（127.x.y.z），
//       绕过 ip_local_port_range 的单源 IP 临时端口上限（≈2.8 万），支持 10 万连接测量。
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "netio/net/socket.h"
#include "netio/sdk/net_server.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

std::int64_t ReadRssKb() {
  FILE* f = std::fopen("/proc/self/statm", "r");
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
  return static_cast<std::int64_t>(resident_pages) *
         (static_cast<std::int64_t>(::sysconf(_SC_PAGESIZE)) / 1024);
}

}  // namespace

int main(int argc, char** argv) {
  int connections = 10000;
  int spread_arg = -1;
  std::string report;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--connections") == 0 && i + 1 < argc) {
      connections = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--spread-sources") == 0 && i + 1 < argc) {
      spread_arg = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      report = argv[++i];
    }
  }
  if (connections < 1) {
    connections = 1;
  }
  const bool spread_sources = spread_arg >= 0 ? (spread_arg != 0) : connections > 16000;

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(2)
                    .SignalHandlers(false)
                    .Metrics(false)
                    .Protocol("length_field")
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));
                    })
                    .Build();
  if (!server->Start().ok()) {
    std::fprintf(stderr, "bench_memory: server start failed\n");
    return 1;
  }
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  if (!parsed.ok()) {
    std::fprintf(stderr, "bench_memory: bad listen addr\n");
    return 1;
  }

  // 预热：先建 16 条并关闭，让线程池/池化/分配器进入稳态
  {
    std::vector<Socket> warm;
    for (int i = 0; i < 16; ++i) {
      auto s = Socket::CreateTcp();
      if (s.ok()) {
        const auto cr = s.value().Connect(parsed.value());
        if (cr.ok() || cr.error().code == ErrorCode::kWouldBlock) {
          warm.push_back(std::move(s.value()));
        }
      }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (server->connection_count() < warm.size() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(milliseconds(1));
    }
    warm.clear();
    std::this_thread::sleep_for(milliseconds(100));
  }

  const std::int64_t rss_before_kb = ReadRssKb();

  std::vector<Socket> clients;
  clients.reserve(static_cast<std::size_t>(connections));
  for (int i = 0; i < connections; ++i) {
    auto s = Socket::CreateTcp();
    if (!s.ok()) {
      std::fprintf(stderr, "bench_memory: socket create failed at %d\n", i);
      return 1;
    }
    if (spread_sources) {
      // 每个客户端绑定独立回环源 IP：唯一四元组不再受单源临时端口上限约束。
      char src[32] = {};
      const int idx = i + 1;
      std::snprintf(src, sizeof(src), "127.%d.%d.%d:0", 1 + ((idx >> 16) & 0x7F), (idx >> 8) & 0xFF,
                    idx & 0xFF);
      const auto src_addr = ParseIpv4Endpoint(src);
      if (!src_addr.ok()) {
        std::fprintf(stderr, "bench_memory: bad source addr %s\n", src);
        return 1;
      }
      const auto br = s.value().Bind(src_addr.value());
      if (!br.ok()) {
        std::fprintf(stderr, "bench_memory: bind source %s failed at %d\n", src, i);
        return 1;
      }
      // 节流建连：每 64 条让服务端 accept 循环排空 backlog，避免 SYN 队列溢出导致随机丢连接。
      if ((i % 64) == 63) {
        std::this_thread::sleep_for(milliseconds(1));
      }
    }
    const auto cr = s.value().Connect(parsed.value());
    if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
      std::fprintf(stderr, "bench_memory: connect failed at %d\n", i);
      return 1;
    }
    clients.push_back(std::move(s.value()));
  }

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(connections > 20000 ? 120 : 20);
  while (server->connection_count() < static_cast<std::size_t>(connections) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(milliseconds(5));
  }
  const std::size_t accepted = server->connection_count();
  std::this_thread::sleep_for(milliseconds(100));
  const std::int64_t rss_after_kb = ReadRssKb();

  const double delta_kb = static_cast<double>(rss_after_kb - rss_before_kb);
  const double bytes_per_connection = delta_kb * 1024.0 / static_cast<double>(accepted);
  const bool meets_target = bytes_per_connection <= 4096.0;

  std::printf(
      "bench_memory: requested=%d accepted=%zu rss_before=%lldKiB rss_after=%lldKiB "
      "bytes_per_connection=%.0f meets_4kib_target=%s\n",
      connections, accepted, static_cast<long long>(rss_before_kb),
      static_cast<long long>(rss_after_kb), bytes_per_connection, meets_target ? "yes" : "no");

  if (!report.empty()) {
    std::ofstream out(report);
    out << "{\n"
        << "  \"name\": \"bench_memory\",\n"
        << "  \"connections\": " << connections << ",\n"
        << "  \"spread_sources\": " << (spread_sources ? "true" : "false") << ",\n"
        << "  \"accepted\": " << accepted << ",\n"
        << "  \"rss_before_kb\": " << rss_before_kb << ",\n"
        << "  \"rss_after_kb\": " << rss_after_kb << ",\n"
        << "  \"bytes_per_connection\": " << bytes_per_connection << "\n"
        << "}\n";
  }

  clients.clear();
  const auto shutdown_result = server->GracefulShutdown();
  (void)shutdown_result;
  return accepted == static_cast<std::size_t>(connections) ? 0 : 2;
}

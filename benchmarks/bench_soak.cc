// T095 大规模 soak：建立 N 个并发连接并保持 duration 秒，周期性采样 RSS / fd / 连接数，
// 并对连接子集做 length_field 回显探测（RTT 分位）。Release（bench 预设）。
// 另提供 --mode throughput：在 N 个并发连接上（单驱动线程 epoll + 每连接流水线窗口）
// 持续回显 duration 秒，统计吞吐（msg/s、MB/s）与错误数。
// 用法：bench_soak [--connections N] [--spread-sources 0|1] [--duration SEC]
//                  [--sample-interval SEC] [--ping-connections K] [--report out.json]
//                  [--mode soak|throughput] [--window W] [--driver-threads T]
//                  [--server-io-threads M]
// 说明：客户端与服务端同进程回环；大规模连接自动为每个客户端绑定独立回环源 IP（127.x.y.z）；
//       需要 ulimit -n ≥ 2×connections + 余量（建议 1048576）。
#include <dirent.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "netio/net/socket.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/sdk/net_server.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

struct Args {
  int connections = 100000;
  int spread_arg = -1;
  int duration_sec = 600;
  int sample_interval_sec = 30;
  int ping_connections = 16;
  int message_size = 64;
  std::string report;
  std::string mode = "soak";
  int window = 4;
  int driver_threads = 1;
  int server_io_threads = 2;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--connections") == 0 && i + 1 < argc) {
      a.connections = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--spread-sources") == 0 && i + 1 < argc) {
      a.spread_arg = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
      a.duration_sec = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--sample-interval") == 0 && i + 1 < argc) {
      a.sample_interval_sec = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--ping-connections") == 0 && i + 1 < argc) {
      a.ping_connections = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--message-size") == 0 && i + 1 < argc) {
      a.message_size = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    } else if (std::strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
      a.mode = argv[++i];
    } else if (std::strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
      a.window = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--driver-threads") == 0 && i + 1 < argc) {
      a.driver_threads = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--server-io-threads") == 0 && i + 1 < argc) {
      a.server_io_threads = std::atoi(argv[++i]);
    }
  }
  a.connections = std::max(1, a.connections);
  a.duration_sec = std::max(1, a.duration_sec);
  a.sample_interval_sec = std::max(1, a.sample_interval_sec);
  a.ping_connections = std::max(0, a.ping_connections);
  a.message_size = std::max(1, a.message_size);
  a.window = std::max(1, a.window);
  a.driver_threads = std::clamp(a.driver_threads, 1, 64);
  a.server_io_threads = std::max(1, a.server_io_threads);
  return a;
}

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

int CountOpenFds() {
  DIR* dir = ::opendir("/proc/self/fd");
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

double Percentile(std::vector<double> values, double p) {
  if (values.empty()) {
    return 0;
  }
  std::sort(values.begin(), values.end());
  const double rank = std::ceil(p * static_cast<double>(values.size()));
  std::size_t idx = rank <= 1.0 ? 0u : static_cast<std::size_t>(rank) - 1u;
  if (idx >= values.size()) {
    idx = values.size() - 1;
  }
  return values[idx];
}

struct Sample {
  double t_sec = 0;
  std::int64_t rss_kb = 0;
  int fds = 0;
  std::size_t connections = 0;
  int pings_ok = 0;
  int pings_fail = 0;
  double ping_p50_us = 0;
  double ping_p99_us = 0;
};

// 发送一帧并等待完整回显；返回 RTT（微秒），失败返回 -1。
double PingOnce(Socket& sock, const std::string& frame, std::vector<char>* rbuf) {
  const auto begin = std::chrono::steady_clock::now();
  const auto sent = sock.Send(frame.data(), frame.size());
  if (!sent.ok()) {
    return -1;
  }
  std::size_t got = 0;
  const auto deadline = begin + std::chrono::milliseconds(1000);
  while (got < frame.size()) {
    const auto r = sock.Recv(rbuf->data(), rbuf->size());
    if (r.ok()) {
      if (r.value() == 0) {
        return -1;
      }
      got += r.value();
    } else if (r.error().code != ErrorCode::kWouldBlock) {
      return -1;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      return -1;
    }
  }
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin)
      .count();
}

// --mode throughput：T 个驱动线程各持一个 epoll 泵送连接分片（每连接最多 window 帧在途）。
struct ThroughputResult {
  std::uint64_t echoes = 0;
  std::uint64_t live = 0;
  std::uint64_t send_errors = 0;
  std::uint64_t recv_errors = 0;
};

ThroughputResult RunThroughputPhase(std::vector<Socket>& clients, const std::string& frame,
                                    std::size_t window, std::chrono::steady_clock::time_point end,
                                    std::vector<epoll_event>* events,
                                    std::vector<std::uint64_t>* sent,
                                    std::vector<std::uint64_t>* recv_bytes,
                                    std::vector<char>* closed, std::size_t begin,
                                    std::size_t end_i) {
  const int epfd = ::epoll_create1(EPOLL_CLOEXEC);
  ThroughputResult res;
  if (epfd < 0) {
    return res;
  }
  const std::size_t n = end_i;
  const std::size_t frame_size = frame.size();
  for (std::size_t i = begin; i < n; ++i) {
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u32 = static_cast<std::uint32_t>(i);
    ::epoll_ctl(epfd, EPOLL_CTL_ADD, clients[i].fd(), &ev);
  }
  std::vector<char> rbuf(64 * 1024);
  while (std::chrono::steady_clock::now() < end) {
    for (std::size_t i = begin; i < n; ++i) {
      if ((*closed)[i] != 0) {
        continue;
      }
      const std::uint64_t recv_frames = (*recv_bytes)[i] / frame_size;
      while ((*sent)[i] < recv_frames + window) {
        const auto s = clients[i].Send(frame.data(), frame_size);
        if (s.ok() && s.value() == frame_size) {
          ++(*sent)[i];
        } else if (!s.ok() && s.error().code == ErrorCode::kWouldBlock) {
          break;
        } else {
          (*closed)[i] = 1;
          ++res.send_errors;
          break;
        }
      }
    }
    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                            end - std::chrono::steady_clock::now())
                            .count();
    const int timeout_ms = remain <= 0 ? 0 : static_cast<int>(std::min<std::int64_t>(remain, 10));
    const int ready =
        ::epoll_wait(epfd, events->data(), static_cast<int>(events->size()), timeout_ms);
    for (int k = 0; k < ready; ++k) {
      const std::size_t idx = (*events)[static_cast<std::size_t>(k)].data.u32;
      for (;;) {
        const auto r = clients[idx].Recv(rbuf.data(), rbuf.size());
        if (r.ok()) {
          if (r.value() == 0) {
            (*closed)[idx] = 1;
            ++res.recv_errors;
            break;
          }
          (*recv_bytes)[idx] += r.value();
        } else if (r.error().code == ErrorCode::kWouldBlock) {
          break;
        } else {
          (*closed)[idx] = 1;
          ++res.recv_errors;
          break;
        }
      }
    }
  }
  ::close(epfd);
  for (std::size_t i = begin; i < n; ++i) {
    res.echoes += (*recv_bytes)[i] / frame_size;
    if ((*closed)[i] == 0) {
      ++res.live;
    }
  }
  return res;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  const bool spread_sources =
      args.spread_arg >= 0 ? (args.spread_arg != 0) : args.connections > 16000;

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(static_cast<std::size_t>(args.server_io_threads))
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
    std::fprintf(stderr, "bench_soak: server start failed\n");
    return 1;
  }
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  if (!parsed.ok()) {
    std::fprintf(stderr, "bench_soak: bad listen addr\n");
    return 1;
  }

  // 预热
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

  std::vector<Socket> clients;
  clients.reserve(static_cast<std::size_t>(args.connections));
  const auto connect_begin = std::chrono::steady_clock::now();
  for (int i = 0; i < args.connections; ++i) {
    auto s = Socket::CreateTcp();
    if (!s.ok()) {
      std::fprintf(stderr, "bench_soak: socket create failed at %d\n", i);
      return 1;
    }
    if (spread_sources) {
      char src[32] = {};
      const int idx = i + 1;
      std::snprintf(src, sizeof(src), "127.%d.%d.%d:0", 1 + ((idx >> 16) & 0x7F), (idx >> 8) & 0xFF,
                    idx & 0xFF);
      const auto src_addr = ParseIpv4Endpoint(src);
      if (!src_addr.ok()) {
        std::fprintf(stderr, "bench_soak: bad source addr %s\n", src);
        return 1;
      }
      const auto br = s.value().Bind(src_addr.value());
      if (!br.ok()) {
        std::fprintf(stderr, "bench_soak: bind source %s failed at %d\n", src, i);
        return 1;
      }
      if ((i % 64) == 63) {
        std::this_thread::sleep_for(milliseconds(1));
      }
    }
    const auto cr = s.value().Connect(parsed.value());
    if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
      std::fprintf(stderr, "bench_soak: connect failed at %d\n", i);
      return 1;
    }
    clients.push_back(std::move(s.value()));
  }
  const auto connect_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(args.connections > 20000 ? 120 : 20);
  while (server->connection_count() < static_cast<std::size_t>(args.connections) &&
         std::chrono::steady_clock::now() < connect_deadline) {
    std::this_thread::sleep_for(milliseconds(5));
  }
  const std::size_t accepted = server->connection_count();
  const double connect_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - connect_begin).count();
  std::this_thread::sleep_for(milliseconds(200));
  std::printf("bench_soak: requested=%d accepted=%zu connect_sec=%.1f spread_sources=%d\n",
              args.connections, accepted, connect_sec, spread_sources ? 1 : 0);
  std::fflush(stdout);
  if (accepted != static_cast<std::size_t>(args.connections)) {
    std::fprintf(stderr, "bench_soak: not all connections accepted (%zu/%d)\n", accepted,
                 args.connections);
    return 2;
  }

  // 回显探测帧（length_field 编码）
  LengthFieldCodec codec;
  auto encoder = codec.NewEncoder();
  std::string frame;
  const std::string payload(static_cast<std::size_t>(args.message_size), 's');
  if (!encoder->Encode(ByteMessage(payload), &frame).ok()) {
    std::fprintf(stderr, "bench_soak: encode failed\n");
    return 1;
  }
  if (args.mode == "throughput") {
    const std::size_t driver_threads = static_cast<std::size_t>(args.driver_threads);
    const std::size_t nconn = clients.size();
    std::vector<std::thread> threads;
    std::vector<ThroughputResult> parts(driver_threads);
    auto run_phase = [&](std::chrono::steady_clock::time_point end) -> ThroughputResult {
      struct DriverState {
        std::vector<std::uint64_t> sent;
        std::vector<std::uint64_t> recv_bytes;
        std::vector<char> closed;
        std::vector<epoll_event> events;
      };
      std::vector<DriverState> states(driver_threads);
      for (std::size_t t = 0; t < driver_threads; ++t) {
        states[t].sent.assign(nconn, 0);
        states[t].recv_bytes.assign(nconn, 0);
        states[t].closed.assign(nconn, 0);
        states[t].events.resize(4096);
      }
      threads.clear();
      for (std::size_t t = 0; t < driver_threads; ++t) {
        const std::size_t b = (nconn * t) / driver_threads;
        const std::size_t e = (nconn * (t + 1)) / driver_threads;
        threads.emplace_back([&, t, b, e] {
          parts[t] = RunThroughputPhase(clients, frame, static_cast<std::size_t>(args.window), end,
                                        &states[t].events, &states[t].sent, &states[t].recv_bytes,
                                        &states[t].closed, b, e);
        });
      }
      for (auto& th : threads) {
        th.join();
      }
      ThroughputResult sum;
      for (const auto& p : parts) {
        sum.echoes += p.echoes;
        sum.live += p.live;
        sum.send_errors += p.send_errors;
        sum.recv_errors += p.recv_errors;
      }
      return sum;
    };
    const auto warmup_end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    const auto warm = run_phase(warmup_end);
    std::printf("bench_soak: warmup_echoes=%llu live=%llu driver_threads=%d\n",
                static_cast<unsigned long long>(warm.echoes),
                static_cast<unsigned long long>(warm.live), args.driver_threads);
    std::fflush(stdout);
    const std::uint64_t base_echoes = warm.echoes;
    const auto measure_begin = std::chrono::steady_clock::now();
    const auto measure_end = measure_begin + std::chrono::seconds(args.duration_sec);
    const auto measured = run_phase(measure_end);
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - measure_begin).count();
    const std::uint64_t echoes = measured.echoes >= base_echoes ? measured.echoes - base_echoes : 0;
    const double msg_per_sec = elapsed > 0 ? static_cast<double>(echoes) / elapsed : 0.0;
    const double mb_per_sec =
        msg_per_sec * static_cast<double>(args.message_size) / (1024.0 * 1024.0);
    const std::int64_t rss_kb = ReadRssKb();
    const int fds = CountOpenFds();
    const bool ok = measured.live == accepted && measured.send_errors == 0 &&
                    measured.recv_errors == 0 && echoes > 0;
    std::printf(
        "bench_soak: DONE mode=throughput connections=%zu live=%llu window=%d driver_threads=%d "
        "elapsed=%.1fs echoes=%llu msg/s=%.0f MB/s=%.1f send_errors=%llu recv_errors=%llu "
        "rss=%lldKiB fds=%d\n",
        accepted, static_cast<unsigned long long>(measured.live), args.window, args.driver_threads,
        elapsed, static_cast<unsigned long long>(echoes), msg_per_sec, mb_per_sec,
        static_cast<unsigned long long>(measured.send_errors),
        static_cast<unsigned long long>(measured.recv_errors), static_cast<long long>(rss_kb), fds);
    if (!args.report.empty()) {
      std::ofstream out(args.report);
      out << "{\n  \"name\": \"bench_soak_throughput\",\n  \"mode\": \"throughput\",\n"
          << "  \"connections\": " << args.connections << ",\n  \"accepted\": " << accepted
          << ",\n  \"spread_sources\": " << (spread_sources ? "true" : "false")
          << ",\n  \"message_size\": " << args.message_size << ",\n  \"window\": " << args.window
          << ",\n  \"driver_threads\": " << args.driver_threads
          << ",\n  \"server_io_threads\": " << args.server_io_threads
          << ",\n  \"duration_sec\": " << args.duration_sec << ",\n  \"elapsed_sec\": " << elapsed
          << ",\n  \"echoes\": " << echoes << ",\n  \"msg_per_sec\": " << msg_per_sec
          << ",\n  \"mb_per_sec\": " << mb_per_sec << ",\n  \"live\": " << measured.live
          << ",\n  \"send_errors\": " << measured.send_errors
          << ",\n  \"recv_errors\": " << measured.recv_errors << ",\n  \"rss_kb\": " << rss_kb
          << ",\n  \"fds\": " << fds << ",\n  \"ok\": " << (ok ? "true" : "false") << "\n}\n";
    }
    clients.clear();
    const auto sr = server->GracefulShutdown();
    (void)sr;
    return ok ? 0 : 2;
  }

  std::vector<std::size_t> ping_indices;
  if (args.ping_connections > 0) {
    const std::size_t k =
        std::min<std::size_t>(static_cast<std::size_t>(args.ping_connections), clients.size());
    for (std::size_t i = 0; i < k; ++i) {
      ping_indices.push_back((i * clients.size()) / k);
    }
  }
  std::vector<char> rbuf(64 * 1024);

  std::vector<Sample> samples;
  std::vector<double> all_latencies;
  const auto soak_begin = std::chrono::steady_clock::now();
  const auto soak_end = soak_begin + std::chrono::seconds(args.duration_sec);
  for (int step = 0;; ++step) {
    const auto target = soak_begin + std::chrono::seconds(step * args.sample_interval_sec);
    const auto now = std::chrono::steady_clock::now();
    if (now < target) {
      std::this_thread::sleep_until(target);
    }
    Sample s;
    s.t_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - soak_begin).count();
    std::vector<double> lat;
    lat.reserve(ping_indices.size());
    for (const std::size_t idx : ping_indices) {
      const double us = PingOnce(clients[idx], frame, &rbuf);
      if (us >= 0) {
        ++s.pings_ok;
        lat.push_back(us);
        all_latencies.push_back(us);
      } else {
        ++s.pings_fail;
      }
    }
    s.ping_p50_us = Percentile(lat, 0.50);
    s.ping_p99_us = Percentile(lat, 0.99);
    s.rss_kb = ReadRssKb();
    s.fds = CountOpenFds();
    s.connections = server->connection_count();
    samples.push_back(s);
    std::printf(
        "bench_soak: t=%5.0fs connections=%zu rss=%lldKiB fds=%d pings_ok=%d pings_fail=%d "
        "p50=%.0fus p99=%.0fus\n",
        s.t_sec, s.connections, static_cast<long long>(s.rss_kb), s.fds, s.pings_ok, s.pings_fail,
        s.ping_p50_us, s.ping_p99_us);
    std::fflush(stdout);
    if (std::chrono::steady_clock::now() >= soak_end) {
      break;
    }
  }

  const Sample& first = samples.front();
  const Sample& last = samples.back();
  bool stable = true;
  for (const auto& s : samples) {
    if (s.connections < accepted || s.pings_fail > 0) {
      stable = false;
    }
  }
  const std::int64_t rss_growth_kb = last.rss_kb - first.rss_kb;
  const int fd_growth = last.fds - first.fds;
  const double overall_p50 = Percentile(all_latencies, 0.50);
  const double overall_p99 = Percentile(all_latencies, 0.99);
  std::printf(
      "bench_soak: DONE duration=%.1fs connections=%zu stable=%d rss_growth=%lldKiB "
      "fd_growth=%d pings_total=%zu p50=%.0fus p99=%.0fus\n",
      last.t_sec, last.connections, stable ? 1 : 0, static_cast<long long>(rss_growth_kb),
      fd_growth, all_latencies.size(), overall_p50, overall_p99);

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n  \"name\": \"bench_soak\",\n  \"connections\": " << args.connections
        << ",\n  \"accepted\": " << accepted
        << ",\n  \"spread_sources\": " << (spread_sources ? "true" : "false")
        << ",\n  \"duration_sec\": " << args.duration_sec
        << ",\n  \"sample_interval_sec\": " << args.sample_interval_sec
        << ",\n  \"connect_sec\": " << connect_sec
        << ",\n  \"stable\": " << (stable ? "true" : "false")
        << ",\n  \"rss_growth_kb\": " << rss_growth_kb << ",\n  \"fd_growth\": " << fd_growth
        << ",\n  \"pings_total\": " << all_latencies.size()
        << ",\n  \"ping_p50_us\": " << overall_p50 << ",\n  \"ping_p99_us\": " << overall_p99
        << ",\n  \"samples\": [\n";
    for (std::size_t i = 0; i < samples.size(); ++i) {
      const auto& s = samples[i];
      out << "    {\"t_sec\": " << s.t_sec << ", \"connections\": " << s.connections
          << ", \"rss_kb\": " << s.rss_kb << ", \"fds\": " << s.fds
          << ", \"pings_ok\": " << s.pings_ok << ", \"pings_fail\": " << s.pings_fail
          << ", \"ping_p50_us\": " << s.ping_p50_us << ", \"ping_p99_us\": " << s.ping_p99_us << "}"
          << (i + 1 < samples.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
  }

  clients.clear();
  const auto sr = server->GracefulShutdown();
  (void)sr;
  return stable ? 0 : 2;
}

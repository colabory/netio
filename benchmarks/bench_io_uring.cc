// T091 epoll vs io_uring 后端对比基准（Release，Linux）：
//   pingpong ：空 loop 迭代（Post → RunOnce）吞吐；
//   echo     ：同一 EventLoop 内两条 TCP Connection 回显（64B 帧滑动窗口）。
// 用法：bench_io_uring [--iterations N] [--duration SEC] [--window W] [--frame-size S] [--report
// out.json]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "netio/base/clock.h"
#include "netio/core/epoll_poller.h"
#include "netio/core/event_loop.h"
#include "netio/core/io_uring_poller.h"
#include "netio/core/poller.h"
#include "netio/net/connection.h"
#include "netio/net/socket.h"
#include "netio/net/tcp_transport.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

struct Args {
  int iterations = 200000;
  int duration_sec = 2;
  int frame_size = 64;
  int window = 64;
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
      a.iterations = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
      a.duration_sec = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--frame-size") == 0 && i + 1 < argc) {
      a.frame_size = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
      a.window = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    }
  }
  if (a.iterations < 1) {
    a.iterations = 1;
  }
  if (a.duration_sec < 1) {
    a.duration_sec = 1;
  }
  if (a.frame_size < 1) {
    a.frame_size = 1;
  }
  if (a.window < 1) {
    a.window = 1;
  }
  return a;
}

struct BackendStat {
  std::string name;
  bool available = false;
  double pingpong_iters_per_sec = 0;
  double pingpong_avg_ns = 0;
  double echo_msgs_per_sec = 0;
  double echo_mb_per_sec = 0;
  long long echo_frames = 0;
};

std::unique_ptr<Poller> MakeBackendPoller(const std::string& backend) {
  if (backend == "io_uring") {
    auto p = std::make_unique<IoUringPoller>();
    if (!p->initialized()) {
      return nullptr;
    }
    return p;
  }
  return std::make_unique<EpollPoller>();
}

Result<std::pair<Socket, Socket>> MakeConnectedTcpPair() {
  auto listener = Socket::CreateTcp();
  if (!listener.ok()) {
    return listener.error();
  }
  Socket& l = listener.value();
  (void)l.SetReuseAddr(true);
  const auto addr = ParseIpv4Endpoint("127.0.0.1:0");
  if (!addr.ok()) {
    return addr.error();
  }
  auto r = l.Bind(addr.value());
  if (!r.ok()) {
    return r.error();
  }
  r = l.Listen(16);
  if (!r.ok()) {
    return r.error();
  }
  const auto local = l.LocalAddr();
  if (!local.ok()) {
    return local.error();
  }
  auto client = Socket::CreateTcp();
  if (!client.ok()) {
    return client.error();
  }
  const auto cr = client.value().Connect(local.value());
  if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
    return cr.error();
  }
  for (int i = 0; i < 200000; ++i) {
    auto accepted = l.Accept();
    if (accepted.ok()) {
      return Result<std::pair<Socket, Socket>>(
          std::pair<Socket, Socket>(std::move(client.value()), std::move(accepted.value())));
    }
    if (accepted.error().code != ErrorCode::kWouldBlock) {
      return accepted.error();
    }
    std::this_thread::yield();
  }
  return Error{ErrorCode::kTimeout, 0, "MakeConnectedTcpPair: accept timeout"};
}

void PumpOnce(EventLoop& loop) {
  const auto r = loop.ScheduleTimer(milliseconds(0), [] {});
  if (r.ok()) {
    loop.RunOnce();
  }
}

BackendStat RunBackend(const std::string& backend, const Args& args) {
  BackendStat stat;
  stat.name = backend;
  if (backend == "io_uring" && !IoUringPoller::IsSupported()) {
    return stat;
  }
  {
    auto poller = MakeBackendPoller(backend);
    if (poller == nullptr) {
      return stat;
    }
    stat.available = true;
    EventLoop loop(std::move(poller), &SystemClock::Instance());
    for (int i = 0; i < 100; ++i) {
      (void)loop.Post([] {});
      loop.RunOnce();
    }
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < args.iterations; ++i) {
      const auto r = loop.Post([] {});
      if (!r.ok()) {
        return stat;
      }
      loop.RunOnce();
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    stat.pingpong_iters_per_sec = static_cast<double>(args.iterations) / elapsed;
    stat.pingpong_avg_ns = elapsed * 1e9 / static_cast<double>(args.iterations);
  }
  {
    auto poller = MakeBackendPoller(backend);
    EventLoop loop(std::move(poller), &SystemClock::Instance());
    auto pair = MakeConnectedTcpPair();
    if (!pair.ok()) {
      return stat;
    }
    auto server_conn = Connection::Create(
        &loop, std::make_unique<TcpTransport>(&loop, std::move(pair.value().second)));
    auto client_conn = Connection::Create(
        &loop, std::make_unique<TcpTransport>(&loop, std::move(pair.value().first)));
    std::uint64_t bytes_echoed = 0;
    server_conn->SetReadCallback([&](Connection* conn, BufferView data) {
      const auto e = conn->Send(data);
      (void)e;
    });
    client_conn->SetReadCallback([&](Connection*, BufferView data) {
      bytes_echoed += static_cast<std::uint64_t>(data.size());
    });
    const std::string frame(static_cast<std::size_t>(args.frame_size), 'e');
    std::uint64_t frames_sent = 0;
    const auto begin = std::chrono::steady_clock::now();
    const auto end = begin + std::chrono::seconds(args.duration_sec);
    while (std::chrono::steady_clock::now() < end) {
      const std::uint64_t frames_back = bytes_echoed / frame.size();
      while (frames_sent < frames_back + static_cast<std::uint64_t>(args.window)) {
        const auto r = client_conn->Send(BufferView(frame));
        if (!r.ok() || r.value().status == SendResult::Status::kRejected) {
          break;
        }
        ++frames_sent;
      }
      PumpOnce(loop);
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    const std::uint64_t frames_echoed = bytes_echoed / frame.size();
    stat.echo_frames = static_cast<long long>(frames_echoed);
    stat.echo_msgs_per_sec = static_cast<double>(frames_echoed) / elapsed;
    stat.echo_mb_per_sec =
        static_cast<double>(frames_echoed * frame.size()) / elapsed / (1024.0 * 1024.0);
    client_conn->Close();
    server_conn->Close();
    PumpOnce(loop);
  }
  return stat;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  const BackendStat epoll_stat = RunBackend("epoll", args);
  const BackendStat uring_stat = RunBackend("io_uring", args);

  auto print_stat = [](const BackendStat& s) {
    if (!s.available) {
      std::printf("bench_io_uring: [%s] unavailable\n", s.name.c_str());
      return;
    }
    std::printf(
        "bench_io_uring: [%s] pingpong=%.0f iter/s (%.0f ns) echo=%.0f msgs/s (%.2f MB/s, "
        "frames=%lld)\n",
        s.name.c_str(), s.pingpong_iters_per_sec, s.pingpong_avg_ns, s.echo_msgs_per_sec,
        s.echo_mb_per_sec, s.echo_frames);
  };
  print_stat(epoll_stat);
  print_stat(uring_stat);
  if (epoll_stat.available && uring_stat.available) {
    const double pp_gain =
        (uring_stat.pingpong_iters_per_sec / epoll_stat.pingpong_iters_per_sec - 1.0) * 100.0;
    const double echo_gain =
        (uring_stat.echo_msgs_per_sec / epoll_stat.echo_msgs_per_sec - 1.0) * 100.0;
    std::printf("bench_io_uring: io_uring vs epoll: pingpong %+.1f%% echo %+.1f%%\n", pp_gain,
                echo_gain);
  }

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n  \"name\": \"bench_io_uring\",\n  \"frame_size\": " << args.frame_size
        << ",\n  \"window\": " << args.window << ",\n";
    auto write_stat = [&out](const BackendStat& s, const char* indent, bool last) {
      out << indent << "\"" << s.name << "\": {\n"
          << indent << "  \"available\": " << (s.available ? "true" : "false") << ",\n"
          << indent << "  \"pingpong_iters_per_sec\": " << s.pingpong_iters_per_sec << ",\n"
          << indent << "  \"pingpong_avg_ns\": " << s.pingpong_avg_ns << ",\n"
          << indent << "  \"echo_msgs_per_sec\": " << s.echo_msgs_per_sec << ",\n"
          << indent << "  \"echo_mb_per_sec\": " << s.echo_mb_per_sec << ",\n"
          << indent << "  \"echo_frames\": " << s.echo_frames << "\n"
          << indent << "}" << (last ? "" : ",") << "\n";
    };
    out << "  \"backends\": {\n";
    write_stat(epoll_stat, "    ", false);
    write_stat(uring_stat, "    ", true);
    out << "  }\n}\n";
  }
  return 0;
}

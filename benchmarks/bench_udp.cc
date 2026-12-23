// UDP 吞吐基准（Release）：
//   --mode echo ：UdpServerGroup 统一 Handler 回显（BufferMessage/BufferPool 载荷路径），
//                 原始 UDP 客户端滑动窗口往返吞吐（datagrams/s）。
//   --mode batch：UdpEndpoint::SendBatch（sendmmsg 批量发送）吞吐。
// 用法：bench_udp [--mode echo|batch] [--size S] [--duration SEC] [--window W] [--report out.json]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/memory/buffer.h"
#include "netio/net/socket.h"
#include "netio/net/udp_endpoint.h"
#include "netio/protocol/codec.h"
#include "netio/sdk/udp_server.h"

using namespace netio;

namespace {

struct Args {
  std::string mode = "echo";
  int size = 64;
  int duration_sec = 2;
  int window = 64;
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
      a.mode = argv[++i];
    } else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
      a.size = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
      a.duration_sec = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
      a.window = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    }
  }
  if (a.size < 1 || a.size > 65000) {
    a.size = 64;
  }
  if (a.duration_sec < 1) {
    a.duration_sec = 1;
  }
  if (a.window < 1) {
    a.window = 1;
  }
  return a;
}

int RunEcho(const Args& args, double* datagrams_per_sec, double* mb_per_sec,
            std::uint64_t* sent_total, std::uint64_t* recv_total) {
  UdpServerGroup group("127.0.0.1:0", /*io_threads=*/1);
  const auto started = group.Start([](RequestContext& ctx, MessagePtr msg) -> Error {
    auto* b = dynamic_cast<BufferMessage*>(msg.get());
    if (b == nullptr) {
      return Error{};
    }
    Buffer out;
    const auto view = b->payload();
    if (!out.Reserve(view.size()).ok()) {
      return Error{ErrorCode::kResourceExhausted, 0, "reserve failed"};
    }
    if (!view.empty()) {
      std::memcpy(out.WriteBegin(), view.data(), view.size());
      out.Commit(view.size());
    }
    return ctx.Reply(std::make_unique<BufferMessage>(std::move(out)));
  });
  if (!started.ok()) {
    std::fprintf(stderr, "bench_udp: server start failed\n");
    return 1;
  }
  const auto server_addr = ParseIpv4Endpoint(group.local_addr());
  auto client = Socket::CreateUdp();
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  if (!server_addr.ok() || !client.ok() || !any.ok()) {
    std::fprintf(stderr, "bench_udp: setup failed\n");
    return 1;
  }
  if (!client.value().Bind(any.value()).ok()) {
    std::fprintf(stderr, "bench_udp: client bind failed\n");
    return 1;
  }

  const std::string payload(static_cast<std::size_t>(args.size), 'u');
  std::vector<char> rbuf(65536);
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  long long outstanding = 0;
  const auto begin = std::chrono::steady_clock::now();
  const auto end = begin + std::chrono::seconds(args.duration_sec);
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= end) {
      break;
    }
    while (outstanding < args.window) {
      const auto r = client.value().SendTo(server_addr.value(), payload.data(), payload.size());
      if (!r.ok()) {
        break;  // WouldBlock：接收缓冲满，先收包
      }
      ++sent;
      ++outstanding;
    }
    for (;;) {
      const auto r = client.value().RecvFrom(rbuf.data(), rbuf.size());
      if (!r.ok()) {
        break;
      }
      ++received;
      if (outstanding > 0) {
        --outstanding;
      }
    }
  }
  // 收尾：读取剩余回包（至多 ~50ms）
  const auto drain_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
  while (std::chrono::steady_clock::now() < drain_end) {
    bool any_recv = false;
    for (;;) {
      const auto r = client.value().RecvFrom(rbuf.data(), rbuf.size());
      if (!r.ok()) {
        break;
      }
      ++received;
      any_recv = true;
    }
    if (!any_recv) {
      break;
    }
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  *sent_total = sent;
  *recv_total = received;
  *datagrams_per_sec = static_cast<double>(received) / elapsed;
  *mb_per_sec =
      static_cast<double>(received) * static_cast<double>(args.size) / elapsed / (1024.0 * 1024.0);
  client.value().Close();
  group.Stop();
  return 0;
}

int RunBatch(const Args& args, double* datagrams_per_sec, double* mb_per_sec,
             std::uint64_t* sent_total, std::uint64_t* recv_total) {
  EventLoop loop;
  UdpEndpoint sender(&loop, "127.0.0.1:0");
  const auto started = sender.Start([](const sockaddr_in&, BufferView) {});
  if (!started.ok()) {
    std::fprintf(stderr, "bench_udp: endpoint start failed\n");
    return 1;
  }
  // 接收端：原始 UDP socket（周期性 drain 防止内核缓冲溢出）
  auto receiver = Socket::CreateUdp();
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  if (!receiver.ok() || !any.ok()) {
    std::fprintf(stderr, "bench_udp: receiver setup failed\n");
    return 1;
  }
  if (!receiver.value().Bind(any.value()).ok()) {
    std::fprintf(stderr, "bench_udp: receiver bind failed\n");
    return 1;
  }
  const auto recv_addr = receiver.value().LocalAddr();
  if (!recv_addr.ok()) {
    return 1;
  }
  const std::string payload(static_cast<std::size_t>(args.size), 'd');
  constexpr std::size_t kBatch = 64;
  std::vector<sockaddr_in> peers(kBatch, recv_addr.value());
  std::vector<BufferView> views(kBatch, BufferView(payload.data(), payload.size()));
  std::vector<char> rbuf(65536);
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t batch_calls = 0;
  const auto begin = std::chrono::steady_clock::now();
  const auto end = begin + std::chrono::seconds(args.duration_sec);
  while (std::chrono::steady_clock::now() < end) {
    const auto r = sender.SendBatch(peers.data(), views.data(), kBatch);
    if (r.ok()) {
      sent += r.value();
      ++batch_calls;
    }
    // 读取接收端（至多若干轮，避免读端成为瓶颈）
    for (int i = 0; i < 64; ++i) {
      const auto rr = receiver.value().RecvFrom(rbuf.data(), rbuf.size());
      if (!rr.ok()) {
        break;
      }
      ++received;
    }
  }
  // 收尾 drain
  for (int i = 0; i < 100000; ++i) {
    const auto rr = receiver.value().RecvFrom(rbuf.data(), rbuf.size());
    if (!rr.ok()) {
      break;
    }
    ++received;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  *sent_total = sent;
  *recv_total = received;
  *datagrams_per_sec = static_cast<double>(sent) / elapsed;
  *mb_per_sec =
      static_cast<double>(sent) * static_cast<double>(args.size) / elapsed / (1024.0 * 1024.0);
  sender.Stop();
  receiver.value().Close();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  double dps = 0;
  double mbps = 0;
  std::uint64_t sent = 0;
  std::uint64_t recv = 0;
  const bool echo = args.mode != "batch";
  const int rc =
      echo ? RunEcho(args, &dps, &mbps, &sent, &recv) : RunBatch(args, &dps, &mbps, &sent, &recv);
  if (rc != 0) {
    return rc;
  }
  std::printf(
      "bench_udp: mode=%s size=%d window=%d sent=%llu received=%llu datagrams/s=%.0f MB/s=%.2f\n",
      echo ? "echo" : "batch", args.size, args.window, static_cast<unsigned long long>(sent),
      static_cast<unsigned long long>(recv), dps, mbps);
  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n"
        << "  \"name\": \"bench_udp\",\n"
        << "  \"mode\": \"" << (echo ? "echo" : "batch") << "\",\n"
        << "  \"size\": " << args.size << ",\n"
        << "  \"window\": " << args.window << ",\n"
        << "  \"sent\": " << sent << ",\n"
        << "  \"received\": " << recv << ",\n"
        << "  \"datagrams_per_sec\": " << dps << ",\n"
        << "  \"mb_per_sec\": " << mbps << "\n"
        << "}\n";
  }
  return 0;
}

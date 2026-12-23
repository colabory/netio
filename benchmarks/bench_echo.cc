// T050 回显吞吐基准（自包含，无第三方依赖；Release/bench 预设下运行）。
// 用法：bench_echo [--connections N] [--message-size S] [--duration SEC] [--report out.json]
//                 [--latency 1]（单连接顺序请求-响应，输出 P50/P99/P999 RTT）
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/sdk/net_server.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

struct Args {
  int connections = 16;
  int message_size = 64;
  int duration_sec = 3;
  bool metrics = false;  // --metrics 1：开启服务端内置指标（QAS-07 A/B）
  bool latency = false;  // --latency 1：顺序请求-响应延迟分布（P50/P99/P999）
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--connections") == 0 && i + 1 < argc) {
      a.connections = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--message-size") == 0 && i + 1 < argc) {
      a.message_size = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
      a.duration_sec = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--metrics") == 0 && i + 1 < argc) {
      a.metrics = std::atoi(argv[++i]) != 0;
    } else if (std::strcmp(argv[i], "--latency") == 0 && i + 1 < argc) {
      a.latency = std::atoi(argv[++i]) != 0;
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    }
  }
  if (a.connections < 1) {
    a.connections = 1;
  }
  if (a.message_size < 1) {
    a.message_size = 1;
  }
  if (a.duration_sec < 1) {
    a.duration_sec = 1;
  }
  return a;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(2)
                    .SignalHandlers(false)
                    .Metrics(args.metrics)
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
    std::fprintf(stderr, "bench_echo: server start failed\n");
    return 1;
  }
  const auto parsed = ParseIpv4Endpoint(server->listen_addr());
  if (!parsed.ok()) {
    std::fprintf(stderr, "bench_echo: bad listen addr\n");
    return 1;
  }

  // 客户端连接（非阻塞 connect + 轮询等待完成）
  std::vector<Socket> clients;
  clients.reserve(static_cast<std::size_t>(args.connections));
  for (int i = 0; i < args.connections; ++i) {
    auto sock = Socket::CreateTcp();
    if (!sock.ok()) {
      std::fprintf(stderr, "bench_echo: socket create failed\n");
      return 1;
    }
    const auto cr = sock.value().Connect(parsed.value());
    if (!cr.ok() && cr.error().code != ErrorCode::kWouldBlock) {
      std::fprintf(stderr, "bench_echo: connect failed\n");
      return 1;
    }
    clients.push_back(std::move(sock.value()));
  }
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
      bool all_ok = true;
      for (auto& c : clients) {
        const auto e = c.GetSocketError();
        if (!e.ok() || e.value() != 0) {
          all_ok = false;
          break;
        }
      }
      if (all_ok) {
        break;
      }
      if (std::chrono::steady_clock::now() > deadline) {
        std::fprintf(stderr, "bench_echo: connect timeout\n");
        return 1;
      }
      std::this_thread::sleep_for(milliseconds(1));
    }
  }

  // 预编码一帧（length_field 默认配置）
  LengthFieldCodec codec;
  auto encoder = codec.NewEncoder();
  const std::string payload(static_cast<std::size_t>(args.message_size), 'x');
  std::string frame;
  if (!encoder->Encode(ByteMessage(payload), &frame).ok()) {
    std::fprintf(stderr, "bench_echo: encode failed\n");
    return 1;
  }

  std::vector<char> rbuf(64 * 1024);

  // --latency：单连接顺序请求-响应，记录 RTT 样本并输出分位数分布（T050 剩余）。
  if (args.latency) {
    for (std::size_t i = 1; i < clients.size(); ++i) {
      clients[i].Close();
    }
    clients.resize(1);
    Socket& c = clients[0];
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(args.duration_sec) * 50000 + 16);
    const auto lbegin = std::chrono::steady_clock::now();
    const auto lend = lbegin + std::chrono::seconds(args.duration_sec);
    bool aborted = false;
    for (;;) {
      const auto t0 = std::chrono::steady_clock::now();
      if (t0 >= lend) {
        break;
      }
      const auto s = c.Send(frame.data(), frame.size());
      if (!s.ok()) {
        if (s.error().code == ErrorCode::kWouldBlock) {
          continue;
        }
        aborted = true;
        break;
      }
      std::size_t got = 0;
      while (got < frame.size()) {
        const auto r = c.Recv(rbuf.data(), rbuf.size());
        if (r.ok()) {
          if (r.value() == 0) {
            aborted = true;
            break;
          }
          got += r.value();
        } else if (r.error().code != ErrorCode::kWouldBlock) {
          aborted = true;
          break;
        }
        if (std::chrono::steady_clock::now() > lend + std::chrono::seconds(5)) {
          aborted = true;
          break;
        }
      }
      if (aborted) {
        break;
      }
      const auto t1 = std::chrono::steady_clock::now();
      samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    if (samples.empty()) {
      std::fprintf(stderr, "bench_echo: latency mode collected no samples\n");
      for (auto& cl : clients) {
        cl.Close();
      }
      const auto sr = server->GracefulShutdown();
      (void)sr;
      return 1;
    }
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&samples](double p) {
      const double rank = std::ceil(p * static_cast<double>(samples.size()));
      std::size_t idx = rank <= 1.0 ? 0u : static_cast<std::size_t>(rank) - 1u;
      if (idx >= samples.size()) {
        idx = samples.size() - 1;
      }
      return samples[idx];
    };
    const double p50 = percentile(0.50);
    const double p99 = percentile(0.99);
    const double p999 = percentile(0.999);
    double sum = 0;
    for (const double v : samples) {
      sum += v;
    }
    const double avg = sum / static_cast<double>(samples.size());
    const double elapsed_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - lbegin).count();
    const double req_per_sec = static_cast<double>(samples.size()) / elapsed_sec;
    std::printf(
        "bench_echo: latency=1 message=%d samples=%zu elapsed=%.2fs avg_ns=%.0f p50_ns=%.0f "
        "p99_ns=%.0f p999_ns=%.0f req/s=%.0f\n",
        args.message_size, samples.size(), elapsed_sec, avg, p50, p99, p999, req_per_sec);
    if (!args.report.empty()) {
      std::ofstream out(args.report);
      out << "{\n"
          << "  \"name\": \"bench_echo_latency\",\n"
          << "  \"message_size\": " << args.message_size << ",\n"
          << "  \"samples\": " << samples.size() << ",\n"
          << "  \"elapsed_sec\": " << elapsed_sec << ",\n"
          << "  \"avg_ns\": " << avg << ",\n"
          << "  \"p50_ns\": " << p50 << ",\n"
          << "  \"p99_ns\": " << p99 << ",\n"
          << "  \"p999_ns\": " << p999 << ",\n"
          << "  \"req_per_sec\": " << req_per_sec << "\n"
          << "}\n";
    }
    for (auto& cl : clients) {
      cl.Close();
    }
    const auto sr = server->GracefulShutdown();
    (void)sr;
    return aborted ? 1 : 0;
  }

  std::uint64_t bytes_received = 0;
  const auto begin = std::chrono::steady_clock::now();
  const auto end = begin + std::chrono::seconds(args.duration_sec);
  auto last_progress = begin;
  for (;;) {
    // 发送
    for (auto& c : clients) {
      const auto s = c.Send(frame.data(), frame.size());
      (void)s;  // WouldBlock 时下一轮重试
    }
    // 接收回显
    for (auto& c : clients) {
      for (;;) {
        const auto r = c.Recv(rbuf.data(), rbuf.size());
        if (!r.ok() || r.value() == 0) {
          break;
        }
        bytes_received += r.value();
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= end) {
      break;
    }
    if (now - last_progress > milliseconds(50)) {
      std::this_thread::sleep_for(milliseconds(1));
      last_progress = now;
    }
  }
  const double elapsed_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  const std::uint64_t frames_echoed = bytes_received / frame.size();
  const double msgs_per_sec = static_cast<double>(frames_echoed) / elapsed_sec;
  const double mb_per_sec =
      static_cast<double>(frames_echoed * frame.size()) / elapsed_sec / (1024.0 * 1024.0);

  std::printf(
      "bench_echo: connections=%d message=%d metrics=%d elapsed=%.2fs msgs=%llu "
      "msgs/sec=%.0f MB/sec=%.2f\n",
      args.connections, args.message_size, args.metrics ? 1 : 0, elapsed_sec,
      static_cast<unsigned long long>(frames_echoed), msgs_per_sec, mb_per_sec);

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n"
        << "  \"name\": \"bench_echo\",\n"
        << "  \"connections\": " << args.connections << ",\n"
        << "  \"message_size\": " << args.message_size << ",\n"
        << "  \"metrics\": " << (args.metrics ? "true" : "false") << ",\n"
        << "  \"elapsed_sec\": " << elapsed_sec << ",\n"
        << "  \"msgs_echoed\": " << frames_echoed << ",\n"
        << "  \"msgs_per_sec\": " << msgs_per_sec << ",\n"
        << "  \"mb_per_sec\": " << mb_per_sec << "\n"
        << "}\n";
  }

  for (auto& c : clients) {
    c.Close();
  }
  const auto shutdown_result = server->GracefulShutdown();
  (void)shutdown_result;
  return 0;
}

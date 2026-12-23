// T094 背压策略基准：WriteQueue 四策略（Reject/DropOldest/Throttle/CloseSlow）参数对比 +
// Connection 级慢读者行为对比（回环 TCP，对端不读）。
// 用法：bench_backpressure [--frames N] [--frame-size S] [--high-watermark B] [--low-watermark B]
//                         [--drain-every K] [--drain-bytes B] [--conn-frames N] [--report out.json]
#include <algorithm>
#include <array>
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

#include "netio/core/event_loop.h"
#include "netio/net/connection.h"
#include "netio/net/socket.h"
#include "netio/net/tcp_transport.h"
#include "netio/net/write_queue.h"
#include "netio/obs/metrics.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

struct Args {
  int frames = 200000;
  int frame_size = 4096;
  std::size_t high_watermark = 1u << 20;
  std::size_t low_watermark = 256u << 10;
  int drain_every = 64;
  std::size_t drain_bytes = 64u << 10;
  int conn_frames = 4096;
  int close_slow_ms = 50;
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
      a.frames = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--frame-size") == 0 && i + 1 < argc) {
      a.frame_size = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--high-watermark") == 0 && i + 1 < argc) {
      a.high_watermark = static_cast<std::size_t>(std::atoll(argv[++i]));
    } else if (std::strcmp(argv[i], "--low-watermark") == 0 && i + 1 < argc) {
      a.low_watermark = static_cast<std::size_t>(std::atoll(argv[++i]));
    } else if (std::strcmp(argv[i], "--drain-every") == 0 && i + 1 < argc) {
      a.drain_every = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--drain-bytes") == 0 && i + 1 < argc) {
      a.drain_bytes = static_cast<std::size_t>(std::atoll(argv[++i]));
    } else if (std::strcmp(argv[i], "--conn-frames") == 0 && i + 1 < argc) {
      a.conn_frames = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--close-slow-ms") == 0 && i + 1 < argc) {
      a.close_slow_ms = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    }
  }
  if (a.frames < 1) {
    a.frames = 1;
  }
  if (a.frame_size < 1) {
    a.frame_size = 1;
  }
  if (a.drain_every < 1) {
    a.drain_every = 1;
  }
  if (a.conn_frames < 1) {
    a.conn_frames = 1;
  }
  if (a.close_slow_ms < 1) {
    a.close_slow_ms = 1;
  }
  return a;
}

const char* PolicyLabel(BackpressurePolicy p) noexcept {
  switch (p) {
    case BackpressurePolicy::kReject:
      return "reject";
    case BackpressurePolicy::kDropOldest:
      return "drop_oldest";
    case BackpressurePolicy::kThrottle:
      return "throttle";
    case BackpressurePolicy::kCloseSlow:
      return "close_slow";
  }
  return "unknown";
}

const char* CloseReasonLabel(CloseReason r) noexcept {
  switch (r) {
    case CloseReason::kPeerClosed:
      return "peer_closed";
    case CloseReason::kLocalClose:
      return "local_close";
    case CloseReason::kError:
      return "error";
    case CloseReason::kIdleTimeout:
      return "idle_timeout";
    case CloseReason::kConnectTimeout:
      return "connect_timeout";
    case CloseReason::kSlowClient:
      return "slow_client";
    case CloseReason::kDecodeError:
      return "decode_error";
    case CloseReason::kFrameTooLarge:
      return "frame_too_large";
    case CloseReason::kBackpressureReject:
      return "backpressure_reject";
    case CloseReason::kShutdown:
      return "shutdown";
    case CloseReason::kServerStop:
      return "server_stop";
    case CloseReason::kResourceExhausted:
      return "resource_exhausted";
  }
  return "unknown";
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
  for (int i = 0; i < 2000; ++i) {
    auto accepted = l.Accept();
    if (accepted.ok()) {
      return Result<std::pair<Socket, Socket>>(
          std::pair<Socket, Socket>(std::move(client.value()), std::move(accepted.value())));
    }
    if (accepted.error().code != ErrorCode::kWouldBlock) {
      return accepted.error();
    }
    std::this_thread::sleep_for(milliseconds(1));
  }
  return Error{ErrorCode::kTimeout, 0, "MakeConnectedTcpPair: accept timeout"};
}

void PumpOnce(EventLoop& loop, int ms) {
  const auto r = loop.ScheduleTimer(milliseconds(ms), [] {});
  if (r.ok()) {
    loop.RunOnce();
  }
}

// ---- Part A：WriteQueue 策略对比 ----
struct QueueStat {
  std::string name;
  long long frames = 0;
  long long accepted = 0;
  long long rejected = 0;
  long long dropped_bytes = 0;
  std::size_t peak_bytes = 0;
  std::size_t final_bytes = 0;
  double elapsed_sec = 0;
  double frames_per_sec = 0;
  double mb_per_sec = 0;
};

QueueStat RunQueuePolicy(const Args& args, BackpressurePolicy policy) {
  WriteQueue::Options opt;
  opt.high_watermark = args.high_watermark;
  opt.low_watermark = args.low_watermark;
  opt.policy = policy;
  WriteQueue q(opt);
  const std::string frame(static_cast<std::size_t>(args.frame_size), 'x');
  QueueStat stat;
  stat.name = PolicyLabel(policy);

  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < args.frames; ++i) {
    if (i % args.drain_every == 0 && !q.empty()) {
      q.Consume(args.drain_bytes);
    }
    const std::size_t before = q.bytes();
    const WriteQueue::PushResult pr = q.Push(frame.data(), frame.size());
    if (pr == WriteQueue::PushResult::kRejected) {
      ++stat.rejected;
    } else {
      ++stat.accepted;
      const std::size_t added = before + frame.size();
      const std::size_t after = q.bytes();
      if (added > after) {
        stat.dropped_bytes += static_cast<long long>(added - after);
      }
    }
    stat.peak_bytes = std::max(stat.peak_bytes, q.bytes());
  }
  stat.elapsed_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  stat.frames = args.frames;
  stat.final_bytes = q.bytes();
  stat.frames_per_sec = static_cast<double>(args.frames) / stat.elapsed_sec;
  stat.mb_per_sec = static_cast<double>(static_cast<long long>(args.frame_size) * args.frames) /
                    stat.elapsed_sec / (1024.0 * 1024.0);
  return stat;
}

// ---- Part B：Connection 级慢读者行为 ----
struct ConnStat {
  std::string name;
  long long frames_sent = 0;
  long long rejected = 0;
  std::size_t queue_peak_bytes = 0;
  std::size_t queue_final_bytes = 0;
  bool closed = false;
  std::string close_reason;
  double watermark_ms = 0;  // 首次触达高水位耗时（自开始推送）
  double close_ms = 0;      // 连接被关闭耗时（自开始推送；仅 closed 时非 0）
  bool backpressure_event = false;
};

ConnStat RunConnPolicy(const Args& args, BackpressurePolicy policy) {
  ConnStat stat;
  stat.name = PolicyLabel(policy);
  auto pair = MakeConnectedTcpPair();
  if (!pair.ok()) {
    std::fprintf(stderr, "bench_backpressure: socket pair failed\n");
    return stat;
  }
  // pair.first 为客户端侧（保持不读）；pair.second 交给 Connection。
  Socket peer = std::move(pair.value().first);
  Socket accepted = std::move(pair.value().second);
  EventLoop loop;
  MetricsRegistry registry;
  Connection::Options opt;
  opt.write_queue.high_watermark = args.high_watermark;
  opt.write_queue.low_watermark = args.low_watermark;
  opt.write_queue.policy = policy;
  opt.close_slow_timeout = milliseconds(args.close_slow_ms);
  opt.metrics = &registry;
  auto conn =
      Connection::Create(&loop, std::make_unique<TcpTransport>(&loop, std::move(accepted)), opt);
  bool closed = false;
  CloseReason reason = CloseReason::kLocalClose;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    closed = true;
    reason = r;
  });
  PumpOnce(loop, 1);

  const std::string frame(static_cast<std::size_t>(args.frame_size), 'y');
  const auto begin = std::chrono::steady_clock::now();
  bool watermark_hit = false;
  for (int i = 0; i < args.conn_frames; ++i) {
    const auto r = conn->Send(BufferView(frame));
    if (!r.ok() || r.value().status == SendResult::Status::kRejected) {
      ++stat.rejected;
      break;
    }
    ++stat.frames_sent;
    stat.queue_peak_bytes = std::max(stat.queue_peak_bytes, conn->WriteQueueBytes());
    if (!watermark_hit && conn->WriteQueueBytes() >= args.high_watermark) {
      watermark_hit = true;
      stat.watermark_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
              .count();
    }
    if (i % 128 == 127) {
      PumpOnce(loop, 1);
      if (closed) {
        break;
      }
    }
  }
  // 等待 CloseSlow 定时器/状态收敛（最多 4× close_slow_timeout + 50ms）。
  const int max_wait_ms = args.close_slow_ms * 4 + 50;
  for (int waited = 0; waited < max_wait_ms && !closed; waited += 1) {
    PumpOnce(loop, 1);
  }
  stat.queue_final_bytes = conn->WriteQueueBytes();
  if (closed) {
    stat.close_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
  }
  stat.closed = closed;
  stat.close_reason = closed ? CloseReasonLabel(reason) : "open";
  const std::string metrics_text = registry.ExportPrometheus();
  const std::string needle =
      std::string("netio_backpressure_events_total{policy=\"") + stat.name + "\"} ";
  stat.backpressure_event = metrics_text.find(needle) != std::string::npos;
  conn->Close();
  PumpOnce(loop, 1);
  peer.Close();
  return stat;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  const std::array<BackpressurePolicy, 4> policies = {
      BackpressurePolicy::kReject, BackpressurePolicy::kDropOldest, BackpressurePolicy::kThrottle,
      BackpressurePolicy::kCloseSlow};

  std::vector<QueueStat> qstats;
  std::vector<ConnStat> cstats;
  for (const auto p : policies) {
    qstats.push_back(RunQueuePolicy(args, p));
  }
  for (const auto p : policies) {
    cstats.push_back(RunConnPolicy(args, p));
  }

  std::printf("bench_backpressure: frames=%d frame=%d hwm=%zu lwm=%zu drain=%d/%zu\n", args.frames,
              args.frame_size, args.high_watermark, args.low_watermark, args.drain_every,
              args.drain_bytes);
  for (const auto& s : qstats) {
    std::printf(
        "  [queue] %-12s accepted=%lld rejected=%lld dropped=%lldB peak=%zuB fps=%.0f MB/s=%.1f\n",
        s.name.c_str(), s.accepted, s.rejected, s.dropped_bytes, s.peak_bytes, s.frames_per_sec,
        s.mb_per_sec);
  }
  for (const auto& s : cstats) {
    std::printf(
        "  [conn ] %-12s sent=%lld rejected=%lld qpeak=%zuB qfinal=%zuB closed=%d reason=%s "
        "close_ms=%.1f bp_event=%d\n",
        s.name.c_str(), s.frames_sent, s.rejected, s.queue_peak_bytes, s.queue_final_bytes,
        s.closed ? 1 : 0, s.close_reason.c_str(), s.close_ms, s.backpressure_event ? 1 : 0);
  }

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n  \"name\": \"bench_backpressure\",\n  \"frame_size\": " << args.frame_size
        << ",\n  \"high_watermark\": " << args.high_watermark
        << ",\n  \"low_watermark\": " << args.low_watermark << ",\n  \"queue\": [\n";
    for (std::size_t i = 0; i < qstats.size(); ++i) {
      const auto& s = qstats[i];
      out << "    {\"policy\": \"" << s.name << "\", \"frames\": " << s.frames
          << ", \"accepted\": " << s.accepted << ", \"rejected\": " << s.rejected
          << ", \"dropped_bytes\": " << s.dropped_bytes << ", \"peak_bytes\": " << s.peak_bytes
          << ", \"final_bytes\": " << s.final_bytes << ", \"frames_per_sec\": " << s.frames_per_sec
          << ", \"mb_per_sec\": " << s.mb_per_sec << "}" << (i + 1 < qstats.size() ? "," : "")
          << "\n";
    }
    out << "  ],\n  \"connection\": [\n";
    for (std::size_t i = 0; i < cstats.size(); ++i) {
      const auto& s = cstats[i];
      out << "    {\"policy\": \"" << s.name << "\", \"frames_sent\": " << s.frames_sent
          << ", \"rejected\": " << s.rejected << ", \"queue_peak_bytes\": " << s.queue_peak_bytes
          << ", \"queue_final_bytes\": " << s.queue_final_bytes
          << ", \"closed\": " << (s.closed ? "true" : "false") << ", \"close_reason\": \""
          << s.close_reason << "\", \"watermark_ms\": " << s.watermark_ms
          << ", \"close_ms\": " << s.close_ms
          << ", \"backpressure_event\": " << (s.backpressure_event ? "true" : "false") << "}"
          << (i + 1 < cstats.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
  }
  return 0;
}

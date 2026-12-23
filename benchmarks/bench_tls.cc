// TLS 基准（Release，需 -DNETIO_WITH_TLS=ON）：
//   handshake  ：回环 TCP 上新会话 TLS 握手速率（TlsTransport 直接驱动，单线程 EventLoop）。
//   resume     ：会话恢复握手速率（先建连完成一次握手促使 NewSessionTicket 缓存，再测量
//                SSL_session_reused 的恢复握手；客户端/服务端两侧均校验 reused）。
//   reload     ：证书热加载与新连接/存量连接：保持一条长连接并周期调用
//                TlsContext::ReloadCertificates，同时测量新连接握手速率并验证存量连接回显不中断。
//   throughput ：Connection + TlsTransport 回显吞吐（同一 EventLoop 内客户端/服务端连接对，
//                64B 帧滑动窗口，对比 bench_echo 的明文 TCP 吞吐）。
// 仅用于本机测试证书（tests/support/tls/*.pem）。
// 用法：bench_tls [--mode handshake|resume|reload|throughput|all] [--hs-iters N]
//                [--resume-iters N] [--reload-iters N] [--reload-every K] [--duration SEC]
//                [--frame-size S] [--window W] [--report out.json]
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
#include "netio/tls/tls_context.h"
#include "netio/tls/tls_transport.h"

using namespace netio;
using std::chrono::milliseconds;

namespace {

struct Args {
  std::string mode = "all";
  int hs_iters = 300;
  int resume_iters = 300;
  int reload_iters = 200;
  int reload_every = 25;
  int duration_sec = 2;
  int frame_size = 64;
  int window = 16;
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
      a.mode = argv[++i];
    } else if (std::strcmp(argv[i], "--hs-iters") == 0 && i + 1 < argc) {
      a.hs_iters = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--resume-iters") == 0 && i + 1 < argc) {
      a.resume_iters = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--reload-iters") == 0 && i + 1 < argc) {
      a.reload_iters = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--reload-every") == 0 && i + 1 < argc) {
      a.reload_every = std::atoi(argv[++i]);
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
  if (a.hs_iters < 1) {
    a.hs_iters = 1;
  }
  if (a.resume_iters < 1) {
    a.resume_iters = 1;
  }
  if (a.reload_iters < 1) {
    a.reload_iters = 1;
  }
  if (a.reload_every < 1) {
    a.reload_every = 1;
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

std::string CertPath(const char* name) {
  return std::string(NETIO_BENCH_TLS_DIR) + "/" + name;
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
    std::this_thread::sleep_for(milliseconds(1));
  }
  return Error{ErrorCode::kTimeout, 0, "MakeConnectedTcpPair: accept timeout"};
}

void PumpOnce(EventLoop& loop) {
  const auto r = loop.ScheduleTimer(milliseconds(0), [] {});
  if (r.ok()) {
    loop.RunOnce();
  }
}

bool RunHandshakeOnce(EventLoop& loop, const std::shared_ptr<TlsContext>& server_ctx,
                      const std::shared_ptr<TlsContext>& client_ctx, bool* client_reused = nullptr,
                      bool* server_reused = nullptr, bool drain_tickets = false,
                      double* handshake_sec = nullptr) {
  const auto started_at = std::chrono::steady_clock::now();
  auto pair = MakeConnectedTcpPair();
  if (!pair.ok()) {
    return false;
  }
  auto client_tls = TlsTransport::Create(
      client_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().first)), false);
  if (!client_tls.ok()) {
    return false;
  }
  auto server_tls = TlsTransport::Create(
      server_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().second)), true);
  if (!server_tls.ok()) {
    return false;
  }
  server_tls.value()->EnableReading();
  client_tls.value()->EnableReading();
  for (int i = 0; i < 100000; ++i) {
    const auto ss = server_tls.value()->handshake_state();
    const auto cs = client_tls.value()->handshake_state();
    if (ss == TlsTransport::HandshakeState::kOpen && cs == TlsTransport::HandshakeState::kOpen) {
      if (client_reused != nullptr) {
        *client_reused = client_tls.value()->session_reused();
      }
      if (server_reused != nullptr) {
        *server_reused = server_tls.value()->session_reused();
      }
      if (handshake_sec != nullptr) {
        *handshake_sec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at).count();
      }
      if (drain_tickets) {
        // TLS1.3 每次握手（含恢复）后服务端会下发新的 NewSessionTicket：读事件驱动客户端处理并
        // 更新会话缓存，下一次连接才能继续恢复（票据滚动更新；不计入手握耗时）。
        char buf[512];
        for (int d = 0; d < 32; ++d) {
          (void)client_tls.value()->ReadSome(buf, sizeof(buf));
          PumpOnce(loop);
        }
      }
      return true;
    }
    if (ss == TlsTransport::HandshakeState::kFailed ||
        cs == TlsTransport::HandshakeState::kFailed) {
      return false;
    }
    PumpOnce(loop);
  }
  return false;
}

// 完成一次握手并做数据往返，促使 TLS1.3 NewSessionTicket 到达客户端并被缓存（供 resume 测量）。
bool PrimeClientSession(EventLoop& loop, const std::shared_ptr<TlsContext>& server_ctx,
                        const std::shared_ptr<TlsContext>& client_ctx) {
  for (int attempt = 0; attempt < 8 && client_ctx->cached_session_count() == 0; ++attempt) {
    auto pair = MakeConnectedTcpPair();
    if (!pair.ok()) {
      return false;
    }
    auto server_tls = TlsTransport::Create(
        server_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().second)), true);
    auto client_tls = TlsTransport::Create(
        client_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().first)), false);
    if (!server_tls.ok() || !client_tls.ok()) {
      return false;
    }
    auto* server = server_tls.value().get();
    auto* client = client_tls.value().get();
    client->EnableReading();
    server->EnableReading();
    bool open = false;
    for (int i = 0; i < 100000; ++i) {
      const auto ss = server->handshake_state();
      const auto cs = client->handshake_state();
      if (ss == TlsTransport::HandshakeState::kOpen && cs == TlsTransport::HandshakeState::kOpen) {
        open = true;
        break;
      }
      if (ss == TlsTransport::HandshakeState::kFailed ||
          cs == TlsTransport::HandshakeState::kFailed) {
        break;
      }
      PumpOnce(loop);
    }
    if (!open) {
      return false;
    }
    const BufferView ping("p", 1);
    if (!client->WriteSome(&ping, 1).ok()) {
      return false;
    }
    char buf[64] = {};
    for (int i = 0; i < 5000; ++i) {
      const auto sr = server->ReadSome(buf, sizeof(buf));
      (void)client->ReadSome(buf, sizeof(buf));
      PumpOnce(loop);
      if (sr.ok() && sr.value() > 0) {
        break;
      }
    }
    const BufferView pong("q", 1);
    (void)server->WriteSome(&pong, 1);
    for (int i = 0; i < 200 && client_ctx->cached_session_count() == 0; ++i) {
      (void)client->ReadSome(buf, sizeof(buf));
      PumpOnce(loop);
    }
  }
  return client_ctx->cached_session_count() > 0;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  auto server_ctx_r = TlsContext::CreateServer(sopt);
  if (!server_ctx_r.ok()) {
    std::fprintf(stderr, "bench_tls: server ctx failed\n");
    return 1;
  }
  TlsContext::Options copt;
  copt.verify_peer = false;
  copt.enable_session_reuse = false;  // 全新握手测量：禁用客户端会话复用，避免混入恢复握手
  auto client_ctx_r = TlsContext::CreateClient(copt);
  if (!client_ctx_r.ok()) {
    std::fprintf(stderr, "bench_tls: client ctx failed\n");
    return 1;
  }
  const auto server_ctx = server_ctx_r.value();
  const auto client_ctx = client_ctx_r.value();

  double hs_per_sec = 0;
  double hs_avg_ms = 0;
  double resumed_per_sec = 0;
  double resume_avg_ms = 0;
  int resumed_count = 0;
  double reload_per_sec = 0;
  double reload_avg_ms = 0;
  int reload_count = 0;
  int reload_echoes_ok = 0;
  bool reload_ok = true;
  double msgs_per_sec = 0;
  double mb_per_sec = 0;
  bool hs_ok = true;
  bool resume_ok = true;

  // ---- 握手速率 ----
  if (args.mode == "handshake" || args.mode == "all") {
    EventLoop loop;
    // 预热 2 次
    for (int i = 0; i < 2; ++i) {
      (void)RunHandshakeOnce(loop, server_ctx, client_ctx);
    }
    const auto begin = std::chrono::steady_clock::now();
    int ok_count = 0;
    for (int i = 0; i < args.hs_iters; ++i) {
      if (RunHandshakeOnce(loop, server_ctx, client_ctx)) {
        ++ok_count;
      }
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    hs_per_sec = static_cast<double>(ok_count) / elapsed;
    hs_avg_ms = elapsed * 1e3 / static_cast<double>(args.hs_iters);
    hs_ok = ok_count == args.hs_iters;
    std::printf("bench_tls: [handshake] ok=%d/%d avg_ms=%.3f handshakes/s=%.0f\n", ok_count,
                args.hs_iters, hs_avg_ms, hs_per_sec);
  }

  // ---- 会话恢复握手速率 ----
  if (args.mode == "resume" || args.mode == "all") {
    {
      TlsContext::Options ropt;
      ropt.verify_peer = false;  // 默认 enable_session_reuse = true
      auto resume_ctx_r = TlsContext::CreateClient(ropt);
      if (!resume_ctx_r.ok()) {
        std::fprintf(stderr, "bench_tls: resume client ctx failed\n");
        return 1;
      }
      const auto resume_ctx = resume_ctx_r.value();
      EventLoop loop;
      if (!PrimeClientSession(loop, server_ctx, resume_ctx)) {
        std::fprintf(stderr, "bench_tls: session ticket priming failed\n");
        resume_ok = false;
      } else {
        for (int i = 0; i < 2; ++i) {  // 预热
          bool cr = false;
          bool sr = false;
          (void)RunHandshakeOnce(loop, server_ctx, resume_ctx, &cr, &sr, true, nullptr);
        }
        int ok_count = 0;
        int reused_count = 0;
        double handshake_sec_total = 0;
        for (int i = 0; i < args.resume_iters; ++i) {
          bool client_reused = false;
          bool server_reused = false;
          double hs_sec = 0;
          if (RunHandshakeOnce(loop, server_ctx, resume_ctx, &client_reused, &server_reused, true,
                               &hs_sec)) {
            ++ok_count;
            handshake_sec_total += hs_sec;
            if (client_reused && server_reused) {
              ++reused_count;
            }
          }
        }
        resumed_count = reused_count;
        resumed_per_sec =
            handshake_sec_total > 0 ? static_cast<double>(reused_count) / handshake_sec_total : 0.0;
        resume_avg_ms = handshake_sec_total * 1e3 / static_cast<double>(args.resume_iters);
        resume_ok = ok_count == args.resume_iters && reused_count == ok_count;
        std::printf(
            "bench_tls: [resume] ok=%d/%d reused=%d cached=%zu avg_ms=%.3f "
            "resumed_handshakes/s=%.0f\n",
            ok_count, args.resume_iters, reused_count, resume_ctx->cached_session_count(),
            resume_avg_ms, resumed_per_sec);
      }
    }
  }

  // ---- 证书热加载 + 存量连接回显 + 新连接握手 ----
  if (args.mode == "reload" || args.mode == "all") {
    EventLoop loop;
    // 存量长连接：建立后在整个热加载过程中保持并用回显验证数据通路不中断。
    auto pair = MakeConnectedTcpPair();
    if (!pair.ok()) {
      std::fprintf(stderr, "bench_tls: reload pair failed\n");
      return 1;
    }
    auto server_tls = TlsTransport::Create(
        server_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().second)), true);
    auto client_tls = TlsTransport::Create(
        client_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().first)), false);
    if (!server_tls.ok() || !client_tls.ok()) {
      std::fprintf(stderr, "bench_tls: reload tls create failed\n");
      return 1;
    }
    auto* server = server_tls.value().get();
    auto* client = client_tls.value().get();
    server->EnableReading();
    client->EnableReading();
    bool open = false;
    for (int i = 0; i < 100000; ++i) {
      const auto ss = server->handshake_state();
      const auto cs = client->handshake_state();
      if (ss == TlsTransport::HandshakeState::kOpen && cs == TlsTransport::HandshakeState::kOpen) {
        open = true;
        break;
      }
      if (ss == TlsTransport::HandshakeState::kFailed ||
          cs == TlsTransport::HandshakeState::kFailed) {
        break;
      }
      PumpOnce(loop);
    }
    if (!open) {
      std::fprintf(stderr, "bench_tls: reload long-lived handshake failed\n");
      return 1;
    }
    const auto echo_once = [&]() -> bool {
      const BufferView msg("ab", 2);
      if (!client->WriteSome(&msg, 1).ok()) {
        return false;
      }
      char buf[16] = {};
      for (int i = 0; i < 2000; ++i) {
        const auto r = server->ReadSome(buf, sizeof(buf));
        if (r.ok() && r.value() == 2) {
          return true;
        }
        if (!r.ok() && r.error().code != ErrorCode::kWouldBlock) {
          return false;
        }
        PumpOnce(loop);
      }
      return false;
    };
    int ok_count = 0;
    int reloads = 0;
    int echoes_ok = 0;
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < args.reload_iters; ++i) {
      if ((i % args.reload_every) == 0) {
        const auto rr =
            server_ctx->ReloadCertificates(CertPath("test_cert.pem"), CertPath("test_key.pem"));
        if (!rr.ok()) {
          reload_ok = false;
        } else {
          ++reloads;
        }
        if (!echo_once()) {
          reload_ok = false;
        } else {
          ++echoes_ok;
        }
      }
      bool cr = false;
      bool sr = false;
      if (RunHandshakeOnce(loop, server_ctx, client_ctx, &cr, &sr)) {
        ++ok_count;
      } else {
        reload_ok = false;
      }
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    reload_count = reloads;
    reload_echoes_ok = echoes_ok;
    reload_per_sec = elapsed > 0 ? static_cast<double>(ok_count) / elapsed : 0.0;
    reload_avg_ms = elapsed * 1e3 / static_cast<double>(args.reload_iters);
    if (ok_count != args.reload_iters || echoes_ok != reloads) {
      reload_ok = false;
    }
    std::printf(
        "bench_tls: [reload] ok=%d/%d reloads=%d echo_ok=%d/%d avg_ms=%.3f handshakes/s=%.0f\n",
        ok_count, args.reload_iters, reloads, echoes_ok, reloads, reload_avg_ms, reload_per_sec);
  }

  // ---- 回显吞吐 ----
  if (args.mode == "throughput" || args.mode == "all") {
    EventLoop loop;
    auto pair = MakeConnectedTcpPair();
    if (!pair.ok()) {
      std::fprintf(stderr, "bench_tls: socket pair failed\n");
      return 1;
    }
    auto server_tls = TlsTransport::Create(
        server_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().second)), true);
    auto client_tls = TlsTransport::Create(
        client_ctx, std::make_unique<TcpTransport>(&loop, std::move(pair.value().first)), false);
    if (!server_tls.ok() || !client_tls.ok()) {
      std::fprintf(stderr, "bench_tls: tls transport create failed\n");
      return 1;
    }
    auto server_conn = Connection::Create(&loop, std::move(server_tls.value()));
    auto client_conn = Connection::Create(&loop, std::move(client_tls.value()));
    std::uint64_t bytes_echoed = 0;
    const std::string frame(static_cast<std::size_t>(args.frame_size), 't');
    server_conn->SetReadCallback([&](Connection* conn, BufferView data) {
      const auto e = conn->Send(data);  // loop 线程内直接入队（拷贝）
      (void)e;
    });
    client_conn->SetReadCallback([&](Connection*, BufferView data) {
      bytes_echoed += static_cast<std::uint64_t>(data.size());
    });
    // 等待握手完成（Connection 进入 kOpen 由传输层握手驱动）
    const auto hs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < hs_deadline) {
      PumpOnce(loop);
      if (server_conn->state() == ConnectionState::kOpen &&
          client_conn->state() == ConnectionState::kOpen) {
        break;
      }
    }
    if (server_conn->state() != ConnectionState::kOpen ||
        client_conn->state() != ConnectionState::kOpen) {
      std::fprintf(stderr, "bench_tls: handshake did not complete\n");
      return 1;
    }
    std::uint64_t frames_sent = 0;
    const auto begin = std::chrono::steady_clock::now();
    const auto end = begin + std::chrono::seconds(args.duration_sec);
    while (std::chrono::steady_clock::now() < end) {
      // 维持窗口：在途帧数 = 已发 - 已回（按整帧计）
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
    msgs_per_sec = static_cast<double>(frames_echoed) / elapsed;
    mb_per_sec = static_cast<double>(frames_echoed * frame.size()) / elapsed / (1024.0 * 1024.0);
    std::printf("bench_tls: [throughput] frame=%d window=%d elapsed=%.2fs msgs/s=%.0f MB/s=%.2f\n",
                args.frame_size, args.window, elapsed, msgs_per_sec, mb_per_sec);
    client_conn->Close();
    server_conn->Close();
    PumpOnce(loop);
  }

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n"
        << "  \"name\": \"bench_tls\",\n"
        << "  \"handshake_ok\": " << (hs_ok ? "true" : "false") << ",\n"
        << "  \"handshake_avg_ms\": " << hs_avg_ms << ",\n"
        << "  \"handshakes_per_sec\": " << hs_per_sec << ",\n"
        << "  \"resume_ok\": " << (resume_ok ? "true" : "false") << ",\n"
        << "  \"resumed_count\": " << resumed_count << ",\n"
        << "  \"resume_avg_ms\": " << resume_avg_ms << ",\n"
        << "  \"resumed_handshakes_per_sec\": " << resumed_per_sec << ",\n"
        << "  \"reload_ok\": " << (reload_ok ? "true" : "false") << ",\n"
        << "  \"reloads\": " << reload_count << ",\n"
        << "  \"reload_echoes_ok\": " << reload_echoes_ok << ",\n"
        << "  \"reload_avg_ms\": " << reload_avg_ms << ",\n"
        << "  \"reload_handshakes_per_sec\": " << reload_per_sec << ",\n"
        << "  \"frame_size\": " << args.frame_size << ",\n"
        << "  \"msgs_per_sec\": " << msgs_per_sec << ",\n"
        << "  \"mb_per_sec\": " << mb_per_sec << "\n"
        << "}\n";
  }
  return (hs_ok && resume_ok && reload_ok) ? 0 : 2;
}

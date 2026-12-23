// T104 TLS 装饰器测试（仅 -DNETIO_WITH_TLS=ON 时构建）：握手/加密往返/证书校验/与 Connection 组合。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>

#include "netio/core/event_loop.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "netio/tls/tls_context.h"
#include "netio/tls/tls_transport.h"
#include "socket_pair_util.h"

namespace netio {
namespace {

using std::chrono::milliseconds;
using HandshakeState = TlsTransport::HandshakeState;

std::string CertPath(const char* name) {
  return std::string(NETIO_TEST_TLS_DIR) + "/" + name;
}

std::shared_ptr<TlsContext> MakeServerCtx() {
  TlsContext::Options opt;
  opt.cert_file = CertPath("test_cert.pem");
  opt.key_file = CertPath("test_key.pem");
  auto r = TlsContext::CreateServer(opt);
  EXPECT_TRUE(r.ok());
  return r.ok() ? r.value() : nullptr;
}

std::shared_ptr<TlsContext> MakeClientCtx(bool verify_peer = false, const char* ca = nullptr) {
  TlsContext::Options opt;
  opt.verify_peer = verify_peer;
  if (ca != nullptr) {
    opt.ca_file = CertPath(ca);
  }
  auto r = TlsContext::CreateClient(opt);
  EXPECT_TRUE(r.ok());
  return r.ok() ? r.value() : nullptr;
}

template <typename Fn>
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 2) {
    if (cond()) {
      return true;
    }
    const auto r = loop.ScheduleTimer(milliseconds(2), [] {});
    if (!r.ok()) {
      return false;
    }
    loop.RunOnce();
  }
  return cond();
}

bool PumpHandshake(EventLoop& loop, TlsTransport& a, TlsTransport& b) {
  return PumpUntil(
      loop,
      [&] {
        return a.handshake_state() != HandshakeState::kHandshaking &&
               b.handshake_state() != HandshakeState::kHandshaking;
      },
      3000);
}

struct TlsPair {
  std::unique_ptr<TlsTransport> client;
  std::unique_ptr<TlsTransport> server;
};

TlsPair MakeTlsPair(EventLoop& loop, std::shared_ptr<TlsContext> server_ctx,
                    std::shared_ptr<TlsContext> client_ctx) {
  auto pair = MakeConnectedTcpPair();
  EXPECT_TRUE(pair.ok());
  auto tcp_client = std::make_unique<TcpTransport>(&loop, std::move(pair.value().first));
  auto tcp_server = std::make_unique<TcpTransport>(&loop, std::move(pair.value().second));
  auto client = TlsTransport::Create(std::move(client_ctx), std::move(tcp_client), false);
  auto server = TlsTransport::Create(std::move(server_ctx), std::move(tcp_server), true);
  EXPECT_TRUE(client.ok());
  EXPECT_TRUE(server.ok());
  TlsPair p;
  if (client.ok()) {
    p.client = std::move(client.value());
  }
  if (server.ok()) {
    p.server = std::move(server.value());
  }
  return p;
}

TEST(TlsTransportTest, HandshakeAndEncryptedRoundTrip) {
  EventLoop loop;
  auto pair = MakeTlsPair(loop, MakeServerCtx(), MakeClientCtx());
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  int client_reads = 0;
  int server_reads = 0;
  pair.client->SetReadCallback([&] { ++client_reads; });
  pair.server->SetReadCallback([&] { ++server_reads; });
  pair.client->EnableReading();
  pair.server->EnableReading();

  ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
  EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
  EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
  EXPECT_GE(client_reads, 0);
  EXPECT_GE(server_reads, 0);

  // client → server（注意：TLS1.3 握手后服务端会补发 NewSessionTicket，读事件可能先于应用数据；
  // 故以 ReadSome 实际读到数据为准，而非读回调次数）
  const BufferView ping("ping-tls", 8);
  const auto w = pair.client->WriteSome(&ping, 1);
  ASSERT_TRUE(w.ok());
  ASSERT_EQ(w.value(), 8u);
  char buf[64] = {};
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        const auto rr = pair.server->ReadSome(buf, sizeof(buf));
        return rr.ok() && rr.value() > 0;
      },
      2000));
  EXPECT_EQ(std::string(buf, 8), "ping-tls");

  // server → client
  const BufferView pong("pong-tls", 8);
  ASSERT_TRUE(pair.server->WriteSome(&pong, 1).ok());
  char buf2[64] = {};
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        const auto rr = pair.client->ReadSome(buf2, sizeof(buf2));
        return rr.ok() && rr.value() > 0;
      },
      2000));
  EXPECT_EQ(std::string(buf2, 8), "pong-tls");

  // 关闭写方向 → 对端读到 EOF（close_notify）
  ASSERT_TRUE(pair.client->ShutdownWrite().ok());
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        const auto rr = pair.server->ReadSome(buf, sizeof(buf));
        return rr.ok() && rr.value() == 0;
      },
      2000));
}

TEST(TlsTransportTest, ClientVerifiesServerCertificateWithCorrectCa) {
  EventLoop loop;
  auto pair = MakeTlsPair(loop, MakeServerCtx(), MakeClientCtx(true, "test_cert.pem"));
  ASSERT_NE(pair.client, nullptr);
  pair.client->EnableReading();
  pair.server->EnableReading();
  ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
  EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
  EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
}

TEST(TlsTransportTest, ClientVerifyFailsWithWrongCa) {
  EventLoop loop;
  auto pair = MakeTlsPair(loop, MakeServerCtx(), MakeClientCtx(true, "wrong_cert.pem"));
  ASSERT_NE(pair.client, nullptr);
  pair.client->EnableReading();
  pair.server->EnableReading();
  ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
  EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kFailed);
}

TEST(TlsTransportTest, ReadAndWriteBeforeHandshakeReturnWouldBlock) {
  EventLoop loop;
  auto pair = MakeTlsPair(loop, MakeServerCtx(), MakeClientCtx());
  ASSERT_NE(pair.client, nullptr);

  char buf[8];
  const auto r = pair.client->ReadSome(buf, sizeof(buf));
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kWouldBlock);

  const BufferView v("x", 1);
  const auto w = pair.client->WriteSome(&v, 1);
  ASSERT_FALSE(w.ok());
  EXPECT_EQ(w.error().code, ErrorCode::kWouldBlock);
}

// ---------------- T219：SNI / ALPN / mTLS ----------------

std::shared_ptr<TlsContext> MakeCtx(const TlsContext::Options& opt, bool server) {
  auto r = server ? TlsContext::CreateServer(opt) : TlsContext::CreateClient(opt);
  EXPECT_TRUE(r.ok());
  return r.ok() ? r.value() : nullptr;
}

TEST(TlsTransportTest, AlpnNegotiationUsesServerPreferenceOrder) {
  EventLoop loop;
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  sopt.alpn_protocols = {"netio-v1", "h2"};
  TlsContext::Options copt;
  copt.alpn_protocols = {"h2", "netio-v1"};
  auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
  ASSERT_NE(pair.client, nullptr);
  pair.client->EnableReading();
  pair.server->EnableReading();
  ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
  EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
  EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
  // 服务端按自身列表顺序选首个交集：netio-v1
  EXPECT_EQ(pair.client->selected_alpn(), "netio-v1");
  EXPECT_EQ(pair.server->selected_alpn(), "netio-v1");
}

TEST(TlsTransportTest, AlpnNoOverlapProceedsWithoutSelection) {
  EventLoop loop;
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  sopt.alpn_protocols = {"netio-v1"};
  TlsContext::Options copt;
  copt.alpn_protocols = {"other-proto"};
  auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
  ASSERT_NE(pair.client, nullptr);
  pair.client->EnableReading();
  pair.server->EnableReading();
  ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
  EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
  EXPECT_TRUE(pair.client->selected_alpn().empty());
  EXPECT_TRUE(pair.server->selected_alpn().empty());
}

TEST(TlsTransportTest, SniHostnameVerification) {
  // 服务端使用 SAN=netio.test 的自签证书；客户端 verify_peer + server_name 校验主机名
  {
    EventLoop loop;
    TlsContext::Options sopt;
    sopt.cert_file = CertPath("sni_cert.pem");
    sopt.key_file = CertPath("sni_key.pem");
    TlsContext::Options copt;
    copt.verify_peer = true;
    copt.ca_file = CertPath("sni_cert.pem");
    copt.server_name = "netio.test";
    auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
    EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
  }
  {
    EventLoop loop;
    TlsContext::Options sopt;
    sopt.cert_file = CertPath("sni_cert.pem");
    sopt.key_file = CertPath("sni_key.pem");
    TlsContext::Options copt;
    copt.verify_peer = true;
    copt.ca_file = CertPath("sni_cert.pem");
    copt.server_name = "wrong.test";  // 证书 SAN 不匹配 → 校验失败
    auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kFailed);
  }
}

TEST(TlsTransportTest, MutualTlsRequiresValidClientCert) {
  {
    EventLoop loop;
    TlsContext::Options sopt;
    sopt.cert_file = CertPath("test_cert.pem");
    sopt.key_file = CertPath("test_key.pem");
    sopt.require_client_cert = true;
    sopt.ca_file = CertPath("test_cert.pem");
    TlsContext::Options copt;
    copt.cert_file = CertPath("test_cert.pem");
    copt.key_file = CertPath("test_key.pem");
    auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
    EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
  }
  {
    EventLoop loop;
    TlsContext::Options sopt;
    sopt.cert_file = CertPath("test_cert.pem");
    sopt.key_file = CertPath("test_key.pem");
    sopt.require_client_cert = true;
    sopt.ca_file = CertPath("test_cert.pem");
    TlsContext::Options copt;
    copt.cert_file = CertPath("wrong_cert.pem");  // 不受信客户端证书
    copt.key_file = CertPath("wrong_key.pem");
    auto pair = MakeTlsPair(loop, MakeCtx(sopt, true), MakeCtx(copt, false));
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kFailed);
  }
}

TEST(TlsTransportTest, ConnectionEchoWorksOverTls) {
  EventLoop loop;
  auto pair = MakeTlsPair(loop, MakeServerCtx(), MakeClientCtx());
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);
  TlsTransport* const client_tls = pair.client.get();

  auto server_conn = Connection::Create(&loop, std::move(pair.server));
  ASSERT_NE(server_conn, nullptr);
  server_conn->SetReadCallback([](Connection* c, BufferView data) {
    const auto r = c->Send(data);  // 明文回显
    (void)r;
  });

  auto client_conn = Connection::Create(&loop, std::move(pair.client));
  ASSERT_NE(client_conn, nullptr);
  std::string received;
  client_conn->SetReadCallback(
      [&](Connection*, BufferView d) { received.append(d.data(), d.size()); });

  ASSERT_TRUE(
      PumpUntil(loop, [&] { return client_tls->handshake_state() == HandshakeState::kOpen; }));
  EXPECT_EQ(server_conn->state(), ConnectionState::kOpen);

  const auto sent = client_conn->Send(BufferView("hello-conn-tls", 14));
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return received == "hello-conn-tls"; }, 3000));

  server_conn->Close();
  client_conn->Close();
}

// ---------------- T2xx：会话复用 / 证书热加载 ----------------

TEST(TlsTransportTest, SessionReuseAcrossConnections) {
  EventLoop loop;
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  auto server_ctx = MakeCtx(sopt, true);
  TlsContext::Options copt;  // 默认 enable_session_reuse = true
  auto client_ctx = MakeCtx(copt, false);
  ASSERT_NE(server_ctx, nullptr);
  ASSERT_NE(client_ctx, nullptr);
  EXPECT_EQ(client_ctx->cached_session_count(), 0u);

  // 第一次连接：全新握手 + 数据往返促使服务端 NewSessionTicket 到达客户端并被缓存
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
    ASSERT_NE(pair.client, nullptr);
    ASSERT_NE(pair.server, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    ASSERT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
    ASSERT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
    EXPECT_FALSE(pair.client->session_reused());
    EXPECT_FALSE(pair.server->session_reused());

    const BufferView ping("ping", 4);
    ASSERT_TRUE(pair.client->WriteSome(&ping, 1).ok());
    char buf[64] = {};
    ASSERT_TRUE(
        PumpUntil(loop, [&] { return pair.server->ReadSome(buf, sizeof(buf)).ok(); }, 2000));
    const BufferView pong("pong", 4);
    ASSERT_TRUE(pair.server->WriteSome(&pong, 1).ok());
    ASSERT_TRUE(PumpUntil(
        loop,
        [&] {
          const auto rr = pair.client->ReadSome(buf, sizeof(buf));
          return rr.ok() && rr.value() > 0;
        },
        2000));
    // TLS1.3 会话票据在握手后异步到达：泵 loop 驱动客户端处理并被缓存
    for (int i = 0; i < 200 && client_ctx->cached_session_count() == 0; ++i) {
      (void)PumpUntil(loop, [] { return false; }, 2);
    }
    EXPECT_GE(client_ctx->cached_session_count(), 1u);
  }

  // 第二次连接（新 TCP + 新 SSL 对象，同一 TlsContext）：会话恢复
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
    ASSERT_NE(pair.client, nullptr);
    ASSERT_NE(pair.server, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
    EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
    EXPECT_TRUE(pair.client->session_reused());
    EXPECT_TRUE(pair.server->session_reused());
    // 恢复会话上的加密往返仍正常
    const BufferView msg("resumed", 7);
    ASSERT_TRUE(pair.client->WriteSome(&msg, 1).ok());
    char buf[64] = {};
    ASSERT_TRUE(PumpUntil(
        loop,
        [&] {
          const auto rr = pair.server->ReadSome(buf, sizeof(buf));
          return rr.ok() && rr.value() > 0;
        },
        2000));
    EXPECT_EQ(std::string(buf, 7), "resumed");
  }
}

TEST(TlsTransportTest, SessionReuseRepeatedConnections) {
  // TLS1.3 会话票据滚动更新：每次恢复握手后服务端下发新票据，客户端在连接存活期间处理
  // （读事件）即可连续多次恢复；本用例验证 3 次连续恢复均成功。
  EventLoop loop;
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  auto server_ctx = MakeCtx(sopt, true);
  TlsContext::Options copt;
  auto client_ctx = MakeCtx(copt, false);
  ASSERT_NE(server_ctx, nullptr);
  ASSERT_NE(client_ctx, nullptr);
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_FALSE(pair.client->session_reused());
    // 引导 NewSessionTicket 到达客户端
    char buf[64] = {};
    for (int i = 0; i < 200 && client_ctx->cached_session_count() == 0; ++i) {
      (void)pair.client->ReadSome(buf, sizeof(buf));
      (void)PumpUntil(loop, [] { return false; }, 2);
    }
  }
  ASSERT_GE(client_ctx->cached_session_count(), 1u);
  for (int round = 0; round < 3; ++round) {
    auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
    ASSERT_NE(pair.client, nullptr);
    ASSERT_NE(pair.server, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_TRUE(pair.client->session_reused()) << "round " << round;
    EXPECT_TRUE(pair.server->session_reused()) << "round " << round;
    // 模拟连接存活期间读取：处理本次恢复握手后的新票据供下一轮使用
    char buf[64] = {};
    for (int i = 0; i < 20; ++i) {
      (void)pair.client->ReadSome(buf, sizeof(buf));
      (void)PumpUntil(loop, [] { return false; }, 2);
    }
  }
}

TEST(TlsTransportTest, SessionReuseDisabled) {
  EventLoop loop;
  TlsContext::Options base;
  base.cert_file = CertPath("test_cert.pem");
  base.key_file = CertPath("test_key.pem");

  // 场景 A：客户端关闭会话复用（服务端启用）
  {
    auto server_ctx = MakeCtx(base, true);
    TlsContext::Options copt;
    copt.enable_session_reuse = false;
    auto client_ctx = MakeCtx(copt, false);
    ASSERT_NE(server_ctx, nullptr);
    ASSERT_NE(client_ctx, nullptr);
    for (int i = 0; i < 2; ++i) {
      auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
      ASSERT_NE(pair.client, nullptr);
      ASSERT_NE(pair.server, nullptr);
      pair.client->EnableReading();
      pair.server->EnableReading();
      ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
      EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
      EXPECT_FALSE(pair.client->session_reused());
      EXPECT_FALSE(pair.server->session_reused());
      const BufferView ping("p", 1);
      ASSERT_TRUE(pair.client->WriteSome(&ping, 1).ok());
      char buf[64] = {};
      ASSERT_TRUE(
          PumpUntil(loop, [&] { return pair.server->ReadSome(buf, sizeof(buf)).ok(); }, 2000));
      const BufferView pong("q", 1);
      ASSERT_TRUE(pair.server->WriteSome(&pong, 1).ok());
      ASSERT_TRUE(PumpUntil(
          loop,
          [&] {
            const auto rr = pair.client->ReadSome(buf, sizeof(buf));
            return rr.ok() && rr.value() > 0;
          },
          2000));
      for (int j = 0; j < 20; ++j) {
        (void)PumpUntil(loop, [] { return false; }, 2);
      }
      EXPECT_EQ(client_ctx->cached_session_count(), 0u);
    }
  }

  // 场景 B：服务端关闭会话复用（客户端启用）：无票据下发 → 客户端无可缓存会话、不复用
  {
    TlsContext::Options sopt = base;
    sopt.enable_session_reuse = false;
    auto server_ctx = MakeCtx(sopt, true);
    TlsContext::Options copt;
    auto client_ctx = MakeCtx(copt, false);
    ASSERT_NE(server_ctx, nullptr);
    ASSERT_NE(client_ctx, nullptr);
    for (int i = 0; i < 2; ++i) {
      auto pair = MakeTlsPair(loop, server_ctx, client_ctx);
      ASSERT_NE(pair.client, nullptr);
      ASSERT_NE(pair.server, nullptr);
      pair.client->EnableReading();
      pair.server->EnableReading();
      ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
      EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
      EXPECT_FALSE(pair.client->session_reused());
      EXPECT_FALSE(pair.server->session_reused());
      const BufferView ping("p", 1);
      ASSERT_TRUE(pair.client->WriteSome(&ping, 1).ok());
      char buf[64] = {};
      ASSERT_TRUE(
          PumpUntil(loop, [&] { return pair.server->ReadSome(buf, sizeof(buf)).ok(); }, 2000));
      const BufferView pong("q", 1);
      ASSERT_TRUE(pair.server->WriteSome(&pong, 1).ok());
      ASSERT_TRUE(PumpUntil(
          loop,
          [&] {
            const auto rr = pair.client->ReadSome(buf, sizeof(buf));
            return rr.ok() && rr.value() > 0;
          },
          2000));
      for (int j = 0; j < 20; ++j) {
        (void)PumpUntil(loop, [] { return false; }, 2);
      }
      EXPECT_EQ(client_ctx->cached_session_count(), 0u);
    }
  }
}

TEST(TlsTransportTest, ReloadCertificatesHotSwap) {
  EventLoop loop;
  TlsContext::Options sopt;
  sopt.cert_file = CertPath("test_cert.pem");
  sopt.key_file = CertPath("test_key.pem");
  auto server_ctx = MakeCtx(sopt, true);
  ASSERT_NE(server_ctx, nullptr);
  auto client_trust_wrong = MakeClientCtx(true, "wrong_cert.pem");

  // 1) 重载前：服务端 test_cert 不被 wrong_cert CA 信任 → 握手失败
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_trust_wrong);
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kFailed);
  }

  // 2) 重载前建立一条既有连接：重载后应继续可用
  auto old_pair = MakeTlsPair(loop, server_ctx, MakeClientCtx(false));
  ASSERT_NE(old_pair.client, nullptr);
  ASSERT_NE(old_pair.server, nullptr);
  old_pair.client->EnableReading();
  old_pair.server->EnableReading();
  ASSERT_TRUE(PumpHandshake(loop, *old_pair.client, *old_pair.server));
  ASSERT_EQ(old_pair.client->handshake_state(), HandshakeState::kOpen);

  // 3) 热加载到 wrong_cert：新连接使用新证书（被 wrong_cert CA 信任）
  ASSERT_TRUE(
      server_ctx->ReloadCertificates(CertPath("wrong_cert.pem"), CertPath("wrong_key.pem")).ok());
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_trust_wrong);
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
    EXPECT_EQ(pair.server->handshake_state(), HandshakeState::kOpen);
  }

  // 4) 既有连接不受影响：加密往返仍正常
  {
    const BufferView msg("still-alive", 11);
    ASSERT_TRUE(old_pair.client->WriteSome(&msg, 1).ok());
    char buf[64] = {};
    ASSERT_TRUE(PumpUntil(
        loop,
        [&] {
          const auto rr = old_pair.server->ReadSome(buf, sizeof(buf));
          return rr.ok() && rr.value() > 0;
        },
        2000));
    EXPECT_EQ(std::string(buf, 11), "still-alive");
  }

  // 5) 非法加载（文件缺失/不匹配）：返回错误，旧配置（wrong_cert）保持生效
  EXPECT_FALSE(
      server_ctx->ReloadCertificates(CertPath("no_such_cert.pem"), CertPath("wrong_key.pem")).ok());
  EXPECT_FALSE(
      server_ctx->ReloadCertificates(CertPath("wrong_cert.pem"), CertPath("test_key.pem")).ok());
  {
    auto pair = MakeTlsPair(loop, server_ctx, client_trust_wrong);
    ASSERT_NE(pair.client, nullptr);
    pair.client->EnableReading();
    pair.server->EnableReading();
    ASSERT_TRUE(PumpHandshake(loop, *pair.client, *pair.server));
    EXPECT_EQ(pair.client->handshake_state(), HandshakeState::kOpen);
  }
  old_pair.client.reset();
  old_pair.server.reset();
}

}  // namespace
}  // namespace netio

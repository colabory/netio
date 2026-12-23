#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "socket_pair_util.h"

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

class ConnectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto pair = MakeConnectedTcpPair();
    ASSERT_TRUE(pair.ok());
    peer_ = std::move(pair.value().first);
    server_side_ = std::move(pair.value().second);
  }

  std::shared_ptr<Connection> CreateConn(const Connection::Options& opts) {
    auto transport = std::make_unique<TcpTransport>(&loop_, std::move(server_side_));
    return Connection::Create(&loop_, std::move(transport), opts);
  }
  std::shared_ptr<Connection> CreateConn() { return CreateConn(Connection::Options{}); }

  EventLoop loop_;
  Socket peer_;
  Socket server_side_;
};

TEST_F(ConnectionTest, CreateOpensAndReadsData) {
  auto conn = CreateConn();
  ASSERT_NE(conn, nullptr);
  EXPECT_EQ(conn->state(), ConnectionState::kOpen);
  EXPECT_FALSE(conn->peer_addr().empty());
  EXPECT_FALSE(conn->local_addr().empty());

  std::string received;
  conn->SetReadCallback(
      [&](Connection*, BufferView data) { received.append(data.data(), data.size()); });

  const auto sent = peer_.Send("hello", 5);
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(loop_, [&] { return received == "hello"; }));
  conn->Close();
}

TEST_F(ConnectionTest, SendFlushesToPeer) {
  auto conn = CreateConn();
  const char payload[] = "abcdef";
  const auto r = conn->Send(BufferView(payload, 6));
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().status, SendResult::Status::kAccepted);

  std::string got;
  char buf[64];
  ASSERT_TRUE(PumpUntil(
      loop_,
      [&] {
        const auto rr = peer_.Recv(buf, sizeof(buf));
        if (rr.ok() && rr.value() > 0) {
          got.append(buf, rr.value());
        }
        return got.size() >= 6;
      },
      1000));
  EXPECT_EQ(got, "abcdef");
  conn->Close();
}

TEST_F(ConnectionTest, CloseCallbackFiresOnceOnLocalClose) {
  auto conn = CreateConn();
  int closes = 0;
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    reason = r;
    ++closes;
  });

  conn->Close();
  EXPECT_EQ(closes, 1);
  EXPECT_EQ(reason, CloseReason::kLocalClose);
  EXPECT_EQ(conn->state(), ConnectionState::kClosed);

  conn->Close();  // 幂等
  EXPECT_EQ(closes, 1);
}

TEST_F(ConnectionTest, PeerCloseInvokesCallbackOnceWithPeerClosed) {
  auto conn = CreateConn();
  std::atomic<int> closes{0};
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    reason = r;
    closes.fetch_add(1);
  });

  peer_.Close();
  ASSERT_TRUE(PumpUntil(loop_, [&] { return closes.load() >= 1; }));
  EXPECT_EQ(closes.load(), 1);
  EXPECT_EQ(reason, CloseReason::kPeerClosed);
  EXPECT_EQ(conn->state(), ConnectionState::kClosed);

  conn->Close();  // 已在关闭后：不应重复回调
  PumpOnce(loop_, 5);
  EXPECT_EQ(closes.load(), 1);
}

TEST_F(ConnectionTest, SendAfterCloseRejected) {
  auto conn = CreateConn();
  conn->Close();
  const auto r = conn->Send(BufferView("x", 1));
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().status, SendResult::Status::kRejected);
  EXPECT_EQ(r.value().error.code, ErrorCode::kConnectionClosed);
}

TEST_F(ConnectionTest, RejectPolicyReturnsQueueFullWhenBackpressured) {
  Connection::Options opts;
  opts.write_queue.high_watermark = 64 * 1024;
  opts.write_queue.low_watermark = 16 * 1024;
  opts.write_queue.policy = BackpressurePolicy::kReject;
  auto conn = CreateConn(opts);

  std::vector<char> chunk(64 * 1024, 'x');
  bool rejected = false;
  for (int i = 0; i < 20000 && !rejected; ++i) {
    const auto r = conn->Send(BufferView(chunk.data(), chunk.size()));
    ASSERT_TRUE(r.ok());
    if (r.value().status == SendResult::Status::kRejected) {
      rejected = true;
      EXPECT_EQ(r.value().error.code, ErrorCode::kQueueFull);
    }
  }
  EXPECT_TRUE(rejected);
  conn->Close();
}

TEST_F(ConnectionTest, DropOldestPolicyKeepsQueueBounded) {
  Connection::Options opts;
  opts.write_queue.high_watermark = 64 * 1024;
  opts.write_queue.low_watermark = 16 * 1024;
  opts.write_queue.policy = BackpressurePolicy::kDropOldest;
  auto conn = CreateConn(opts);

  std::vector<char> chunk(64 * 1024, 'y');
  bool any_rejected = false;
  for (int i = 0; i < 2000; ++i) {
    const auto r = conn->Send(BufferView(chunk.data(), chunk.size()));
    ASSERT_TRUE(r.ok());
    if (r.value().status == SendResult::Status::kRejected) {
      any_rejected = true;
    }
  }
  EXPECT_FALSE(any_rejected);
  EXPECT_LE(conn->WriteQueueBytes(), opts.write_queue.high_watermark);
  conn->Close();
}

TEST_F(ConnectionTest, GracefulCloseFlushesQueuedDataThenCloses) {
  Connection::Options opts;
  opts.write_queue.high_watermark = 1u << 20;
  opts.write_queue.low_watermark = 256u << 10;
  opts.write_queue.policy = BackpressurePolicy::kReject;
  auto conn = CreateConn(opts);

  std::size_t accepted_bytes = 0;
  std::vector<char> chunk(64 * 1024, 'p');
  for (int i = 0; i < 400; ++i) {
    const auto r = conn->Send(BufferView(chunk.data(), chunk.size()));
    ASSERT_TRUE(r.ok());
    if (r.value().status == SendResult::Status::kRejected) {
      break;
    }
    accepted_bytes += chunk.size();
  }
  ASSERT_GT(accepted_bytes, 64u * 1024u);

  bool closed_flag = false;
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    closed_flag = true;
    reason = r;
  });
  conn->GracefulClose();

  std::vector<char> rbuf(64 * 1024);
  std::size_t received = 0;
  ASSERT_TRUE(PumpUntil(
      loop_,
      [&] {
        for (;;) {
          const auto rr = peer_.Recv(rbuf.data(), rbuf.size());
          if (!rr.ok() || rr.value() == 0) {
            break;
          }
          received += rr.value();
        }
        return closed_flag && received >= accepted_bytes;
      },
      5000));
  EXPECT_TRUE(closed_flag);
  EXPECT_EQ(reason, CloseReason::kLocalClose);
  EXPECT_EQ(received, accepted_bytes);
  EXPECT_EQ(conn->state(), ConnectionState::kClosed);
}

TEST_F(ConnectionTest, PauseReadingStopsReadEventsUntilResumed) {
  auto conn = CreateConn();
  std::string received;
  conn->SetReadCallback([&](Connection*, BufferView d) { received.append(d.data(), d.size()); });

  conn->PauseReading();
  const auto sent = peer_.Send("x", 1);
  ASSERT_TRUE(sent.ok());
  PumpOnce(loop_, 30);
  EXPECT_TRUE(received.empty());

  conn->ResumeReading();
  ASSERT_TRUE(PumpUntil(loop_, [&] { return received == "x"; }));
  conn->Close();
}

TEST_F(ConnectionTest, IdleTimeoutClosesConnection) {
  Connection::Options opts;
  opts.idle_timeout = milliseconds(40);
  auto conn = CreateConn(opts);

  bool closed_flag = false;
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    closed_flag = true;
    reason = r;
  });

  ASSERT_TRUE(PumpUntil(loop_, [&] { return closed_flag; }, 2000));
  EXPECT_EQ(reason, CloseReason::kIdleTimeout);
  EXPECT_EQ(conn->state(), ConnectionState::kClosed);
}

TEST_F(ConnectionTest, CloseSlowPolicyClosesStalledConnection) {
  Connection::Options opts;
  opts.write_queue.high_watermark = 64 * 1024;
  opts.write_queue.low_watermark = 16 * 1024;
  opts.write_queue.policy = BackpressurePolicy::kCloseSlow;
  opts.close_slow_timeout = milliseconds(60);
  auto conn = CreateConn(opts);

  std::vector<char> chunk(64 * 1024, 'z');
  bool above = false;
  for (int i = 0; i < 20000 && !above; ++i) {
    const auto r = conn->Send(BufferView(chunk.data(), chunk.size()));
    ASSERT_TRUE(r.ok());
    ASSERT_NE(r.value().status, SendResult::Status::kRejected);
    if (conn->WriteQueueBytes() >= opts.write_queue.high_watermark) {
      above = true;
    }
  }
  ASSERT_TRUE(above);

  bool closed_flag = false;
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    closed_flag = true;
    reason = r;
  });

  ASSERT_TRUE(PumpUntil(loop_, [&] { return closed_flag; }, 2000));
  EXPECT_EQ(reason, CloseReason::kSlowClient);
}

TEST_F(ConnectionTest, CrossThreadSendDeliversData) {
  auto conn = CreateConn();

  std::thread t([&] {
    const auto r = conn->Send(BufferView("cross", 5));
    EXPECT_TRUE(r.ok());
    EXPECT_EQ(r.value().status, SendResult::Status::kBuffered);
  });
  t.join();

  std::string got;
  char buf[32];
  ASSERT_TRUE(PumpUntil(
      loop_,
      [&] {
        const auto rr = peer_.Recv(buf, sizeof(buf));
        if (rr.ok() && rr.value() > 0) {
          got.append(buf, rr.value());
        }
        return got.size() >= 5;
      },
      2000));
  EXPECT_EQ(got, "cross");
  conn->Close();
}

TEST_F(ConnectionTest, IdsAreUniqueAndAddressesAvailable) {
  auto a = CreateConn();
  auto transport_b = std::make_unique<TcpTransport>(&loop_, std::move(peer_));
  auto b = Connection::Create(&loop_, std::move(transport_b));
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(a->state(), ConnectionState::kOpen);
  EXPECT_EQ(b->state(), ConnectionState::kOpen);
  EXPECT_NE(a->id(), b->id());
  a->Close();
  b->Close();
}

TEST_F(ConnectionTest, ContextRoundTrip) {
  auto conn = CreateConn();
  struct MyCtx {
    int value = 0;
  };
  auto ctx = std::make_shared<MyCtx>();
  ctx->value = 7;
  conn->SetContext(ctx);
  ASSERT_NE(conn->GetContext<MyCtx>(), nullptr);
  EXPECT_EQ(conn->GetContext<MyCtx>()->value, 7);
  conn->Close();
}

TEST_F(ConnectionTest, CloseCallbackRunsWithConnectionTraceContext) {
  auto conn = CreateConn();
  TraceContext seen;
  conn->SetCloseCallback([&](Connection*, CloseReason) { seen = TraceScope::Current(); });
  conn->Close();
  EXPECT_EQ(seen, conn->trace_context());
}

TEST_F(ConnectionTest, ReadCallbackRunsWithConnectionTraceContext) {
  auto conn = CreateConn();
  ASSERT_TRUE(conn->trace_context().valid());

  TraceContext seen;
  conn->SetReadCallback([&](Connection* c, BufferView) {
    seen = TraceScope::Current();
    EXPECT_EQ(seen, c->trace_context());
  });
  const auto sent = peer_.Send("t", 1);
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(loop_, [&] { return seen.valid(); }));
  conn->Close();
}

TEST_F(ConnectionTest, ReadExecutorReceivesCopiedData) {
  Connection::Options opts;
  opts.read_executor = [this](std::function<void()> fn) { return loop_.Post(std::move(fn)).ok(); };
  auto conn = CreateConn(opts);

  std::string received;
  conn->SetReadCallback([&](Connection*, BufferView d) { received.append(d.data(), d.size()); });
  const auto sent = peer_.Send("deferred", 8);
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(loop_, [&] { return received == "deferred"; }));
  conn->Close();
}

TEST_F(ConnectionTest, ReadExecutorRejectionClosesWithResourceExhausted) {
  Connection::Options opts;
  opts.read_executor = [](std::function<void()>) { return false; };
  auto conn = CreateConn(opts);

  bool closed = false;
  CloseReason reason = CloseReason::kError;
  conn->SetCloseCallback([&](Connection*, CloseReason r) {
    closed = true;
    reason = r;
  });
  int read_calls = 0;
  conn->SetReadCallback([&](Connection*, BufferView) { ++read_calls; });

  const auto sent = peer_.Send("x", 1);
  ASSERT_TRUE(sent.ok());
  ASSERT_TRUE(PumpUntil(loop_, [&] { return closed; }));
  EXPECT_EQ(reason, CloseReason::kResourceExhausted);
  EXPECT_EQ(read_calls, 0);
}

}  // namespace
}  // namespace netio

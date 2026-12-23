#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connector.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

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

TEST(ConnectorTest, InvalidAddressReportsError) {
  EventLoop loop;
  Connector connector(&loop, "bad-addr");
  bool called = false;
  Error err;
  connector.Start(
      [&](Result<Socket> r) {
        called = true;
        if (!r.ok()) {
          err = r.error();
        }
      },
      milliseconds(100));
  ASSERT_TRUE(PumpUntil(loop, [&] { return called; }));
  EXPECT_EQ(err.code, ErrorCode::kInvalidArgument);
}

TEST(ConnectorTest, ConnectSuccessAndDataExchangeWorks) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<Socket> accepted;
  ASSERT_TRUE(
      acceptor.Start([&](Socket s, const std::string&) { accepted.push_back(std::move(s)); }).ok());

  Connector connector(&loop, acceptor.listen_addr());
  Result<Socket> result = Error{ErrorCode::kInvalidState, 0, "no result yet"};
  bool called = false;
  connector.Start(
      [&](Result<Socket> r) {
        result = std::move(r);
        called = true;
      },
      milliseconds(1000));

  ASSERT_TRUE(PumpUntil(loop, [&] { return called; }));
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().valid());
  EXPECT_FALSE(connector.in_progress());

  ASSERT_TRUE(PumpUntil(loop, [&] { return accepted.size() == 1u; }, 500));
  ASSERT_EQ(accepted.size(), 1u);

  const auto sent = result.value().Send("ping", 4);
  ASSERT_TRUE(sent.ok());
  char buf[8] = {};
  bool got = false;
  PumpUntil(
      loop,
      [&] {
        const auto rr = accepted[0].Recv(buf, sizeof(buf));
        if (rr.ok() && rr.value() == 4u) {
          got = true;
          return true;
        }
        return false;
      },
      500);
  EXPECT_TRUE(got);
  EXPECT_EQ(std::string(buf, 4), "ping");

  acceptor.Stop();
}

TEST(ConnectorTest, ConnectionRefusedReportsError) {
  EventLoop loop;
  // 取一个已关闭的本地端口
  auto probe = Socket::CreateTcp();
  ASSERT_TRUE(probe.ok());
  const auto bind_addr = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(bind_addr.ok());
  ASSERT_TRUE(probe.value().Bind(bind_addr.value()).ok());
  const auto local = probe.value().LocalAddr();
  ASSERT_TRUE(local.ok());
  probe.value().Close();

  Connector connector(&loop, FormatIpv4Endpoint(local.value()));
  bool called = false;
  bool ok_flag = true;
  Error err;
  connector.Start(
      [&](Result<Socket> r) {
        called = true;
        ok_flag = r.ok();
        if (!r.ok()) {
          err = r.error();
        }
      },
      milliseconds(2000));

  ASSERT_TRUE(PumpUntil(loop, [&] { return called; }));
  EXPECT_FALSE(ok_flag);
  EXPECT_FALSE(err.ok());
}

TEST(ConnectorTest, TimeoutOrImmediateFailureOnUnreachableAddress) {
  EventLoop loop;
  Connector connector(&loop, "192.0.2.1:9");  // TEST-NET-1
  bool called = false;
  bool ok_flag = true;
  Error err;
  connector.Start(
      [&](Result<Socket> r) {
        called = true;
        ok_flag = r.ok();
        if (!r.ok()) {
          err = r.error();
        }
      },
      milliseconds(60));

  ASSERT_TRUE(PumpUntil(loop, [&] { return called; }, 3000));
  if (!ok_flag) {
    EXPECT_TRUE(err.code == ErrorCode::kTimeout || err.code == ErrorCode::kSystemError);
  }
}

TEST(ConnectorTest, CancelPreventsCallback) {
  EventLoop loop;
  Connector connector(&loop, "192.0.2.1:9");
  int calls = 0;
  connector.Start([&](Result<Socket>) { ++calls; }, milliseconds(200));
  connector.Cancel();
  EXPECT_FALSE(connector.in_progress());

  for (int i = 0; i < 30; ++i) {
    const auto r = loop.ScheduleTimer(milliseconds(2), [] {});
    ASSERT_TRUE(r.ok());
    loop.RunOnce();
  }
  EXPECT_EQ(calls, 0);
}

TEST(ConnectorTest, StartWhileInProgressReportsInvalidState) {
  EventLoop loop;
  Connector connector(&loop, "192.0.2.1:9");
  connector.Start([](Result<Socket>) {}, milliseconds(200));
  ASSERT_TRUE(connector.in_progress());

  bool called = false;
  Error err;
  connector.Start(
      [&](Result<Socket> r) {
        called = true;
        if (!r.ok()) {
          err = r.error();
        }
      },
      milliseconds(100));
  ASSERT_TRUE(PumpUntil(loop, [&] { return called; }, 500));
  EXPECT_EQ(err.code, ErrorCode::kInvalidState);
  connector.Cancel();
}

}  // namespace
}  // namespace netio

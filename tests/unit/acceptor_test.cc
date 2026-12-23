#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

// 驱动一次 RunOnce：用短定时器保证 epoll_wait 有超时（事件就绪时会提前返回）。
void PumpOnce(EventLoop& loop, int ms = 15) {
  const auto r = loop.ScheduleTimer(milliseconds(ms), [] {});
  ASSERT_TRUE(r.ok());
  loop.RunOnce();
}

TEST(AcceptorTest, StartWithInvalidAddrFails) {
  EventLoop loop;
  Acceptor acceptor(&loop, "not-an-address");
  const auto r = acceptor.Start([](Socket, const std::string&) {});
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(acceptor.is_listening());
}

TEST(AcceptorTest, StartTwiceReturnsInvalidState) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  ASSERT_TRUE(acceptor.Start([](Socket, const std::string&) {}).ok());
  const auto r = acceptor.Start([](Socket, const std::string&) {});
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidState);
  acceptor.Stop();
}

TEST(AcceptorTest, AcceptLoopbackConnectionAndExchangeData) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<Socket> accepted;
  std::vector<std::string> peers;

  ASSERT_TRUE(acceptor
                  .Start([&](Socket s, const std::string& peer) {
                    accepted.push_back(std::move(s));
                    peers.push_back(peer);
                  })
                  .ok());
  EXPECT_TRUE(acceptor.is_listening());
  EXPECT_NE(acceptor.fd(), -1);
  EXPECT_NE(acceptor.listen_addr(), "127.0.0.1:0");

  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());
  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

  PumpOnce(loop, 50);
  ASSERT_EQ(accepted.size(), 1u);
  ASSERT_EQ(peers.size(), 1u);
  EXPECT_EQ(peers[0].rfind("127.0.0.1:", 0), 0u);

  // 收发验证
  const auto sent = client.value().Send("hi", 2);
  ASSERT_TRUE(sent.ok());
  ASSERT_EQ(sent.value(), 2u);
  char buf[8] = {};
  bool got = false;
  for (int i = 0; i < 500 && !got; ++i) {
    const auto r = accepted[0].Recv(buf, sizeof(buf));
    if (r.ok() && r.value() == 2u) {
      got = true;
      break;
    }
    PumpOnce(loop, 2);
  }
  ASSERT_TRUE(got);
  EXPECT_EQ(std::string(buf, 2), "hi");

  acceptor.Stop();
  EXPECT_FALSE(acceptor.is_listening());
  EXPECT_EQ(acceptor.fd(), -1);
}

TEST(AcceptorTest, PauseBlocksAcceptUntilResume) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<Socket> accepted;

  ASSERT_TRUE(
      acceptor.Start([&](Socket s, const std::string&) { accepted.push_back(std::move(s)); }).ok());
  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());

  acceptor.PauseAccept();
  ASSERT_TRUE(acceptor.paused());

  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);

  PumpOnce(loop, 30);  // 暂停期间：连接就绪但不 accept
  EXPECT_TRUE(accepted.empty());

  acceptor.ResumeAccept();
  EXPECT_FALSE(acceptor.paused());
  PumpOnce(loop, 30);
  EXPECT_EQ(accepted.size(), 1u);

  acceptor.Stop();
}

TEST(AcceptorTest, StopStopsAccepting) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::vector<Socket> accepted;
  ASSERT_TRUE(
      acceptor.Start([&](Socket s, const std::string&) { accepted.push_back(std::move(s)); }).ok());
  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());
  acceptor.Stop();
  EXPECT_FALSE(acceptor.is_listening());

  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  // 已关闭监听：连接应失败（RST）或不产生 accept
  PumpOnce(loop, 30);
  EXPECT_TRUE(accepted.empty());
  EXPECT_TRUE(!cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
}

TEST(AcceptorTest, RestartAfterStopOnEphemeralPort) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  ASSERT_TRUE(acceptor.Start([](Socket, const std::string&) {}).ok());
  const std::string first_addr = acceptor.listen_addr();
  acceptor.Stop();
  EXPECT_TRUE(acceptor.listen_addr() == "127.0.0.1:0");

  ASSERT_TRUE(acceptor.Start([](Socket, const std::string&) {}).ok());
  EXPECT_TRUE(acceptor.is_listening());
  EXPECT_FALSE(acceptor.listen_addr().empty());
  EXPECT_NE(acceptor.listen_addr(), "127.0.0.1:0");
  (void)first_addr;
  acceptor.Stop();
}

}  // namespace
}  // namespace netio

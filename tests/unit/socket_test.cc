#include <gtest/gtest.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>

#include <chrono>
#include <string>
#include <thread>
#include <utility>

#include "netio/net/socket.h"

namespace netio {
namespace {

template <typename Fn>
bool WaitUntil(Fn&& fn) {
  for (int i = 0; i < 2000; ++i) {
    if (fn()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

TEST(SocketTest, ParseAndFormatEndpoint) {
  const auto addr = ParseIpv4Endpoint("127.0.0.1:8080");
  ASSERT_TRUE(addr.ok());
  EXPECT_EQ(addr.value().sin_family, AF_INET);
  EXPECT_EQ(ntohs(addr.value().sin_port), 8080);
  EXPECT_EQ(FormatIpv4Endpoint(addr.value()), "127.0.0.1:8080");

  const auto wildcard = ParseIpv4Endpoint("0.0.0.0:0");
  ASSERT_TRUE(wildcard.ok());
  EXPECT_EQ(ntohs(wildcard.value().sin_port), 0);
}

TEST(SocketTest, ParseEndpointRejectsMalformedInput) {
  EXPECT_FALSE(ParseIpv4Endpoint("127.0.0.1").ok());
  EXPECT_FALSE(ParseIpv4Endpoint(":80").ok());
  EXPECT_FALSE(ParseIpv4Endpoint("127.0.0.1:").ok());
  EXPECT_FALSE(ParseIpv4Endpoint("999.1.1.1:80").ok());
  EXPECT_FALSE(ParseIpv4Endpoint("localhost:80").ok());
  EXPECT_FALSE(ParseIpv4Endpoint("127.0.0.1:70000").ok());
  EXPECT_FALSE(ParseIpv4Endpoint("127.0.0.1:8a").ok());
}

TEST(SocketTest, CreateTcpIsNonBlockingAndCloexec) {
  auto sock = Socket::CreateTcp();
  ASSERT_TRUE(sock.ok());
  const int fd = sock.value().fd();
  ASSERT_GE(fd, 0);

  const int flags = ::fcntl(fd, F_GETFL, 0);
  ASSERT_GE(flags, 0);
  EXPECT_NE(flags & O_NONBLOCK, 0);

  const int fd_flags = ::fcntl(fd, F_GETFD, 0);
  ASSERT_GE(fd_flags, 0);
  EXPECT_NE(fd_flags & FD_CLOEXEC, 0);

  sock.value().Close();
  EXPECT_FALSE(sock.value().valid());
}

TEST(SocketTest, MoveSemantics) {
  auto a = Socket::CreateTcp();
  ASSERT_TRUE(a.ok());
  const int raw = a.value().fd();

  Socket b(std::move(a.value()));
  EXPECT_TRUE(b.valid());
  EXPECT_EQ(b.fd(), raw);
  EXPECT_FALSE(a.value().valid());

  const int raw2 = b.fd();
  auto c = Socket::CreateTcp();
  ASSERT_TRUE(c.ok());
  const int c_raw = c.value().fd();
  c.value() = std::move(b);
  EXPECT_EQ(c.value().fd(), raw2);
  EXPECT_FALSE(b.valid());
  // 原 c 的 fd 已被关闭
  EXPECT_EQ(::fcntl(c_raw, F_GETFD, 0), -1);

  const int released = c.value().Release();
  EXPECT_EQ(released, raw2);
  EXPECT_FALSE(c.value().valid());
  if (released >= 0) {
    ::close(released);
  }
}

TEST(SocketTest, SetOptionsReturnOk) {
  auto sock = Socket::CreateTcp();
  ASSERT_TRUE(sock.ok());
  EXPECT_TRUE(sock.value().SetNonBlocking(true).ok());
  EXPECT_TRUE(sock.value().SetNonBlocking(false).ok());
  EXPECT_TRUE(sock.value().SetReuseAddr(true).ok());
  EXPECT_TRUE(sock.value().SetReusePort(true).ok());
  EXPECT_TRUE(sock.value().SetNoDelay(true).ok());
}

TEST(SocketTest, AcceptWithoutPendingReturnsWouldBlock) {
  auto listener = Socket::CreateTcp();
  ASSERT_TRUE(listener.ok());
  const auto addr = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(addr.ok());
  ASSERT_TRUE(listener.value().Bind(addr.value()).ok());
  ASSERT_TRUE(listener.value().Listen(16).ok());

  const auto accepted = listener.value().Accept();
  ASSERT_FALSE(accepted.ok());
  EXPECT_EQ(accepted.error().code, ErrorCode::kWouldBlock);
}

TEST(SocketTest, LoopbackConnectAcceptSendRecv) {
  auto listener = Socket::CreateTcp();
  ASSERT_TRUE(listener.ok());
  Socket& l = listener.value();
  ASSERT_TRUE(l.SetReuseAddr(true).ok());
  const auto bind_addr = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(bind_addr.ok());
  ASSERT_TRUE(l.Bind(bind_addr.value()).ok());
  ASSERT_TRUE(l.Listen(16).ok());

  const auto local = l.LocalAddr();
  ASSERT_TRUE(local.ok());
  EXPECT_NE(ntohs(local.value().sin_port), 0);

  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  Socket& c = client.value();
  const auto connect_result = c.Connect(local.value());
  const bool started = connect_result.ok() || connect_result.error().code == ErrorCode::kWouldBlock;
  ASSERT_TRUE(started);

  Socket conn;
  std::string peer;
  const bool accepted = WaitUntil([&] {
    auto a = l.Accept(&peer);
    if (a.ok()) {
      conn = std::move(a.value());
      return true;
    }
    return false;
  });
  ASSERT_TRUE(accepted);
  EXPECT_EQ(peer.rfind("127.0.0.1:", 0), 0u);

  const auto sent = c.Send("ping", 4);
  ASSERT_TRUE(sent.ok());
  ASSERT_EQ(sent.value(), 4u);

  char buf[8] = {};
  const bool got_data = WaitUntil([&] {
    const auto r = conn.Recv(buf, sizeof(buf));
    return r.ok() && r.value() > 0;
  });
  ASSERT_TRUE(got_data);
  EXPECT_EQ(std::string(buf, 4), "ping");

  ASSERT_TRUE(c.ShutdownWrite().ok());
  const bool got_eof = WaitUntil([&] {
    const auto r = conn.Recv(buf, sizeof(buf));
    return r.ok() && r.value() == 0;
  });
  EXPECT_TRUE(got_eof);
}

TEST(SocketTest, UdpLoopbackSendRecv) {
  auto a = Socket::CreateUdp();
  ASSERT_TRUE(a.ok());
  ASSERT_TRUE(a.value().SetReuseAddr(true).ok());
  const auto any = ParseIpv4Endpoint("127.0.0.1:0");
  ASSERT_TRUE(any.ok());
  ASSERT_TRUE(a.value().Bind(any.value()).ok());
  const auto addr = a.value().LocalAddr();
  ASSERT_TRUE(addr.ok());
  EXPECT_NE(ntohs(addr.value().sin_port), 0);

  auto b = Socket::CreateUdp();
  ASSERT_TRUE(b.ok());
  const auto sent = b.value().SendTo(addr.value(), "dgram", 5);
  ASSERT_TRUE(sent.ok());
  EXPECT_EQ(sent.value(), 5u);

  char buf[16] = {};
  sockaddr_in peer{};
  Result<std::size_t> got = Error{ErrorCode::kWouldBlock, 0, nullptr};
  ASSERT_TRUE(WaitUntil([&] {
    got = a.value().RecvFrom(buf, sizeof(buf), &peer);
    return got.ok();
  }));
  EXPECT_EQ(std::string(buf, got.value()), "dgram");
  const auto b_addr = b.value().LocalAddr();
  ASSERT_TRUE(b_addr.ok());
  EXPECT_EQ(peer.sin_port, b_addr.value().sin_port);

  // 非阻塞空读 → kWouldBlock
  const auto empty = a.value().RecvFrom(buf, sizeof(buf));
  ASSERT_FALSE(empty.ok());
  EXPECT_EQ(empty.error().code, ErrorCode::kWouldBlock);
}

}  // namespace
}  // namespace netio

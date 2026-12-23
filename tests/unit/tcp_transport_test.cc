#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

#include "contract/transport_contract.h"
#include "mock_poller.h"
#include "netio/core/event_loop.h"
#include "netio/net/tcp_transport.h"
#include "socket_pair_util.h"

namespace netio {
namespace {

TEST(TcpTransportContractTest, ReadWriteShutdownAndBackpressure) {
  EventLoop loop;
  auto pair = MakeConnectedTcpPair();
  ASSERT_TRUE(pair.ok());
  contract::RunTransportContract<TcpTransport>(&loop, std::move(pair.value().first),
                                               std::move(pair.value().second));
}

TEST(TcpTransportInterestTest, EnableDisableMapsToPollerEvents) {
  auto mock = std::make_unique<MockPoller>();
  MockPoller* const m = mock.get();
  FakeClock clock;
  EventLoop loop(std::move(mock), &clock);

  int fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), 0);

  TcpTransport t(&loop, Socket(fds[0]));
  t.SetReadCallback([] {});
  t.SetWriteCallback([] {});
  t.SetErrorCallback([] {});
  t.SetHangupCallback([] {});

  t.EnableReading();
  EXPECT_TRUE(m->Has(fds[0]));
  EXPECT_EQ(m->EventsOf(fds[0]), Poller::kReadable);

  t.EnableWriting();
  EXPECT_EQ(m->EventsOf(fds[0]), Poller::kReadable | Poller::kWritable);

  t.DisableReading();
  EXPECT_EQ(m->EventsOf(fds[0]), Poller::kWritable);

  t.DisableWriting();
  EXPECT_FALSE(m->Has(fds[0]));

  t.Close();
  ::close(fds[1]);
}

TEST(TcpTransportInterestTest, MockInjectedEventsInvokeCallbacks) {
  auto mock = std::make_unique<MockPoller>();
  MockPoller* const m = mock.get();
  FakeClock clock;
  EventLoop loop(std::move(mock), &clock);

  int fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), 0);

  TcpTransport t(&loop, Socket(fds[0]));
  int reads = 0;
  int writes = 0;
  int errors = 0;
  int hangups = 0;
  t.SetReadCallback([&] { ++reads; });
  t.SetWriteCallback([&] { ++writes; });
  t.SetErrorCallback([&] { ++errors; });
  t.SetHangupCallback([&] { ++hangups; });
  t.EnableReading();
  t.EnableWriting();

  m->Inject(fds[0], Poller::kReadable);
  loop.RunOnce();
  EXPECT_EQ(reads, 1);

  m->Inject(fds[0], Poller::kWritable);
  loop.RunOnce();
  EXPECT_EQ(writes, 1);

  m->Inject(fds[0], Poller::kError);
  loop.RunOnce();
  EXPECT_EQ(errors, 1);

  m->Inject(fds[0], Poller::kHangup);
  loop.RunOnce();
  EXPECT_EQ(hangups, 1);

  t.Close();
  ::close(fds[1]);
}

TEST(TcpTransportFileTest, SendFileTransfersContentToPeer) {
  EventLoop loop;
  auto pair = MakeConnectedTcpPair();
  ASSERT_TRUE(pair.ok());
  auto a = std::make_unique<TcpTransport>(&loop, std::move(pair.value().first));
  Socket peer = std::move(pair.value().second);

  const std::string path = "/tmp/netio_sendfile_test.bin";
  const std::string content(64 * 1024, 'F');
  {
    std::ofstream out(path, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  const int fd = ::open(path.c_str(), O_RDONLY);
  ASSERT_GE(fd, 0);

  std::int64_t offset = 0;
  std::string received;
  char buf[64 * 1024];
  // 循环 sendfile + 对端读取（避免发送缓冲满）
  for (int guard = 0; guard < 10000 && received.size() < content.size(); ++guard) {
    if (offset < static_cast<std::int64_t>(content.size())) {
      const auto w = a->SendFile(fd, &offset, content.size() - static_cast<std::size_t>(offset));
      ASSERT_TRUE(w.ok());
    }
    for (;;) {
      const auto r = peer.Recv(buf, sizeof(buf));
      if (r.ok() && r.value() > 0) {
        received.append(buf, r.value());
      } else {
        break;
      }
    }
  }
  ::close(fd);
  std::remove(path.c_str());
  ASSERT_TRUE(loop.ScheduleTimer(std::chrono::milliseconds(50), [] {}).ok());
  loop.RunOnce();
  // 收尾读取
  while (received.size() < content.size()) {
    const auto r = peer.Recv(buf, sizeof(buf));
    if (r.ok() && r.value() > 0) {
      received.append(buf, r.value());
    } else {
      break;
    }
  }
  EXPECT_EQ(offset, static_cast<std::int64_t>(content.size()));
  EXPECT_EQ(received.size(), content.size());
  EXPECT_EQ(received, content);
  a->Close();
}

TEST(TcpTransportInterestTest, ReadSomeRejectsNullBuffer) {
  auto mock = std::make_unique<MockPoller>();
  FakeClock clock;
  EventLoop loop(std::move(mock), &clock);

  int fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), 0);

  TcpTransport t(&loop, Socket(fds[0]));
  EXPECT_EQ(t.ReadSome(nullptr, 4).error().code, ErrorCode::kInvalidArgument);
  t.Close();
  ::close(fds[1]);
}

}  // namespace
}  // namespace netio

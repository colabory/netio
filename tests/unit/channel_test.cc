#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "mock_poller.h"
#include "netio/core/channel.h"
#include "netio/core/event_loop.h"

namespace netio {
namespace {

class ChannelTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockPoller>();
    mock_ = mock.get();
    loop_ = std::make_unique<EventLoop>(std::move(mock), &clock_);
  }

  int NextFd() { return next_fd_++; }

  FakeClock clock_;
  MockPoller* mock_ = nullptr;
  std::unique_ptr<EventLoop> loop_;
  int next_fd_ = 10;
};

TEST_F(ChannelTest, EnableReadingRegistersAndDisableUnregisters) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);

  ch.EnableReading();
  EXPECT_TRUE(mock_->Has(fd));
  EXPECT_EQ(mock_->EventsOf(fd), Poller::kReadable);
  EXPECT_TRUE(ch.is_reading());

  ch.EnableWriting();
  EXPECT_EQ(mock_->EventsOf(fd), Poller::kReadable | Poller::kWritable);
  EXPECT_TRUE(ch.is_writing());

  ch.DisableReading();
  EXPECT_EQ(mock_->EventsOf(fd), Poller::kWritable);

  ch.DisableAll();
  EXPECT_FALSE(mock_->Has(fd));
  EXPECT_FALSE(ch.is_reading());
  EXPECT_FALSE(ch.is_writing());
}

TEST_F(ChannelTest, StartWritingRegisters) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  ch.EnableWriting();
  EXPECT_TRUE(mock_->Has(fd));
  EXPECT_EQ(mock_->EventsOf(fd), Poller::kWritable);
}

TEST_F(ChannelTest, CallbacksInvokedByRevents) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  std::vector<std::string> calls;
  ch.SetErrorCallback([&] { calls.emplace_back("error"); });
  ch.SetReadCallback([&] { calls.emplace_back("read"); });
  ch.SetWriteCallback([&] { calls.emplace_back("write"); });
  ch.SetCloseCallback([&] { calls.emplace_back("close"); });

  ch.HandleEvent(Poller::kReadable);
  EXPECT_EQ(calls, (std::vector<std::string>{"read"}));

  calls.clear();
  ch.HandleEvent(Poller::kError | Poller::kReadable | Poller::kWritable | Poller::kHangup);
  EXPECT_EQ(calls, (std::vector<std::string>{"error", "read", "write", "close"}));
}

TEST_F(ChannelTest, RemoveSuppressesCallbacks) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  int calls = 0;
  ch.SetReadCallback([&] { ++calls; });
  ch.EnableReading();
  ch.Remove();
  EXPECT_FALSE(mock_->Has(fd));

  ch.HandleEvent(Poller::kReadable);
  EXPECT_EQ(calls, 0);
}

TEST_F(ChannelTest, DestructorUnregistersFromPoller) {
  const int fd = NextFd();
  {
    Channel ch(loop_.get(), fd);
    ch.EnableReading();
    EXPECT_TRUE(mock_->Has(fd));
  }
  EXPECT_FALSE(mock_->Has(fd));
}

TEST_F(ChannelTest, CallbackCanRemoveChannelMidDispatch) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  int read_calls = 0;
  int close_calls = 0;
  ch.SetReadCallback([&] {
    ++read_calls;
    ch.Remove();  // 读回调内移除：后续回调不应触发
  });
  ch.SetCloseCallback([&] { ++close_calls; });
  ch.EnableReading();

  ch.HandleEvent(Poller::kReadable | Poller::kHangup);
  EXPECT_EQ(read_calls, 1);
  EXPECT_EQ(close_calls, 0);
}

TEST_F(ChannelTest, ExpiredTieIgnoresEvents) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  auto owner = std::make_shared<int>(1);
  ch.Tie(owner);
  int calls = 0;
  ch.SetReadCallback([&] { ++calls; });

  owner.reset();
  ch.HandleEvent(Poller::kReadable);
  EXPECT_EQ(calls, 0);
}

TEST_F(ChannelTest, TieKeepsOwnerAliveDuringDispatch) {
  const int fd = NextFd();
  Channel ch(loop_.get(), fd);
  auto owner = std::make_shared<int>(7);
  std::weak_ptr<int> weak = owner;
  ch.Tie(owner);
  int calls = 0;
  ch.SetReadCallback([&] {
    ++calls;
    owner.reset();  // 回调内释放外部引用；guard 仍保证 dispatch 期间有效
  });

  ch.HandleEvent(Poller::kReadable);
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(weak.expired());
}

TEST_F(ChannelTest, NullLoopChannelOnlyTracksInterest) {
  Channel ch(nullptr, 99);
  ch.EnableReading();
  EXPECT_TRUE(ch.is_reading());
  EXPECT_FALSE(ch.added());
  int calls = 0;
  ch.SetReadCallback([&] { ++calls; });
  ch.HandleEvent(Poller::kReadable);
  EXPECT_EQ(calls, 1);
}

}  // namespace
}  // namespace netio

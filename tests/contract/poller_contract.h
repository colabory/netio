// Poller 契约测试（T017/T020）：所有 Poller 实现（Mock / epoll / io_uring）必须通过。
#pragma once

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <memory>
#include <vector>

#include "netio/core/poller.h"

namespace netio {
namespace contract {

template <typename PollerT>
void RunPollerContract() {
  auto poller = std::make_unique<PollerT>();
  int dummy_channel_storage = 0;
  Channel* const ch = reinterpret_cast<Channel*>(&dummy_channel_storage);

  int fds[2] = {-1, -1};
  ASSERT_EQ(::pipe2(fds, O_NONBLOCK | O_CLOEXEC), 0);

  // Add + 重复 Add
  ASSERT_TRUE(poller->Add(fds[0], Poller::kReadable, ch).ok());
  const auto dup = poller->Add(fds[0], Poller::kReadable, ch);
  ASSERT_FALSE(dup.ok());
  EXPECT_EQ(dup.error().code, ErrorCode::kInvalidState);

  // 无数据时不产生事件
  std::vector<Poller::Event> out;
  auto n = poller->Wait(30, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);
  EXPECT_TRUE(out.empty());

  // 写数据后可读事件被上报，且带正确的 channel
  ASSERT_EQ(::write(fds[1], "x", 1), 1);
  out.clear();
  n = poller->Wait(500, &out);
  ASSERT_TRUE(n.ok());
  ASSERT_GE(n.value(), 1);
  bool found = false;
  for (const auto& ev : out) {
    if (ev.fd == fds[0]) {
      found = true;
      EXPECT_NE(ev.events & Poller::kReadable, 0u);
      EXPECT_EQ(ev.channel, ch);
    }
  }
  EXPECT_TRUE(found);

  // 读走数据后不再有事件
  char buf[4];
  ASSERT_GT(::read(fds[0], buf, sizeof(buf)), 0);
  out.clear();
  n = poller->Wait(30, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);

  // Mod 修改关注事件 + Del 移除
  ASSERT_TRUE(poller->Mod(fds[0], Poller::kWritable, ch).ok());
  ASSERT_TRUE(poller->Del(fds[0]).ok());
  EXPECT_EQ(poller->Mod(fds[0], Poller::kReadable, ch).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(poller->Del(fds[0]).error().code, ErrorCode::kInvalidArgument);

  // 已移除的 fd 不再上报
  ASSERT_EQ(::write(fds[1], "y", 1), 1);
  out.clear();
  n = poller->Wait(30, &out);
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(n.value(), 0);

  // 参数校验
  EXPECT_EQ(poller->Add(-1, Poller::kReadable, ch).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(poller->Add(fds[0], Poller::kReadable, nullptr).error().code,
            ErrorCode::kInvalidArgument);

  ::close(fds[0]);
  ::close(fds[1]);
}

}  // namespace contract
}  // namespace netio

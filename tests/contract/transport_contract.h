// Transport 契约测试（T017/T030）：所有 Transport 实现（TCP / io_uring / TLS 装饰器）必须通过。
// 调用方传入一对已连接 socket 与驱动用 EventLoop（单线程用 RunOnce 驱动）。
#pragma once

#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/net/transport.h"

namespace netio {
namespace contract {

template <typename TransportT>
void RunTransportContract(EventLoop* loop, Socket side_a, Socket side_b) {
  auto a = std::make_unique<TransportT>(loop, std::move(side_a));
  auto b = std::make_unique<TransportT>(loop, std::move(side_b));

  EXPECT_GE(a->fd(), 0);
  EXPECT_EQ(a->loop(), loop);
  EXPECT_FALSE(a->PeerAddr().empty());
  EXPECT_FALSE(a->LocalAddr().empty());

  // 无数据时 ReadSome → kWouldBlock
  char buf[64] = {};
  {
    const auto r = a->ReadSome(buf, sizeof(buf));
    ASSERT_FALSE(r.ok());
    EXPECT_EQ(r.error().code, ErrorCode::kWouldBlock);
  }

  // 可读事件：b 写 → a 的读回调被触发 → a 读到数据
  int a_readable = 0;
  a->SetReadCallback([&] { ++a_readable; });
  a->EnableReading();

  const char payload[] = "hello-transport";
  const BufferView view(payload, sizeof(payload) - 1);
  const auto wr = b->WriteSome(&view, 1);
  ASSERT_TRUE(wr.ok());
  ASSERT_EQ(wr.value(), sizeof(payload) - 1);

  loop->RunOnce();  // 驱动一次 epoll：a 可读
  ASSERT_GE(a_readable, 1);
  const auto rd = a->ReadSome(buf, sizeof(buf));
  ASSERT_TRUE(rd.ok());
  ASSERT_EQ(rd.value(), sizeof(payload) - 1);
  EXPECT_EQ(std::memcmp(buf, payload, sizeof(payload) - 1), 0);

  // 可写事件
  int b_writable = 0;
  b->SetWriteCallback([&] { ++b_writable; });
  b->EnableWriting();
  loop->RunOnce();  // 可写事件就绪
  EXPECT_GE(b_writable, 1);
  b->DisableWriting();

  // 聚合写（多 iovec）
  const char part1[] = "abc";
  const char part2[] = "defg";
  const BufferView iov[2] = {BufferView(part1, 3), BufferView(part2, 4)};
  const auto wr2 = b->WriteSome(iov, 2);
  ASSERT_TRUE(wr2.ok());
  ASSERT_EQ(wr2.value(), 7u);
  loop->RunOnce();
  char buf2[16] = {};
  const auto rd2 = a->ReadSome(buf2, sizeof(buf2));
  ASSERT_TRUE(rd2.ok());
  ASSERT_EQ(rd2.value(), 7u);
  EXPECT_EQ(std::string(buf2, 7), "abcdefg");

  // 非法参数
  EXPECT_EQ(b->WriteSome(nullptr, 0).error().code, ErrorCode::kInvalidArgument);

  // ShutdownWrite → 对端读到 EOF(0)
  ASSERT_TRUE(b->ShutdownWrite().ok());
  loop->RunOnce();  // a 收到可读/挂断
  const auto eof = a->ReadSome(buf, sizeof(buf));
  ASSERT_TRUE(eof.ok());
  EXPECT_EQ(eof.value(), 0u);

  // 大量写入直到 kWouldBlock（对端不读，发送/接收缓冲填满）
  bool would_block = false;
  const std::vector<char> big(64 * 1024, 'x');
  const BufferView big_view(big.data(), big.size());
  for (int i = 0; i < 20000; ++i) {
    const auto w = a->WriteSome(&big_view, 1);
    if (!w.ok()) {
      if (w.error().code == ErrorCode::kWouldBlock) {
        would_block = true;
      }
      break;
    }
    if (w.value() == 0) {
      break;
    }
  }
  EXPECT_TRUE(would_block);

  // Close 幂等；关闭后读写返回 kConnectionClosed
  a->Close();
  a->Close();
  EXPECT_EQ(a->ReadSome(buf, sizeof(buf)).error().code, ErrorCode::kConnectionClosed);
  EXPECT_EQ(a->WriteSome(&view, 1).error().code, ErrorCode::kConnectionClosed);
  b->Close();
}

}  // namespace contract
}  // namespace netio

// T2xx BufferPool 接入 UDP 载荷：BufferMessage 单元测试。
#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string>

#include "netio/memory/buffer_pool.h"
#include "netio/protocol/codec.h"

namespace netio {
namespace {

Buffer MakeBuffer(const std::string& data) {
  Buffer b;
  const auto r = b.Reserve(data.size());
  EXPECT_TRUE(r.ok());
  std::memcpy(b.WriteBegin(), data.data(), data.size());
  b.Commit(data.size());
  return b;
}

TEST(BufferMessageTest, SmallPayloadUsesInlineStorage) {
  const std::string data = "hello-udp";
  Buffer b = MakeBuffer(data);
  EXPECT_EQ(b.capacity(), Buffer::kInlineSize);  // <=256B：内联区，不触碰 BufferPool
  BufferMessage msg(std::move(b));
  const auto view = msg.payload();
  EXPECT_EQ(std::string(view.data(), view.size()), data);
}

TEST(BufferMessageTest, LargePayloadAcquiresFromBufferPool) {
  BufferPool& pool = BufferPool::Instance();
  const std::size_t acquired_before = pool.acquired_blocks();
  const std::string data(4096, 'p');
  {
    BufferMessage msg(MakeBuffer(data));
    EXPECT_EQ(msg.payload().size(), data.size());
    EXPECT_GE(msg.buffer.capacity(), data.size());
    EXPECT_GT(msg.buffer.capacity(), Buffer::kInlineSize);
    EXPECT_EQ(pool.acquired_blocks(), acquired_before + 1);
    EXPECT_EQ(std::string(msg.payload().data(), msg.payload().size()), data);
  }
  // 消息析构 → 块归还池
  EXPECT_EQ(pool.acquired_blocks(), acquired_before);
}

TEST(BufferMessageTest, EmptyPayloadIsValid) {
  BufferMessage msg;
  EXPECT_TRUE(msg.payload().empty());
}

TEST(BufferMessageTest, IsMessagePolymorphicAndMovable) {
  MessagePtr msg = std::make_unique<BufferMessage>(MakeBuffer("abc"));
  auto* bm = dynamic_cast<BufferMessage*>(msg.get());
  ASSERT_NE(bm, nullptr);
  EXPECT_EQ(std::string(bm->payload().data(), bm->payload().size()), "abc");
  EXPECT_EQ(dynamic_cast<ByteMessage*>(msg.get()), nullptr);
}

}  // namespace
}  // namespace netio

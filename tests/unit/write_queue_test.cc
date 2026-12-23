#include <gtest/gtest.h>

#include <cstdio>
#include <string_view>

#include "netio/net/write_queue.h"

namespace netio {
namespace {

TEST(WriteQueueTest, PushPeekConsumeBasics) {
  WriteQueue q;
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.Push("abc", 3), WriteQueue::PushResult::kAccepted);
  EXPECT_EQ(q.Push("defg", 4), WriteQueue::PushResult::kBuffered);
  EXPECT_EQ(q.bytes(), 7u);
  EXPECT_EQ(q.depth(), 2u);

  BufferView iov[4];
  std::size_t n = q.PeekIov(iov, 4);
  ASSERT_EQ(n, 2u);
  EXPECT_EQ(std::string_view(iov[0]), "abc");
  EXPECT_EQ(std::string_view(iov[1]), "defg");

  q.Consume(4);  // 跨块消费：abc + d
  EXPECT_EQ(q.bytes(), 3u);
  n = q.PeekIov(iov, 4);
  ASSERT_EQ(n, 1u);
  EXPECT_EQ(std::string_view(iov[0]), "efg");

  q.Consume(100);  // 截断
  EXPECT_TRUE(q.empty());
}

TEST(WriteQueueTest, PeekIovHonorsMaxIovAndArgs) {
  WriteQueue q;
  for (int i = 0; i < 5; ++i) {
    q.Push("x", 1);
  }
  BufferView iov[3];
  EXPECT_EQ(q.PeekIov(iov, 3), 3u);
  EXPECT_EQ(q.PeekIov(iov, 0), 0u);
  EXPECT_EQ(q.PeekIov(nullptr, 3), 0u);
}

TEST(WriteQueueTest, RejectPolicyRefusesOverHighWatermark) {
  WriteQueue::Options opt;
  opt.high_watermark = 8;
  opt.low_watermark = 4;
  opt.policy = BackpressurePolicy::kReject;
  WriteQueue q(opt);

  EXPECT_EQ(q.Push("12345", 5), WriteQueue::PushResult::kAccepted);
  EXPECT_EQ(q.Push("6789", 4), WriteQueue::PushResult::kRejected);  // 5+4 > 8
  EXPECT_EQ(q.bytes(), 5u);
  EXPECT_EQ(q.Push("678", 3), WriteQueue::PushResult::kBuffered);  // 5+3 <= 8
  EXPECT_EQ(q.bytes(), 8u);
  EXPECT_EQ(q.Push("9", 1), WriteQueue::PushResult::kRejected);  // 8+1 > 8
}

TEST(WriteQueueTest, DropOldestDropsFromFront) {
  WriteQueue::Options opt;
  opt.high_watermark = 8;
  opt.policy = BackpressurePolicy::kDropOldest;
  WriteQueue q(opt);

  EXPECT_EQ(q.Push("aaaa", 4), WriteQueue::PushResult::kAccepted);
  EXPECT_EQ(q.Push("bbbb", 4), WriteQueue::PushResult::kBuffered);
  // 8 + 4 > 8 → 丢最旧 "aaaa" → 4 + 4 = 8 可容纳
  EXPECT_EQ(q.Push("cccc", 4), WriteQueue::PushResult::kBuffered);
  EXPECT_EQ(q.bytes(), 8u);

  BufferView iov[4];
  const std::size_t n = q.PeekIov(iov, 4);
  ASSERT_EQ(n, 2u);
  EXPECT_EQ(std::string_view(iov[0]), "bbbb");
  EXPECT_EQ(std::string_view(iov[1]), "cccc");
}

TEST(WriteQueueTest, DropOldestPartialConsumeRespectsOffset) {
  WriteQueue::Options opt;
  opt.high_watermark = 6;
  opt.policy = BackpressurePolicy::kDropOldest;
  WriteQueue q(opt);
  q.Push("abcde", 5);
  q.Consume(3);     // 剩 "de"
  q.Push("fg", 2);  // 5? 实际 bytes=4; 4+2=6 <= 6 不丢
  EXPECT_EQ(q.bytes(), 4u);
  q.Push("hi", 2);  // 4+2=6 <= 6? 不丢
  EXPECT_EQ(q.bytes(), 6u);
  q.Push("jkl", 3);  // 6+3>6 → 丢 "de" 与 "fg" → 剩 "hi"
  BufferView iov[4];
  const std::size_t n = q.PeekIov(iov, 4);
  ASSERT_EQ(n, 2u);
  EXPECT_EQ(std::string_view(iov[0]), "hi");
  EXPECT_EQ(std::string_view(iov[1]), "jkl");
  EXPECT_EQ(q.bytes(), 5u);
}

TEST(WriteQueueTest, ZeroLenPushKeepsState) {
  WriteQueue q;
  EXPECT_EQ(q.Push(nullptr, 0), WriteQueue::PushResult::kAccepted);
  EXPECT_TRUE(q.empty());
  q.Push("ab", 2);
  EXPECT_EQ(q.Push("", 0), WriteQueue::PushResult::kBuffered);
  EXPECT_EQ(q.bytes(), 2u);
}

TEST(WriteQueueTest, ClearResetsEverything) {
  WriteQueue q;
  q.Push("abc", 3);
  q.Consume(1);
  q.Clear();
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.bytes(), 0u);
  EXPECT_EQ(q.depth(), 0u);

  EXPECT_EQ(q.Push("xy", 2), WriteQueue::PushResult::kAccepted);
  BufferView iov[2];
  ASSERT_EQ(q.PeekIov(iov, 2), 1u);
  EXPECT_EQ(std::string_view(iov[0]), "xy");
}

// T094 配套：块复用（回收缓存）不改变语义。
TEST(WriteQueueTest, RecycledChunksPreserveDataAcrossCycles) {
  WriteQueue q;
  const std::string frame(4096, 'x');
  for (int round = 0; round < 50; ++round) {
    const char tag = static_cast<char>('a' + (round % 26));
    const std::string payload = std::string(4096, tag) + std::to_string(round);
    ASSERT_EQ(q.Push(payload.data(), payload.size()), WriteQueue::PushResult::kAccepted);
    ASSERT_EQ(q.Push(frame.data(), frame.size()), WriteQueue::PushResult::kBuffered);
    EXPECT_EQ(q.bytes(), payload.size() + frame.size());
    EXPECT_EQ(q.depth(), 2u);
    BufferView iov[4];
    ASSERT_EQ(q.PeekIov(iov, 4), 2u);
    EXPECT_EQ(std::string_view(iov[0]), payload);
    EXPECT_EQ(std::string_view(iov[1]), frame);
    q.Consume(payload.size() + frame.size());
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.depth(), 0u);
  }
}

TEST(WriteQueueTest, PartialConsumeCompactionKeepsData) {
  WriteQueue q;
  // 超过压缩阈值（32）的活跃块：交替消费前部以触发前缀前移。
  for (int i = 0; i < 80; ++i) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "item-%02d", i);
    const std::string item(buf);
    ASSERT_EQ(item.size(), 7u);
    const auto pr = q.Push(item.data(), item.size());
    EXPECT_EQ(
        pr, q.depth() == 1 ? WriteQueue::PushResult::kAccepted : WriteQueue::PushResult::kBuffered);
    if (i % 2 == 1) {
      q.Consume(7);  // 消费最旧一块（"item-NN" 长度 7）
      EXPECT_GT(q.depth(), 0u);
      BufferView first[1];
      ASSERT_EQ(q.PeekIov(first, 1), 1u);
      EXPECT_EQ(std::string_view(first[0]).substr(0, 5), "item-");
    }
  }
  // 排空后队列为空，剩余数据长度正确
  const std::size_t remaining = q.bytes();
  q.Consume(remaining);
  EXPECT_TRUE(q.empty());
  EXPECT_EQ(q.depth(), 0u);
}

TEST(WriteQueueTest, DropOldestRecyclesDroppedChunks) {
  WriteQueue::Options opt;
  opt.high_watermark = 16;
  opt.policy = BackpressurePolicy::kDropOldest;
  WriteQueue q(opt);
  for (int round = 0; round < 20; ++round) {
    q.Push("0123456789ab", 12);
    q.Push("CDEFGHIJKL", 10);  // 12+10 > 16 → 丢弃最旧
    EXPECT_EQ(q.bytes(), 10u);
    BufferView iov[2];
    ASSERT_EQ(q.PeekIov(iov, 2), 1u);
    EXPECT_EQ(std::string_view(iov[0]), "CDEFGHIJKL");
  }
}

// 小样本复用：> 16KiB 的块不进入回收缓存（避免慢连接保留大块内存）。
TEST(WriteQueueTest, OversizedChunksAreNotRetained) {
  WriteQueue q;
  const std::string big(32 * 1024, 'b');
  q.Push(big.data(), big.size());
  q.Consume(big.size());
  EXPECT_TRUE(q.empty());
  // 语义仍正确：后续小包可正常入队
  q.Push("ok", 2);
  BufferView iov[2];
  ASSERT_EQ(q.PeekIov(iov, 2), 1u);
  EXPECT_EQ(std::string_view(iov[0]), "ok");
}

}  // namespace
}  // namespace netio

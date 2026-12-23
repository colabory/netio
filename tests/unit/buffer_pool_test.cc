#include <gtest/gtest.h>

#include "netio/memory/buffer_pool.h"

namespace netio {
namespace {

TEST(BufferPoolTest, AllocRejectsZero) {
  BufferPool pool;
  const auto r = pool.Alloc(0);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(BufferPoolTest, SelectsSmallestClass) {
  BufferPool pool;

  const auto b1 = pool.Alloc(100);
  ASSERT_TRUE(b1.ok());
  EXPECT_EQ(b1.value().class_id, 0u);
  EXPECT_EQ(b1.value().capacity, 1024u);
  ASSERT_NE(b1.value().data, nullptr);
  pool.Free(b1.value());

  const auto b2 = pool.Alloc(1025);
  ASSERT_TRUE(b2.ok());
  EXPECT_EQ(b2.value().class_id, 1u);
  EXPECT_EQ(b2.value().capacity, 4096u);
  pool.Free(b2.value());

  const auto b3 = pool.Alloc(16385);
  ASSERT_TRUE(b3.ok());
  EXPECT_EQ(b3.value().class_id, 3u);
  EXPECT_EQ(b3.value().capacity, 65536u);
  pool.Free(b3.value());
}

TEST(BufferPoolTest, FreeThenReuseSamePointer) {
  BufferPool pool;
  const auto b1 = pool.Alloc(512);
  ASSERT_TRUE(b1.ok());
  char* const p = b1.value().data;
  EXPECT_EQ(pool.acquired_blocks(), 1u);
  pool.Free(b1.value());
  EXPECT_EQ(pool.acquired_blocks(), 0u);
  EXPECT_EQ(pool.free_blocks(), 1u);

  const auto b2 = pool.Alloc(512);
  ASSERT_TRUE(b2.ok());
  EXPECT_EQ(b2.value().data, p);
  EXPECT_EQ(pool.free_blocks(), 0u);
  pool.Free(b2.value());
}

TEST(BufferPoolTest, OversizeUsesExactClass) {
  BufferPool pool;
  const auto b = pool.Alloc(100000);
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(b.value().class_id, BufferPool::kExactClass);
  EXPECT_EQ(b.value().capacity, 100000u);
  pool.Free(b.value());
  EXPECT_EQ(pool.tracked_bytes(), 0u);
  EXPECT_EQ(pool.acquired_blocks(), 0u);
}

TEST(BufferPoolTest, AccountingTracksPooledBytes) {
  BufferPool pool;
  const auto b = pool.Alloc(1024);
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(pool.tracked_bytes(), 1024u);
  EXPECT_EQ(pool.acquired_blocks(), 1u);
  EXPECT_EQ(pool.free_blocks(), 0u);
  pool.Free(b.value());
  EXPECT_EQ(pool.tracked_bytes(), 1024u);
  EXPECT_EQ(pool.acquired_blocks(), 0u);
  EXPECT_EQ(pool.free_blocks(), 1u);
}

TEST(BufferPoolTest, OverMaxTotalFallsBackToExact) {
  BufferPool::Options opt;
  opt.max_total_bytes = 2048;
  BufferPool pool(opt);

  const auto b1 = pool.Alloc(1024);
  ASSERT_TRUE(b1.ok());
  EXPECT_EQ(b1.value().class_id, 0u);
  const auto b2 = pool.Alloc(1024);
  ASSERT_TRUE(b2.ok());
  EXPECT_EQ(b2.value().class_id, 0u);
  EXPECT_EQ(pool.tracked_bytes(), 2048u);

  const auto b3 = pool.Alloc(1024);
  ASSERT_TRUE(b3.ok());
  EXPECT_EQ(b3.value().class_id, BufferPool::kExactClass);
  EXPECT_EQ(pool.tracked_bytes(), 2048u);

  pool.Free(b1.value());
  pool.Free(b2.value());
  pool.Free(b3.value());
  EXPECT_EQ(pool.acquired_blocks(), 0u);
}

TEST(BufferPoolTest, ConfigureRejectedWhileBlocksAcquired) {
  BufferPool pool;
  const auto b = pool.Alloc(64);
  ASSERT_TRUE(b.ok());
  const auto r = pool.Configure(BufferPool::Options{});
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidState);
  pool.Free(b.value());
  EXPECT_TRUE(pool.Configure(BufferPool::Options{}).ok());
}

TEST(BufferPoolTest, PreallocCreatesFreeBlocks) {
  BufferPool::Options opt;
  opt.prealloc_blocks = 2;
  BufferPool pool(opt);
  EXPECT_EQ(pool.free_blocks(), 8u);  // 4 classes × 2
  EXPECT_EQ(pool.tracked_bytes(), 2u * (1024u + 4096u + 16384u + 65536u));
}

TEST(BufferPoolTest, DebugModeFillsSentinel) {
  BufferPool::Options opt;
  opt.debug_mode = true;
  BufferPool pool(opt);

  const auto b = pool.Alloc(64);
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(b.value().data[0], static_cast<char>(0xA5));
  b.value().data[0] = 'X';
  pool.Free(b.value());

  const auto again = pool.Alloc(64);
  ASSERT_TRUE(again.ok());
  EXPECT_EQ(again.value().data[0], static_cast<char>(0xA5));
  pool.Free(again.value());
}

TEST(BufferPoolTest, FreeNullOrInlineIsNoop) {
  BufferPool pool;
  BufferPool::Block null_block;
  pool.Free(null_block);
  const BufferPool::Block inline_block{nullptr, 0, BufferPool::kInlineClass};
  pool.Free(inline_block);
  EXPECT_EQ(pool.free_blocks(), 0u);
  EXPECT_EQ(pool.tracked_bytes(), 0u);
}

}  // namespace
}  // namespace netio

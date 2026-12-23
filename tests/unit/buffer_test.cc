#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <utility>

#include "netio/memory/buffer.h"

namespace netio {
namespace {

TEST(BufferTest, DefaultUsesInlineStorage) {
  const Buffer b;
  EXPECT_EQ(b.ReadableBytes(), 0u);
  EXPECT_EQ(b.WritableBytes(), Buffer::kInlineSize);
  EXPECT_EQ(b.capacity(), Buffer::kInlineSize);
  EXPECT_TRUE(b.ReadableView().empty());
}

TEST(BufferTest, WriteReadConsume) {
  Buffer b;
  std::memcpy(b.WriteBegin(), "hello", 5);
  b.Commit(5);
  EXPECT_EQ(b.AsStringView(), "hello");
  EXPECT_EQ(b.Peek()[0], 'h');
  b.Consume(2);
  EXPECT_EQ(b.AsStringView(), "llo");
  b.Consume(100);  // 截断
  EXPECT_EQ(b.ReadableBytes(), 0u);
}

TEST(BufferTest, CommitClampsToWritable) {
  Buffer b;
  b.Commit(1000000);
  EXPECT_EQ(b.ReadableBytes(), Buffer::kInlineSize);
  EXPECT_EQ(b.WritableBytes(), 0u);
  b.Clear();
  EXPECT_EQ(b.ReadableBytes(), 0u);
  EXPECT_EQ(b.WritableBytes(), Buffer::kInlineSize);
}

TEST(BufferTest, ReserveBeyondInlineUsesPool) {
  Buffer b;
  std::memcpy(b.WriteBegin(), "abc", 3);
  b.Commit(3);
  ASSERT_TRUE(b.Reserve(4096).ok());
  EXPECT_GE(b.capacity(), 4096u);
  EXPECT_EQ(b.AsStringView(), "abc");
  EXPECT_GE(b.WritableBytes(), 4096u - 3u);
}

TEST(BufferTest, ReserveCompactsWithoutGrowth) {
  Buffer b;
  std::memcpy(b.WriteBegin(), "0123456789", 10);
  b.Commit(10);
  b.Consume(8);
  ASSERT_TRUE(b.Reserve(200).ok());  // 压缩后仍在内联区内
  EXPECT_EQ(b.capacity(), Buffer::kInlineSize);
  EXPECT_EQ(b.AsStringView(), "89");
}

TEST(BufferTest, ReserveGrowingPreservesReadableData) {
  Buffer b;
  const std::string payload(300, 'x');
  ASSERT_TRUE(b.Reserve(payload.size()).ok());
  EXPECT_GE(b.capacity(), payload.size());
  std::memcpy(b.WriteBegin(), payload.data(), payload.size());
  b.Commit(payload.size());
  EXPECT_EQ(b.AsStringView(), payload);

  ASSERT_TRUE(b.Reserve(20000).ok());
  EXPECT_GE(b.capacity(), 20000u);
  EXPECT_EQ(b.AsStringView(), payload);
}

TEST(BufferTest, MoveConstructorTransfersPooledStorage) {
  Buffer a;
  ASSERT_TRUE(a.Reserve(1024).ok());
  std::memcpy(a.WriteBegin(), "pooled", 6);
  a.Commit(6);
  const char* const ptr = a.Peek();

  Buffer b(std::move(a));
  EXPECT_EQ(b.AsStringView(), "pooled");
  EXPECT_EQ(b.Peek(), ptr);
  EXPECT_EQ(a.ReadableBytes(), 0u);
  EXPECT_EQ(a.capacity(), Buffer::kInlineSize);
}

TEST(BufferTest, MoveConstructorCopiesInlineData) {
  Buffer a;
  std::memcpy(a.WriteBegin(), "inline", 6);
  a.Commit(6);

  Buffer b(std::move(a));
  EXPECT_EQ(b.AsStringView(), "inline");
  EXPECT_EQ(a.ReadableBytes(), 0u);
}

TEST(BufferTest, MoveAssignmentTransfersAndResetsSource) {
  Buffer a;
  std::memcpy(a.WriteBegin(), "aaa", 3);
  a.Commit(3);

  Buffer b;
  ASSERT_TRUE(b.Reserve(1024).ok());
  std::memcpy(b.WriteBegin(), "bbb", 3);
  b.Commit(3);

  a = std::move(b);
  EXPECT_EQ(a.AsStringView(), "bbb");
  EXPECT_EQ(b.ReadableBytes(), 0u);
  EXPECT_EQ(b.capacity(), Buffer::kInlineSize);
}

TEST(BufferTest, SelfMoveAssignmentIsNoop) {
  Buffer a;
  std::memcpy(a.WriteBegin(), "x", 1);
  a.Commit(1);
  Buffer* const p = &a;
  a = std::move(*p);
  EXPECT_EQ(a.AsStringView(), "x");
}

TEST(BufferTest, ReadableViewMatchesReadableData) {
  Buffer b;
  std::memcpy(b.WriteBegin(), "hi", 2);
  b.Commit(2);
  const BufferView v = b.ReadableView();
  EXPECT_EQ(std::string_view(v), "hi");
}

}  // namespace
}  // namespace netio

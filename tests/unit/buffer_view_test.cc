#include <gtest/gtest.h>

#include <string_view>

#include "netio/memory/buffer_view.h"

namespace netio {
namespace {

constexpr std::string_view kHello = "hello world";

TEST(BufferViewTest, DefaultIsEmpty) {
  const BufferView v;
  EXPECT_TRUE(v.empty());
  EXPECT_EQ(v.size(), 0u);
  EXPECT_EQ(v.data(), nullptr);
}

TEST(BufferViewTest, ConstructFromPointerAndSize) {
  const BufferView v(kHello.data(), kHello.size());
  EXPECT_EQ(v.size(), kHello.size());
  EXPECT_EQ(std::string_view(v), kHello);
}

TEST(BufferViewTest, ConstructFromRange) {
  const BufferView v(kHello.data(), kHello.data() + 5);
  EXPECT_EQ(std::string_view(v), "hello");
}

TEST(BufferViewTest, ImplicitStringViewConversion) {
  const std::string_view s = BufferView("abc", 3);
  EXPECT_EQ(s, "abc");
}

TEST(BufferViewTest, ConsumeShrinksAndClamps) {
  const BufferView v(kHello);
  const BufferView rest = v.Consume(6);
  EXPECT_EQ(std::string_view(rest), "world");
  EXPECT_TRUE(v.Consume(100).empty());
}

TEST(BufferViewTest, SubviewClamps) {
  const BufferView v(kHello);
  EXPECT_EQ(std::string_view(v.Subview(0, 5)), "hello");
  EXPECT_EQ(std::string_view(v.Subview(6, 100)), "world");
  EXPECT_TRUE(v.Subview(100, 5).empty());
}

TEST(BufferViewTest, StartsWith) {
  const BufferView v(kHello);
  EXPECT_TRUE(v.StartsWith(""));
  EXPECT_TRUE(v.StartsWith("hello"));
  EXPECT_FALSE(v.StartsWith("world"));
  EXPECT_FALSE(v.StartsWith("hello world!"));
}

TEST(BufferViewTest, FindAtStartAndEnd) {
  const BufferView v(kHello);
  EXPECT_EQ(v.Find("hello"), 0u);
  EXPECT_EQ(v.Find("world"), 6u);
  EXPECT_EQ(v.Find("o"), 4u);
}

TEST(BufferViewTest, FindOverlappingCandidate) {
  const BufferView v("aaab", 4);
  EXPECT_EQ(v.Find("aab"), 1u);
}

TEST(BufferViewTest, FindNotFoundAndOversizedNeedle) {
  const BufferView v("abc", 3);
  EXPECT_EQ(v.Find("d"), BufferView::npos);
  EXPECT_EQ(v.Find("abcd"), BufferView::npos);
  EXPECT_EQ(BufferView().Find("x"), BufferView::npos);
}

TEST(BufferViewTest, FindEmptyNeedleReturnsZero) {
  EXPECT_EQ(BufferView("abc", 3).Find(""), 0u);
}

}  // namespace
}  // namespace netio

// T2xx HTTP 客户端 URL 解析与 Location 相对解析单元测试。
#include <gtest/gtest.h>

#include <string>

#include "netio/sdk/http_client.h"

namespace netio {
namespace {

TEST(HttpUrlTest, ParsesAbsoluteUrls) {
  const auto a = ParseHttpUrl("http://example.com/a/b?x=1");
  ASSERT_TRUE(a.ok());
  EXPECT_EQ(a.value().host, "example.com");
  EXPECT_EQ(a.value().port, 80);
  EXPECT_EQ(a.value().path, "/a/b?x=1");
  EXPECT_EQ(a.value().HostHeader(), "example.com");

  const auto b = ParseHttpUrl("http://127.0.0.1:8080");
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(b.value().host, "127.0.0.1");
  EXPECT_EQ(b.value().port, 8080);
  EXPECT_EQ(b.value().path, "/");
  EXPECT_EQ(b.value().HostHeader(), "127.0.0.1:8080");

  const auto c = ParseHttpUrl("http://example.com?x=1");
  ASSERT_TRUE(c.ok());
  EXPECT_EQ(c.value().path, "/?x=1");

  const auto d = ParseHttpUrl("  HTTP://Example.com/Path  ");
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().host, "Example.com");
  EXPECT_EQ(d.value().path, "/Path");

  const auto e = ParseHttpUrl("http://host/p#frag");
  ASSERT_TRUE(e.ok());
  EXPECT_EQ(e.value().path, "/p");
}

TEST(HttpUrlTest, RejectsInvalidAndUnsupported) {
  EXPECT_EQ(ParseHttpUrl("").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("example.com/path").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("ftp://example.com/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("https://example.com/").error().code, ErrorCode::kUnsupported);
  EXPECT_EQ(ParseHttpUrl("http://").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://:80/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://host:abc/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://host:0/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://host:70000/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://[::1]:80/").error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(ParseHttpUrl("http://user@host/").error().code, ErrorCode::kInvalidArgument);
}

TEST(HttpUrlTest, ResolvesRelativeLocations) {
  const auto base_r = ParseHttpUrl("http://example.com:8080/dir/sub/page?q=1");
  ASSERT_TRUE(base_r.ok());
  const HttpUrl base = base_r.value();

  // 绝对 URL
  auto r = ResolveHttpUrl(base, "http://other:81/x");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().host, "other");
  EXPECT_EQ(r.value().port, 81);
  EXPECT_EQ(r.value().path, "/x");

  // 协议相对
  r = ResolveHttpUrl(base, "//cdn.example.com/a");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().host, "cdn.example.com");
  EXPECT_EQ(r.value().port, 80);
  EXPECT_EQ(r.value().path, "/a");

  // 绝对路径
  r = ResolveHttpUrl(base, "/new/path?k=v");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().host, "example.com");
  EXPECT_EQ(r.value().port, 8080);
  EXPECT_EQ(r.value().path, "/new/path?k=v");

  // 仅查询串
  r = ResolveHttpUrl(base, "?page=2");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().path, "/dir/sub/page?page=2");

  // 相对路径
  r = ResolveHttpUrl(base, "other.html");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().path, "/dir/sub/other.html");

  // "./" 与 "../" 归一化
  r = ResolveHttpUrl(base, "../up/./x");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().path, "/dir/up/x");

  r = ResolveHttpUrl(base, "../../../../root");
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value().path, "/root");

  EXPECT_FALSE(ResolveHttpUrl(base, "").ok());
  EXPECT_EQ(ResolveHttpUrl(base, "https://x/").error().code, ErrorCode::kUnsupported);
}

}  // namespace
}  // namespace netio

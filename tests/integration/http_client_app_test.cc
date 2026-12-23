// T2xx 应用级 HTTP 客户端集成测试（HttpClient：重试 / 重定向 / 303 / 307 / 超时 / 自定义头）。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include "netio/sdk/http_client.h"
#include "netio/sdk/http_router.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

HttpResponse RedirectTo(const std::string& location) {
  HttpResponse r = HttpResponse::Status(302);
  r.SetHeader("location", location);
  return r;
}

TEST(HttpClientAppTest, RetryRedirectAndHeaders) {
  std::atomic<int> flaky_get{0};
  std::atomic<int> flaky_post_off{0};
  std::atomic<int> flaky_post_on{0};

  HttpRouter router;
  ASSERT_TRUE(router
                  .Get("/hello",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                         return Result<HttpResponse>(HttpResponse::Ok("world"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/echo",
                        [](RequestContext&, const HttpRequest& req, const HttpPathParams&) {
                          return Result<HttpResponse>(HttpResponse::Ok(req.body));
                        })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/dir/rel",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                         return Result<HttpResponse>(RedirectTo("target"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/dir/target",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                         return Result<HttpResponse>(HttpResponse::Ok("relative-ok"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/redirect_abs",
                       [](RequestContext&, const HttpRequest& req, const HttpPathParams&) {
                         const std::string host(req.Header("host"));
                         return Result<HttpResponse>(RedirectTo("http://" + host + "/hello"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/redirect_loop",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                         return Result<HttpResponse>(RedirectTo("/redirect_loop"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Route("POST", "/see303",
                         [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                           HttpResponse r = HttpResponse::Status(303);
                           r.SetHeader("location", "/method_echo");
                           return Result<HttpResponse>(std::move(r));
                         })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/method_echo",
                       [](RequestContext&, const HttpRequest& req, const HttpPathParams&) {
                         return Result<HttpResponse>(HttpResponse::Ok(req.method));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/see307",
                        [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                          HttpResponse r = HttpResponse::Status(307);
                          r.SetHeader("location", "/echo");
                          return Result<HttpResponse>(std::move(r));
                        })
                  .ok());
  // 首次连接直接关闭（不回复）→ 客户端需按重试策略恢复。
  ASSERT_TRUE(router
                  .Get("/flaky_get",
                       [&](RequestContext& ctx, const HttpRequest&, const HttpPathParams&) {
                         if (flaky_get.fetch_add(1) == 0) {
                           ctx.Close();
                           return Result<HttpResponse>(HttpAlreadyReplied());
                         }
                         return Result<HttpResponse>(HttpResponse::Ok("recovered"));
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/flaky_post_off",
                        [&](RequestContext& ctx, const HttpRequest&, const HttpPathParams&) {
                          if (flaky_post_off.fetch_add(1) == 0) {
                            ctx.Close();
                            return Result<HttpResponse>(HttpAlreadyReplied());
                          }
                          return Result<HttpResponse>(HttpResponse::Ok("post-recovered"));
                        })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/flaky_post_on",
                        [&](RequestContext& ctx, const HttpRequest&, const HttpPathParams&) {
                          if (flaky_post_on.fetch_add(1) == 0) {
                            ctx.Close();
                            return Result<HttpResponse>(HttpAlreadyReplied());
                          }
                          return Result<HttpResponse>(HttpResponse::Ok("post-recovered"));
                        })
                  .ok());
  // 永不回复（连接保持打开）→ 客户端响应超时。
  ASSERT_TRUE(router
                  .Get("/hang",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&) {
                         return Result<HttpResponse>(HttpAlreadyReplied());
                       })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/header",
                       [](RequestContext&, const HttpRequest& req, const HttpPathParams&) {
                         return Result<HttpResponse>(
                             HttpResponse::Ok(std::string(req.Header("x-test"))));
                       })
                  .ok());

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("http")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());
  const std::string base = "http://" + server->listen_addr();

  // 1) GET
  {
    HttpClient client;
    auto r = client.Get(base + "/hello");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.status, 200);
    EXPECT_EQ(r.value().response.body, "world");
    EXPECT_EQ(r.value().redirects, 0);
    EXPECT_EQ(r.value().total_retries, 0);
    EXPECT_EQ(r.value().final_url, base + "/hello");
  }
  // 2) POST
  {
    HttpClient client;
    auto r = client.Post(base + "/echo", "abc");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.body, "abc");
  }
  // 3) 相对重定向
  {
    HttpClient client;
    auto r = client.Get(base + "/dir/rel");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.status, 200);
    EXPECT_EQ(r.value().response.body, "relative-ok");
    EXPECT_EQ(r.value().redirects, 1);
    EXPECT_EQ(r.value().final_url, base + "/dir/target");
  }
  // 4) 绝对重定向（Location 指向同一服务器）
  {
    HttpClient client;
    auto r = client.Get(base + "/redirect_abs");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.body, "world");
    EXPECT_EQ(r.value().redirects, 1);
  }
  // 5) 重定向循环：达到上限后返回最后的 3xx 响应
  {
    HttpClient::Options opt;
    opt.max_redirects = 2;
    HttpClient client(opt);
    auto r = client.Get(base + "/redirect_loop");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.status, 302);
    EXPECT_EQ(r.value().redirects, 2);
  }
  // 6) 303：POST 改 GET
  {
    HttpClient client;
    auto r = client.Execute("POST", base + "/see303", "ignored");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.body, "GET");
    EXPECT_EQ(r.value().redirects, 1);
  }
  // 7) 307：保持 POST 与请求体
  {
    HttpClient client;
    auto r = client.Post(base + "/see307", "keep-body");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.body, "keep-body");
    EXPECT_EQ(r.value().redirects, 1);
  }
  // 8) 传输失败重试（幂等 GET）
  {
    HttpClient::Options opt;
    opt.max_retries = 2;
    opt.retry_backoff = milliseconds(5);
    HttpClient client(opt);
    auto r = client.Get(base + "/flaky_get");
    ASSERT_TRUE(r.ok()) << r.error().detail;
    EXPECT_EQ(r.value().response.body, "recovered");
    EXPECT_EQ(r.value().total_retries, 1);
    EXPECT_EQ(flaky_get.load(), 2);
  }
  // 9) 非幂等方法默认不重试
  {
    HttpClient::Options opt;
    opt.max_retries = 2;
    opt.retry_backoff = milliseconds(5);
    HttpClient client(opt);
    auto r = client.Post(base + "/flaky_post_off", "x");
    ASSERT_FALSE(r.ok());
    EXPECT_EQ(r.error().code, ErrorCode::kConnectionClosed);
    EXPECT_EQ(flaky_post_off.load(), 1);
  }
  // 10) 开启 retry_non_idempotent 后 POST 可重试
  {
    HttpClient::Options opt;
    opt.max_retries = 2;
    opt.retry_non_idempotent = true;
    opt.retry_backoff = milliseconds(5);
    HttpClient client(opt);
    auto r = client.Post(base + "/flaky_post_on", "x");
    ASSERT_TRUE(r.ok()) << r.error().detail;
    EXPECT_EQ(r.value().response.body, "post-recovered");
    EXPECT_EQ(r.value().total_retries, 1);
  }
  // 11) 响应超时
  {
    HttpClient::Options opt;
    opt.request_timeout = milliseconds(100);
    opt.max_retries = 0;
    HttpClient client(opt);
    const auto begin = std::chrono::steady_clock::now();
    auto r = client.Get(base + "/hang");
    const auto elapsed_ms =
        std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - begin).count();
    ASSERT_FALSE(r.ok());
    EXPECT_EQ(r.error().code, ErrorCode::kTimeout);
    EXPECT_GE(elapsed_ms, 80);
  }
  // 12) 自定义请求头（键大小写不敏感）
  {
    HttpClient client;
    auto r = client.Get(base + "/header", {{"X-Test", "hello-hdr"}});
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value().response.body, "hello-hdr");
  }
  // 13) URL 错误
  {
    HttpClient client;
    EXPECT_EQ(client.Get("https://example.com/").error().code, ErrorCode::kUnsupported);
    EXPECT_EQ(client.Get("not-a-url").error().code, ErrorCode::kInvalidArgument);
  }

  const auto sr = server->GracefulShutdown();
  (void)sr;
}

}  // namespace
}  // namespace netio

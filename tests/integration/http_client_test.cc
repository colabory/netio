// T216 HTTP 客户端集成测试：NetClient(Protocol "http_client") + SendMessage 对接 NetServer
// HttpRouter。 覆盖 Content-Length 响应、chunked 流式响应解码、Connection: close 语义。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "netio/protocol/http_codec.h"
#include "netio/sdk/http_router.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

TEST(HttpClientTest, RequestsAgainstRouterWithClChunkedAndClose) {
  HttpRouter router;
  ASSERT_TRUE(router
                  .Get("/hello",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&)
                           -> Result<HttpResponse> { return HttpResponse::Ok("world"); })
                  .ok());
  ASSERT_TRUE(router
                  .Post("/echo",
                        [](RequestContext&, const HttpRequest& req, const HttpPathParams&)
                            -> Result<HttpResponse> { return HttpResponse::Ok(req.body); })
                  .ok());
  ASSERT_TRUE(router
                  .Get("/stream",
                       [](RequestContext& ctx, const HttpRequest&,
                          const HttpPathParams&) -> Result<HttpResponse> {
                         HttpStreamWriter stream = ctx.MakeHttpStream();
                         if (!stream.Begin(HttpResponse::Ok())) {
                           return Error{ErrorCode::kInvalidState, 0, "stream begin failed"};
                         }
                         stream.Write("chunk-1;");
                         stream.Write("chunk-2");
                         stream.End();
                         return HttpAlreadyReplied();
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

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.protocol = "http_client";
  opt.max_reconnect_attempts = 0;
  NetClient client(opt);

  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> connected{0};
  std::shared_ptr<HttpResponse> last_response;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetHandler([&](RequestContext&, MessagePtr msg) -> Error {
    auto* m = dynamic_cast<HttpResponseMessage*>(msg.get());
    if (m == nullptr) {
      return Error{};
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      last_response = std::make_shared<HttpResponse>(std::move(m->response));
      cv.notify_all();
    }
    return Error{};
  });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);

  auto send_and_wait = [&](HttpRequest req) -> HttpResponse {
    {
      std::lock_guard<std::mutex> lock(mu);
      last_response.reset();
    }
    const auto sent = client.SendMessage(std::make_unique<HttpRequestMessage>(std::move(req)));
    EXPECT_TRUE(sent.ok());
    std::unique_lock<std::mutex> lock(mu);
    EXPECT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_response != nullptr; }));
    return last_response != nullptr ? *last_response : HttpResponse{};
  };

  // 1) GET → 200 world
  HttpRequest get;
  get.method = "GET";
  get.target = "/hello";
  HttpResponse r1 = send_and_wait(get);
  EXPECT_EQ(r1.status, 200);
  EXPECT_EQ(r1.body, "world");
  EXPECT_TRUE(r1.keep_alive);

  // 2) POST → 回显 body
  HttpRequest post;
  post.method = "POST";
  post.target = "/echo";
  post.body = "abc-123";
  HttpResponse r2 = send_and_wait(post);
  EXPECT_EQ(r2.status, 200);
  EXPECT_EQ(r2.body, "abc-123");

  // 3) chunked 流式响应：客户端解码拼成完整 body
  HttpRequest stream;
  stream.method = "GET";
  stream.target = "/stream";
  HttpResponse r3 = send_and_wait(stream);
  EXPECT_EQ(r3.status, 200);
  EXPECT_EQ(r3.body, "chunk-1;chunk-2");

  // 4) Connection: close → 响应 keep_alive=false，服务端随后关闭连接
  HttpRequest close_req;
  close_req.method = "GET";
  close_req.target = "/hello";
  close_req.keep_alive = false;
  HttpResponse r4 = send_and_wait(close_req);
  EXPECT_EQ(r4.status, 200);
  EXPECT_EQ(r4.body, "world");
  EXPECT_FALSE(r4.keep_alive);

  client.Disconnect();
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(HttpClientTest, HeadResponseHasNoBodyAndKeepsStreamInSync) {
  HttpRouter router;
  ASSERT_TRUE(router
                  .Get("/hello",
                       [](RequestContext&, const HttpRequest&, const HttpPathParams&)
                           -> Result<HttpResponse> { return HttpResponse::Ok("world"); })
                  .ok());
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("http")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.protocol = "http_client";
  opt.max_reconnect_attempts = 0;
  NetClient client(opt);
  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> connected{0};
  std::shared_ptr<HttpResponse> last_response;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetHandler([&](RequestContext&, MessagePtr msg) -> Error {
    auto* m = dynamic_cast<HttpResponseMessage*>(msg.get());
    if (m == nullptr) {
      return Error{};
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      last_response = std::make_shared<HttpResponse>(std::move(m->response));
      cv.notify_all();
    }
    return Error{};
  });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);

  auto send_and_wait = [&](HttpRequest req) -> HttpResponse {
    {
      std::lock_guard<std::mutex> lock(mu);
      last_response.reset();
    }
    EXPECT_TRUE(client.SendMessage(std::make_unique<HttpRequestMessage>(std::move(req))).ok());
    std::unique_lock<std::mutex> lock(mu);
    EXPECT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_response != nullptr; }));
    return last_response != nullptr ? *last_response : HttpResponse{};
  };

  // HEAD：状态 200、Content-Length 保留（5）、无响应体
  HttpRequest head;
  head.method = "HEAD";
  head.target = "/hello";
  const HttpResponse hr = send_and_wait(head);
  EXPECT_EQ(hr.status, 200);
  EXPECT_TRUE(hr.body.empty());
  const auto cl = hr.headers.find("content-length");
  ASSERT_NE(cl, hr.headers.end());
  EXPECT_EQ(cl->second, "5");

  // 紧随其后的 GET 仍能正确收到 body（流未错位）
  HttpRequest get;
  get.method = "GET";
  get.target = "/hello";
  const HttpResponse gr = send_and_wait(get);
  EXPECT_EQ(gr.status, 200);
  EXPECT_EQ(gr.body, "world");

  client.Disconnect();
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

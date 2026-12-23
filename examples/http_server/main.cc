// NetIO HTTP 示例（T212）：HttpRouter 路由（路径参数/通配）+ chunked 流式响应 + 指标 + 优雅关闭。
// 用法：netio_http_server [--listen 127.0.0.1:8080]
//   curl http://127.0.0.1:8080/hello
//   curl http://127.0.0.1:8080/users/42?verbose=1
//   curl -X POST --data 'abc' http://127.0.0.1:8080/echo
//   curl -N http://127.0.0.1:8080/stream
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "netio/obs/metrics.h"
#include "netio/protocol/http_codec.h"
#include "netio/sdk/http_router.h"
#include "netio/sdk/net_server.h"

int main(int argc, char** argv) {
  using namespace netio;

  std::string addr = "127.0.0.1:8080";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf("usage: netio_http_server [--listen ip:port]\n");
      return 0;
    }
  }

  MetricsRegistry registry;
  HttpRouter router(&registry);
  (void)router.Get(
      "/hello",
      [](RequestContext&, const HttpRequest&, const HttpPathParams&) -> Result<HttpResponse> {
        return HttpResponse::Ok("world");
      });
  (void)router.Get("/users/:id",
                   [](RequestContext&, const HttpRequest& req,
                      const HttpPathParams& params) -> Result<HttpResponse> {
                     const auto query = ParseQueryString(req.query());
                     std::string body = "user=" + params.at("id");
                     if (const auto it = query.find("verbose"); it != query.end()) {
                       body += " verbose=" + it->second;
                     }
                     return HttpResponse::Ok(body);
                   });
  (void)router.Post(
      "/echo",
      [](RequestContext&, const HttpRequest& req, const HttpPathParams&) -> Result<HttpResponse> {
        return HttpResponse::Ok(req.body);
      });
  // 流式（chunked）响应：每秒推一条事件，共 3 条
  (void)router.Get(
      "/stream",
      [](RequestContext& ctx, const HttpRequest&, const HttpPathParams&) -> Result<HttpResponse> {
        HttpStreamWriter stream = ctx.MakeHttpStream();
        if (!stream.Begin(HttpResponse::Ok())) {
          return Error{ErrorCode::kInvalidState, 0, "stream begin failed"};
        }
        for (int i = 1; i <= 3; ++i) {
          stream.Write("data: tick " + std::to_string(i) + "\n\n");
        }
        stream.End();
        return HttpAlreadyReplied();
      });

  auto server = NetServer::Builder()
                    .Listen(addr)
                    .IoThreads(2)
                    .MessageTimeout(std::chrono::milliseconds(5000))  // 防 slowloris
                    .Protocol("http")
                    .On(router.AsAppHandler())
                    .Build();
  const Result<void> started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_http_server: start failed\n");
    return 1;
  }
  std::printf("netio_http_server listening on %s\n", server->listen_addr().c_str());
  std::fflush(stdout);
  server->Wait();  // SIGINT / SIGTERM 触发优雅关闭
  std::printf("netio_http_server: shutdown complete\n");
  return 0;
}

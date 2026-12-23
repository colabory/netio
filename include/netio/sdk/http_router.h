// NetIO public API: netio/sdk/http_router.h (T212)
// 轻量 HTTP 路由：按 method + 路径模式分发到业务处理器，接入统一 Handler（AsAppHandler）。
//  模式："/users/:id/profile"（:name 匹配单段并捕获）；"/static/*"（*
//  仅允许位于末尾，捕获剩余路径，键为 "*"）。 匹配：按注册顺序，同 method 先注册先匹配。
//  未命中：路径匹配但 method 不同 → 405 Method Not Allowed + Allow 头；完全未命中 → SetNotFound
//  或默认 404。 处理器签名含 RequestContext：返回值 ok 的 HttpResponse
//  由路由自动回复（keep-alive/关闭收尾）； 返回错误 → 自动回 500；流式/延迟回复：处理器用
//  ctx.MakeHttpStream() 或 ctx.ReplyAsync() 自行回复并 返回
//  HttpAlreadyReplied()（路由不再回复，指标 status 记为 "stream"）。 指标（构造传
//  MetricsRegistry）：netio_http_requests_total{method,status} 与
//  netio_http_request_duration_seconds（方法名基数保护：非常见大写短方法归入 "<other>"）。
// 生命周期：路由器须长于使用 AsAppHandler() 的服务端。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "netio/base/error.h"
#include "netio/protocol/http_codec.h"
#include "netio/sdk/app_handler.h"

namespace netio {

class MetricsRegistry;

// 路径参数表（键为模式中的 ":name" 或 "*"）。
using HttpPathParams = std::unordered_map<std::string, std::string>;

// 路由处理器返回值标记：表示处理器已自行回复（流式 / ReplyAsync），路由层不再自动回复。
inline HttpResponse HttpAlreadyReplied() {
  HttpResponse r;
  r.status = 0;
  return r;
}

class HttpRouter {
 public:
  using Handler = std::function<Result<HttpResponse>(RequestContext&, const HttpRequest&,
                                                     const HttpPathParams&)>;

  explicit HttpRouter(MetricsRegistry* metrics = nullptr);
  HttpRouter(const HttpRouter&) = delete;
  HttpRouter& operator=(const HttpRouter&) = delete;

  // 注册路由：空 method/handler、pattern 不以 '/' 开头或 '*' 不在末段 → kInvalidArgument。
  Result<void> Route(std::string method, std::string pattern, Handler handler);
  Result<void> Get(std::string pattern, Handler handler) {
    return Route("GET", std::move(pattern), std::move(handler));
  }
  Result<void> Post(std::string pattern, Handler handler) {
    return Route("POST", std::move(pattern), std::move(handler));
  }
  Result<void> Put(std::string pattern, Handler handler) {
    return Route("PUT", std::move(pattern), std::move(handler));
  }
  Result<void> Delete(std::string pattern, Handler handler) {
    return Route("DELETE", std::move(pattern), std::move(handler));
  }

  // 自定义未找到处理器（默认 404 "not found"）。
  void SetNotFound(Handler handler);

  // 统一 Handler 入口：NetServer::Builder().Protocol("http").On(router.AsAppHandler())。
  AppHandler AsAppHandler() const;

  // 静态路径模式匹配（供测试与复用）：成功时填充 params。
  static bool MatchPath(std::string_view pattern, std::string_view path, HttpPathParams* params);

 private:
  struct RouteEntry {
    std::string method;
    std::string pattern;
    Handler handler;
  };
  struct Metrics;  // 内部指标缓存（见 .cc）

  mutable std::mutex mu_;
  std::vector<RouteEntry> routes_;
  Handler not_found_;
  std::shared_ptr<Metrics> metrics_;
};

}  // namespace netio

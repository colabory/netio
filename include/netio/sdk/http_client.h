// NetIO public API: netio/sdk/http_client.h (T2xx 应用级 HTTP 客户端)
// 在 HttpClientCodec + NetClient 之上提供同步请求执行：URL 解析、应用级重试（传输层失败）
// 与重定向跟随（301/302/303/307/308）。
// 边界：仅 http://（https 返回 kUnsupported，需经 TLS 传输由调用方实现）；IPv6/userinfo 不支持；
// 每次尝试新建连接（不做连接池/keep-alive 复用）；重试默认仅幂等方法（GET/HEAD/PUT/DELETE/
// OPTIONS），非幂等方法需显式开启 retry_non_idempotent；同步阻塞 API，不可在 IO 线程调用。
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "netio/base/error.h"
#include "netio/protocol/http_codec.h"

namespace netio {

// 解析后的 HTTP URL（仅 http://host[:port][/path?query]）。
struct HttpUrl {
  std::string host;
  std::uint16_t port = 80;
  std::string path = "/";  // 含查询串，例如 "/a/b?x=1"

  // Host 头（非 80 端口时带 ":port"）。
  std::string HostHeader() const;
};

// 解析绝对 URL；非法返回 kInvalidArgument；https 返回 kUnsupported。
Result<HttpUrl> ParseHttpUrl(std::string_view url);

// 依据 base 解析 Location：绝对 URL / 协议相对 "//host/path" / 绝对路径 "/x" / "?query" /
// 相对路径（含 "." / ".." 段归一化）。
Result<HttpUrl> ResolveHttpUrl(const HttpUrl& base, std::string_view location);

// 单次逻辑请求（含重试与重定向）的最终结果。
struct HttpClientResult {
  HttpResponse response;  // 最终响应（不跟随/超上限时为该 3xx 响应本身）
  std::string final_url;  // 最终请求 URL
  int redirects = 0;      // 实际跟随的重定向次数
  int retries = 0;  // 最近一跳的传输级重试次数（总重试次数取各跳之和，见 total_retries）
  int total_retries = 0;  // 整个请求（所有跳）累计重试次数
};

class HttpClient {
 public:
  struct Options {
    std::chrono::milliseconds request_timeout{5000};  // 单次尝试（连接+发送+响应）总超时
    int max_retries = 1;  // 传输级失败（连接失败/超时/断开/发送失败）后的重试次数
    bool retry_non_idempotent = false;  // POST/PATCH 等非幂等方法是否也重试（默认否）
    int max_redirects = 5;              // 最大重定向跟随次数（0 = 不跟随）
    std::chrono::milliseconds retry_backoff{50};  // 第 n 次重试前等待 n × retry_backoff
  };

  HttpClient();
  explicit HttpClient(Options opt);

  // 同步执行请求（阻塞）：解析 URL → 每跳独立连接发送 HttpRequestMessage → 等待响应；
  // 传输失败按幂等性/选项重试；3xx 且带 Location 时按 max_redirects 跟随。
  // 错误返回：URL 非法 kInvalidArgument / https kUnsupported / 网络与超时错误（重试耗尽）。
  Result<HttpClientResult> Execute(
      const std::string& method, const std::string& url, const std::string& body = std::string(),
      const std::unordered_map<std::string, std::string>& headers = {});
  Result<HttpClientResult> Get(const std::string& url,
                               const std::unordered_map<std::string, std::string>& headers = {});
  Result<HttpClientResult> Post(const std::string& url, const std::string& body,
                                const std::unordered_map<std::string, std::string>& headers = {});

 private:
  struct AttemptResult {
    bool ok = false;
    Error error{};
    HttpResponse response;
  };
  AttemptResult OneAttempt(const std::string& method, const HttpUrl& url, const std::string& body,
                           const std::unordered_map<std::string, std::string>& headers) const;

  Options opt_;
};

}  // namespace netio

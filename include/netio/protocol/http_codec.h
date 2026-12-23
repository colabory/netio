// NetIO public API: netio/protocol/http_codec.h (T203)
// HTTP/1.1 服务端编解码器（零外部依赖）：字节流 → HttpRequestMessage；HttpResponseMessage →
// 字节流。 支持 GET/POST 等任意方法、Content-Length 请求体、管线化、keep-alive 语义（1.1 默认保持
// / 1.0 默认关闭）。 边界：仅服务端 codec；不支持 chunked 请求体（kFatal
// kUnsupported）、压缩、HTTP/2。
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "netio/protocol/codec.h"

namespace netio {

// 常见状态码的默认原因短语；未知状态码返回空串。
std::string_view HttpReasonPhrase(int status);

// URL 百分号解码（'+' 不转换；无效转义原样保留）。
std::string UrlDecode(std::string_view s);
// 解析查询串 "a=1&b=hello%20world"（'&' 分隔、'=' 赋值、'+'→空格并做 %XX 解码；重复键取最后一个）。
std::unordered_map<std::string, std::string> ParseQueryString(std::string_view query);

struct HttpRequest {
  std::string method;
  std::string target;
  std::string version = "HTTP/1.1";
  std::unordered_map<std::string, std::string> headers;  // 键统一小写
  std::string body;
  bool keep_alive = true;

  // 按名读取请求头（大小写不敏感）；不存在返回空 string_view。
  std::string_view Header(std::string_view name) const;
  // target 拆解：路径（'?' 之前）与查询串（'?' 之后，可空）。返回的 view 指向 target 存储。
  std::string_view path() const;
  std::string_view query() const;
};

struct HttpResponse {
  int status = 200;
  std::string reason = "OK";
  std::unordered_map<std::string, std::string> headers;  // 键统一小写
  std::string body;
  bool keep_alive = true;

  static HttpResponse Ok(std::string body = "");
  static HttpResponse Status(int code, std::string body = "");
  HttpResponse& SetHeader(const std::string& name, std::string value);
};

class HttpRequestMessage final : public Message {
 public:
  explicit HttpRequestMessage(HttpRequest r) : request(std::move(r)) {}
  HttpRequest request;
};

class HttpResponseMessage final : public Message {
 public:
  explicit HttpResponseMessage(HttpResponse r) : response(std::move(r)) {}
  HttpResponse response;
};

// 流式响应（T212）：chunked transfer-encoding 编码。
// HttpStreamStart 发响应头（忽略 body，自动 Transfer-Encoding: chunked）
// → HttpStreamChunk 若干数据块（空块忽略）→ HttpStreamEnd 以 "0\r\n\r\n" 终止。
class HttpStreamStart final : public Message {
 public:
  explicit HttpStreamStart(HttpResponse response_head) : head(std::move(response_head)) {}
  HttpResponse head;
};

class HttpStreamChunk final : public Message {
 public:
  explicit HttpStreamChunk(std::string chunk_data) : data(std::move(chunk_data)) {}
  std::string data;
};

class HttpStreamEnd final : public Message {
 public:
  HttpStreamEnd() = default;
};

// ---- HTTP/1.1 客户端编解码器（T216） ----
// 出站：HttpRequestMessage → 请求字节（自动 Host / Content-Length / Connection 头）；
// 入站：响应字节 → HttpResponseMessage（支持 Content-Length 与 chunked 响应体；1xx 中间响应
// 被忽略跳过；204/304 无体；无 Content-Length/Transfer-Encoding 的响应按空体处理）。
// 边界：不处理 HEAD 方法（响应体判定依据状态码而非请求方法）；连接复用/重试/重定向由上层负责。
class HttpClientCodec final : public Codec {
 public:
  struct Options {
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_body_bytes = std::size_t{8} * 1024 * 1024;
    std::string default_host = "localhost";  // 请求缺少 Host 头时使用
  };

  // 内部共享状态（请求方法 FIFO：HEAD 响应无体判定；跨同实例 Decoder/Encoder 共享）。
  struct Shared;

  HttpClientCodec();
  explicit HttpClientCodec(const Options& opt);

  std::string_view name() const noexcept override { return "http_client"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;
  const char* content_type() const noexcept override { return "text/plain"; }

  const Options& options() const noexcept { return opt_; }

 private:
  Options opt_;
  std::shared_ptr<Shared> shared_;
};

class HttpServerCodec final : public Codec {
 public:
  struct Options {
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_body_bytes = std::size_t{8} * 1024 * 1024;
  };

  // 内部共享状态（请求方法 FIFO：HEAD 响应省略响应体但保留 Content-Length；跨 Decoder/Encoder
  // 共享）。
  struct Shared;

  HttpServerCodec();
  explicit HttpServerCodec(const Options& opt);

  std::string_view name() const noexcept override { return "http"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;
  const char* content_type() const noexcept override { return "text/plain"; }

  const Options& options() const noexcept { return opt_; }

 private:
  Options opt_;
  std::shared_ptr<Shared> shared_;
};

}  // namespace netio

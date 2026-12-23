#include "netio/protocol/http_codec.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>

namespace netio {

// 请求方法 FIFO（T224：HEAD 响应语义）。容量有界，防止响应缺失时无限增长。
namespace {

class MethodQueue {
 public:
  void Push(std::string method) {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_.size() >= kMaxPending) {
      queue_.pop_front();
    }
    queue_.push_back(std::move(method));
  }
  std::string Pop() {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_.empty()) {
      return std::string();
    }
    std::string m = std::move(queue_.front());
    queue_.pop_front();
    return m;
  }

 private:
  static constexpr std::size_t kMaxPending = 4096;
  std::mutex mu_;
  std::deque<std::string> queue_;
};

}  // namespace

struct HttpServerCodec::Shared {
  MethodQueue methods;
};

struct HttpClientCodec::Shared {
  MethodQueue methods;
};

namespace {

std::string ToLower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

bool ContainsCaseInsensitive(std::string_view haystack, std::string_view needle) {
  const std::string h = ToLower(haystack);
  const std::string n = ToLower(needle);
  return h.find(n) != std::string::npos;
}

std::string_view TrimOws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

bool ParseContentLength(std::string_view s, std::size_t* out) {
  if (s.empty()) {
    return false;
  }
  std::size_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (v > (static_cast<std::size_t>(-1) - digit) / 10) {
      return false;  // 溢出
    }
    v = v * 10 + digit;
  }
  *out = v;
  return true;
}

// 解析 chunk-size 行（十六进制，允许 ";ext" 扩展后缀）。
bool ParseChunkSize(std::string_view line, std::size_t* out) {
  const std::size_t semi = line.find(';');
  if (semi != std::string_view::npos) {
    line = line.substr(0, semi);
  }
  line = TrimOws(line);
  if (line.empty() || line.size() > 16) {
    return false;
  }
  std::size_t v = 0;
  for (char c : line) {
    std::size_t digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<std::size_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = static_cast<std::size_t>(c - 'a') + 10u;
    } else if (c >= 'A' && c <= 'F') {
      digit = static_cast<std::size_t>(c - 'A') + 10u;
    } else {
      return false;
    }
    if (v > (static_cast<std::size_t>(-1) - digit) / 16) {
      return false;  // 溢出
    }
    v = v * 16 + digit;
  }
  *out = v;
  return true;
}

std::string SimpleErrorResponse(int status, std::string_view reason, std::string_view extra_headers,
                                std::string_view body) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " ";
  out += reason;
  out += "\r\n";
  out += extra_headers;
  out += "Connection: close\r\nContent-Length: ";
  out += std::to_string(body.size());
  out += "\r\n\r\n";
  out += body;
  return out;
}

// 解析一行 "name: value"（服务端请求头与客户端响应头共用；键小写、重复登记合并）。
Error ParseHeaderLine(std::string_view line,
                      std::unordered_map<std::string, std::string>* headers) {
  if (line.empty()) {
    return Error{};
  }
  const std::size_t colon = line.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return Error{ErrorCode::kDecodeError, 0, "HTTP bad header line"};
  }
  const std::string_view name = TrimOws(line.substr(0, colon));
  if (name.empty()) {
    return Error{ErrorCode::kDecodeError, 0, "HTTP empty header name"};
  }
  for (char c : name) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad header name"};
    }
  }
  const std::string value(TrimOws(line.substr(colon + 1)));
  const std::string key = ToLower(name);
  const auto it = headers->find(key);
  if (it != headers->end()) {
    if (key == "content-length") {
      return Error{ErrorCode::kDecodeError, 0, "HTTP duplicate content-length"};
    }
    it->second += ", ";
    it->second += value;
  } else {
    headers->emplace(key, value);
  }
  return Error{};
}

// 解析 chunked 体（buf 自 pos 起；服务端请求体与客户端响应体共用）：
//   返回 1 = 完成（*consumed = 体结束偏移，body 已填充）；
//        0 = 数据不足（需更多字节）；
//       -1 = 错误（*err 已填充）。
int ParseChunkedBody(const std::string& buf, std::size_t pos, std::size_t max_body_bytes,
                     std::size_t max_header_bytes, std::string* body, std::size_t* consumed,
                     Error* err) {
  for (;;) {
    const std::size_t nl = buf.find("\r\n", pos);
    if (nl == std::string::npos) {
      if (buf.size() - pos > 64) {
        *err = Error{ErrorCode::kDecodeError, 0, "HTTP chunk size line too long"};
        return -1;
      }
      return 0;
    }
    std::size_t chunk_size = 0;
    if (!ParseChunkSize(std::string_view(buf.data() + pos, nl - pos), &chunk_size)) {
      *err = Error{ErrorCode::kDecodeError, 0, "HTTP bad chunk size"};
      return -1;
    }
    if (chunk_size > max_body_bytes - body->size()) {
      *err = Error{ErrorCode::kFrameTooLarge, 0, "HTTP body too large"};
      return -1;
    }
    if (chunk_size == 0) {
      // trailer 段：逐行跳过直至空行
      std::size_t tpos = nl + 2;
      for (;;) {
        const std::size_t tnl = buf.find("\r\n", tpos);
        if (tnl == std::string::npos) {
          if (buf.size() - tpos > max_header_bytes) {
            *err = Error{ErrorCode::kFrameTooLarge, 0, "HTTP trailers too large"};
            return -1;
          }
          return 0;
        }
        if (tnl == tpos) {
          *consumed = tnl + 2;
          return 1;
        }
        tpos = tnl + 2;
      }
    }
    const std::size_t data_start = nl + 2;
    if (buf.size() < data_start + chunk_size + 2) {
      return 0;
    }
    if (buf[data_start + chunk_size] != '\r' || buf[data_start + chunk_size + 1] != '\n') {
      *err = Error{ErrorCode::kDecodeError, 0, "HTTP chunk not terminated by CRLF"};
      return -1;
    }
    body->append(buf, data_start, chunk_size);
    pos = data_start + chunk_size + 2;
  }
}

// ---------------------------------------------------------------------------
// 服务端 Decoder / Encoder
// ---------------------------------------------------------------------------

class HttpServerDecoder final : public Decoder {
 public:
  HttpServerDecoder(const HttpServerCodec::Options& opt,
                    std::shared_ptr<HttpServerCodec::Shared> shared)
      : opt_(opt), shared_(std::move(shared)) {}

  Result Feed(BufferView input) override {
    if (!input.empty()) {
      buf_.append(input.data(), input.size());
    }
    if (buf_.empty()) {
      return NeedMore();
    }
    // 1) 请求头结束标记
    const std::size_t header_end = buf_.find("\r\n\r\n");
    if (header_end == std::string::npos) {
      if (buf_.size() > opt_.max_header_bytes) {
        buf_.clear();
        return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP header too large");
      }
      return NeedMore();
    }
    const std::size_t head_len = header_end + 4;
    if (head_len > opt_.max_header_bytes) {
      buf_.clear();
      return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP header too large");
    }

    // 2) 解析请求行与头
    HttpRequest req;
    const std::string_view head(buf_.data(), header_end);
    std::size_t line_end = head.find("\r\n");
    const std::string_view request_line =
        line_end == std::string_view::npos ? head : head.substr(0, line_end);
    const Error re = ParseRequestLine(request_line, &req);
    if (!re.ok()) {
      buf_.clear();
      return ProtocolError(re);
    }
    if (line_end != std::string_view::npos) {
      std::string_view rest = head.substr(line_end + 2);
      while (!rest.empty()) {
        const std::size_t nl = rest.find("\r\n");
        const std::string_view line = nl == std::string_view::npos ? rest : rest.substr(0, nl);
        const Error he = ParseHeaderLine(line, &req.headers);
        if (!he.ok()) {
          buf_.clear();
          return ProtocolError(he);
        }
        if (nl == std::string_view::npos) {
          break;
        }
        rest.remove_prefix(nl + 2);
      }
    }

    // 3) 体定界：Transfer-Encoding: chunked 或 Content-Length
    bool chunked = false;
    std::size_t content_length = 0;
    if (const auto te = req.headers.find("transfer-encoding"); te != req.headers.end()) {
      if (ToLower(TrimOws(te->second)) != "chunked") {
        buf_.clear();
        return Fatal(ErrorCode::kUnsupported, 0, "HTTP transfer-encoding unsupported");
      }
      chunked = true;  // chunked 存在时忽略 Content-Length（RFC7230 §3.3.3）
    } else if (const auto cl = req.headers.find("content-length"); cl != req.headers.end()) {
      if (!ParseContentLength(TrimOws(cl->second), &content_length)) {
        buf_.clear();
        return ProtocolError(Error{ErrorCode::kDecodeError, 0, "HTTP bad content-length"});
      }
      if (content_length > opt_.max_body_bytes) {
        buf_.clear();
        return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP body too large");
      }
    }

    std::size_t consumed = 0;
    if (chunked) {
      Error cerr{};
      const int st = ParseChunkedBody(buf_, head_len, opt_.max_body_bytes, opt_.max_header_bytes,
                                      &req.body, &consumed, &cerr);
      if (st < 0) {
        buf_.clear();
        return (cerr.code == ErrorCode::kFrameTooLarge || cerr.code == ErrorCode::kUnsupported)
                   ? Fatal(cerr.code, 0, cerr.detail)
                   : ProtocolError(cerr);
      }
      if (st == 0) {
        return NeedMore();
      }
    } else {
      if (buf_.size() < head_len + content_length) {
        return NeedMore();
      }
      req.body.assign(buf_, head_len, content_length);
      consumed = head_len + content_length;
    }

    // 4) keep-alive 语义
    const auto conn_it = req.headers.find("connection");
    const std::string_view conn_val =
        conn_it == req.headers.end() ? std::string_view() : std::string_view(conn_it->second);
    if (req.version == "HTTP/1.1") {
      req.keep_alive = !ContainsCaseInsensitive(conn_val, "close");
    } else {
      req.keep_alive = ContainsCaseInsensitive(conn_val, "keep-alive");
    }
    buf_.erase(0, consumed);
    // T224：记录请求方法（供编码器判定 HEAD 响应无体）。
    shared_->methods.Push(req.method);

    Result r;
    r.status = Status::kFrame;
    r.message = std::make_unique<HttpRequestMessage>(std::move(req));
    return r;
  }

  void Reset() override { buf_.clear(); }

  std::size_t buffered_bytes() const noexcept override { return buf_.size(); }

  // T206：HTTP 语义错误响应（400/413/501），由服务端写出后优雅关闭。
  std::string ErrorResponse(const Error& err) override {
    if (err.code == ErrorCode::kFrameTooLarge) {
      return SimpleErrorResponse(413, "Payload Too Large", "", "payload too large");
    }
    if (err.code == ErrorCode::kUnsupported) {
      return SimpleErrorResponse(501, "Not Implemented", "", "not implemented");
    }
    return SimpleErrorResponse(400, "Bad Request", "", "bad request");
  }

 private:
  static Result NeedMore() {
    Result r;
    r.status = Status::kNeedMore;
    return r;
  }
  static Result ProtocolError(const Error& e) {
    Result r;
    r.status = Status::kError;
    r.error = e;
    return r;
  }
  static Result Fatal(ErrorCode code, int sys_errno, const char* detail) {
    Result r;
    r.status = Status::kFatal;
    r.error = Error{code, sys_errno, detail};
    return r;
  }

  static Error ParseRequestLine(std::string_view line, HttpRequest* req) {
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad request line"};
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1 || sp2 + 1 >= line.size()) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad request line"};
    }
    if (line.find(' ', sp2 + 1) != std::string_view::npos) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad request line"};
    }
    req->method.assign(line.substr(0, sp1));
    req->target.assign(line.substr(sp1 + 1, sp2 - sp1 - 1));
    req->version.assign(line.substr(sp2 + 1));
    if (req->version != "HTTP/1.1" && req->version != "HTTP/1.0") {
      return Error{ErrorCode::kDecodeError, 0, "HTTP unsupported version"};
    }
    return Error{};
  }

  const HttpServerCodec::Options opt_;
  std::shared_ptr<HttpServerCodec::Shared> shared_;
  std::string buf_;
};

class HttpServerEncoder final : public Encoder {
 public:
  explicit HttpServerEncoder(std::shared_ptr<HttpServerCodec::Shared> shared)
      : shared_(std::move(shared)) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "HttpServerEncoder null out"};
    }
    // T212：流式（chunked）响应
    if (const auto* start = dynamic_cast<const HttpStreamStart*>(&msg)) {
      head_response_ = shared_->methods.Pop() == "HEAD";
      const HttpResponse& r = start->head;
      std::string wire = "HTTP/1.1 " + std::to_string(r.status) + " ";
      wire += r.reason.empty() ? std::string(HttpReasonPhrase(r.status)) : r.reason;
      wire += "\r\n";
      bool has_te = false;
      bool has_connection = false;
      for (const auto& kv : r.headers) {
        const std::string key = ToLower(kv.first);
        if (key == "content-length") {
          continue;  // chunked 流不发送 Content-Length
        }
        if (key == "transfer-encoding") {
          has_te = true;
        } else if (key == "connection") {
          has_connection = true;
        }
        wire += kv.first;
        wire += ": ";
        wire += kv.second;
        wire += "\r\n";
      }
      if (!has_te) {
        wire += "Transfer-Encoding: chunked\r\n";
      }
      if (!has_connection) {
        wire += r.keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
      }
      wire += "\r\n";
      out->append(wire);
      return Error{};
    }
    if (const auto* chunk = dynamic_cast<const HttpStreamChunk*>(&msg)) {
      if (head_response_) {
        return Error{};  // HEAD 响应无体（T224）
      }
      if (!chunk->data.empty()) {
        static constexpr char kHex[] = "0123456789abcdef";
        const std::size_t n = chunk->data.size();
        std::string len_hex;
        std::size_t v = n;
        do {
          len_hex.push_back(kHex[v & 0xFu]);
          v >>= 4;
        } while (v != 0);
        std::reverse(len_hex.begin(), len_hex.end());
        out->append(len_hex);
        out->append("\r\n");
        out->append(chunk->data);
        out->append("\r\n");
      }
      return Error{};
    }
    if (dynamic_cast<const HttpStreamEnd*>(&msg) != nullptr) {
      if (head_response_) {
        head_response_ = false;
        return Error{};  // HEAD 流式响应：结束时不写终止块
      }
      out->append("0\r\n\r\n");
      return Error{};
    }
    const auto* m = dynamic_cast<const HttpResponseMessage*>(&msg);
    if (m == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "HttpServerEncoder: expected HttpResponseMessage"};
    }
    // T224：HEAD 响应保留 Content-Length 头但不发送响应体。
    const bool head_response = shared_->methods.Pop() == "HEAD";
    const HttpResponse& r = m->response;
    std::string wire = "HTTP/1.1 " + std::to_string(r.status) + " ";
    wire += r.reason.empty() ? std::string(HttpReasonPhrase(r.status)) : r.reason;
    wire += "\r\n";
    bool has_content_length = false;
    bool has_connection = false;
    for (const auto& kv : r.headers) {
      const std::string key = ToLower(kv.first);
      if (key == "content-length") {
        has_content_length = true;
      } else if (key == "connection") {
        has_connection = true;
      }
      wire += kv.first;
      wire += ": ";
      wire += kv.second;
      wire += "\r\n";
    }
    if (!has_content_length) {
      wire += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    }
    if (!has_connection) {
      wire += r.keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    }
    wire += "\r\n";
    if (!head_response) {
      wire += r.body;
    }
    out->append(wire);
    return Error{};
  }

 private:
  std::shared_ptr<HttpServerCodec::Shared> shared_;
  bool head_response_ = false;
};

// ---------------------------------------------------------------------------
// 客户端 Decoder / Encoder（T216）
// ---------------------------------------------------------------------------

class HttpClientDecoder final : public Decoder {
 public:
  HttpClientDecoder(const HttpClientCodec::Options& opt,
                    std::shared_ptr<HttpClientCodec::Shared> shared)
      : opt_(opt), shared_(std::move(shared)) {}

  Result Feed(BufferView input) override {
    if (!input.empty()) {
      buf_.append(input.data(), input.size());
    }
    for (;;) {
      if (buf_.empty()) {
        return NeedMore();
      }
      // 1) 响应头结束标记
      const std::size_t header_end = buf_.find("\r\n\r\n");
      if (header_end == std::string::npos) {
        if (buf_.size() > opt_.max_header_bytes) {
          buf_.clear();
          return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP response header too large");
        }
        return NeedMore();
      }
      const std::size_t head_len = header_end + 4;
      if (head_len > opt_.max_header_bytes) {
        buf_.clear();
        return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP response header too large");
      }
      // 2) 状态行与头
      HttpResponse resp;
      std::string version;
      const std::string_view head(buf_.data(), header_end);
      const std::size_t line_end = head.find("\r\n");
      const std::string_view status_line =
          line_end == std::string_view::npos ? head : head.substr(0, line_end);
      const Error se = ParseStatusLine(status_line, &version, &resp);
      if (!se.ok()) {
        buf_.clear();
        return ProtocolError(se);
      }
      if (line_end != std::string_view::npos) {
        std::string_view rest = head.substr(line_end + 2);
        while (!rest.empty()) {
          const std::size_t nl = rest.find("\r\n");
          const std::string_view line = nl == std::string_view::npos ? rest : rest.substr(0, nl);
          const Error he = ParseHeaderLine(line, &resp.headers);
          if (!he.ok()) {
            buf_.clear();
            return ProtocolError(he);
          }
          if (nl == std::string_view::npos) {
            break;
          }
          rest.remove_prefix(nl + 2);
        }
      }
      // 3) 体定界（1xx/204/304 无体；T224：HEAD 请求的响应无体，即使带 Content-Length）
      const bool interim = resp.status >= 100 && resp.status < 200;
      const bool head_response = !interim && shared_->methods.Pop() == "HEAD";
      bool chunked = false;
      std::size_t content_length = 0;
      if (const auto te = resp.headers.find("transfer-encoding"); te != resp.headers.end()) {
        if (ToLower(TrimOws(te->second)) != "chunked") {
          buf_.clear();
          return Fatal(ErrorCode::kUnsupported, 0, "HTTP transfer-encoding unsupported");
        }
        chunked = true;
      } else if (const auto cl = resp.headers.find("content-length"); cl != resp.headers.end()) {
        if (!ParseContentLength(TrimOws(cl->second), &content_length)) {
          buf_.clear();
          return ProtocolError(Error{ErrorCode::kDecodeError, 0, "HTTP bad content-length"});
        }
        if (content_length > opt_.max_body_bytes) {
          buf_.clear();
          return Fatal(ErrorCode::kFrameTooLarge, 0, "HTTP body too large");
        }
      }
      const bool no_body = interim || head_response || resp.status == 204 || resp.status == 304;
      std::size_t consumed = 0;
      if (no_body) {
        consumed = head_len;
      } else if (chunked) {
        Error cerr{};
        const int st = ParseChunkedBody(buf_, head_len, opt_.max_body_bytes, opt_.max_header_bytes,
                                        &resp.body, &consumed, &cerr);
        if (st < 0) {
          buf_.clear();
          return cerr.code == ErrorCode::kFrameTooLarge ? Fatal(cerr.code, 0, cerr.detail)
                                                        : ProtocolError(cerr);
        }
        if (st == 0) {
          return NeedMore();
        }
      } else {
        if (buf_.size() < head_len + content_length) {
          return NeedMore();
        }
        resp.body.assign(buf_, head_len, content_length);
        consumed = head_len + content_length;
      }
      // 4) keep-alive 语义
      const auto conn_it = resp.headers.find("connection");
      const std::string_view conn_val =
          conn_it == resp.headers.end() ? std::string_view() : std::string_view(conn_it->second);
      if (version == "HTTP/1.1") {
        resp.keep_alive = !ContainsCaseInsensitive(conn_val, "close");
      } else {
        resp.keep_alive = ContainsCaseInsensitive(conn_val, "keep-alive");
      }
      buf_.erase(0, consumed);
      if (resp.status >= 100 && resp.status < 200) {
        continue;  // 1xx 中间响应（如 100 Continue）：忽略并继续解析最终响应
      }
      Result r;
      r.status = Status::kFrame;
      r.message = std::make_unique<HttpResponseMessage>(std::move(resp));
      return r;
    }
  }

  void Reset() override { buf_.clear(); }

  std::size_t buffered_bytes() const noexcept override { return buf_.size(); }

 private:
  static Result NeedMore() {
    Result r;
    r.status = Status::kNeedMore;
    return r;
  }
  static Result ProtocolError(const Error& e) {
    Result r;
    r.status = Status::kError;
    r.error = e;
    return r;
  }
  static Result Fatal(ErrorCode code, int sys_errno, const char* detail) {
    Result r;
    r.status = Status::kFatal;
    r.error = Error{code, sys_errno, detail};
    return r;
  }

  static Error ParseStatusLine(std::string_view line, std::string* version, HttpResponse* resp) {
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad status line"};
    }
    const std::string_view ver = line.substr(0, sp1);
    if (ver != "HTTP/1.1" && ver != "HTTP/1.0") {
      return Error{ErrorCode::kDecodeError, 0, "HTTP unsupported version"};
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    const std::string_view code_str =
        sp2 == std::string_view::npos ? line.substr(sp1 + 1) : line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (code_str.size() != 3) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP bad status code"};
    }
    int code = 0;
    for (char c : code_str) {
      if (c < '0' || c > '9') {
        return Error{ErrorCode::kDecodeError, 0, "HTTP bad status code"};
      }
      code = code * 10 + (c - '0');
    }
    if (code < 100 || code > 599) {
      return Error{ErrorCode::kDecodeError, 0, "HTTP status code out of range"};
    }
    version->assign(ver);
    resp->status = code;
    resp->reason.assign(sp2 == std::string_view::npos ? std::string_view() : line.substr(sp2 + 1));
    return Error{};
  }

  const HttpClientCodec::Options opt_;
  std::shared_ptr<HttpClientCodec::Shared> shared_;
  std::string buf_;
};

class HttpClientEncoder final : public Encoder {
 public:
  HttpClientEncoder(std::shared_ptr<HttpClientCodec::Shared> shared, std::string default_host)
      : shared_(std::move(shared)), default_host_(std::move(default_host)) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "HttpClientEncoder null out"};
    }
    const auto* m = dynamic_cast<const HttpRequestMessage*>(&msg);
    if (m == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "HttpClientEncoder: expected HttpRequestMessage"};
    }
    const HttpRequest& r = m->request;
    if (r.method.empty() || r.target.empty()) {
      return Error{ErrorCode::kEncodeError, 0, "HttpClientEncoder: empty method/target"};
    }
    shared_->methods.Push(r.method);  // T224：记录方法供响应解码器判定 HEAD
    std::string wire = r.method + " " + r.target + " HTTP/1.1\r\n";
    bool has_host = false;
    bool has_cl = false;
    bool has_conn = false;
    for (const auto& kv : r.headers) {
      const std::string key = ToLower(kv.first);
      if (key == "host") {
        has_host = true;
      } else if (key == "content-length") {
        has_cl = true;
      } else if (key == "connection") {
        has_conn = true;
      }
      wire += kv.first;
      wire += ": ";
      wire += kv.second;
      wire += "\r\n";
    }
    if (!has_host) {
      wire += "Host: " + default_host_ + "\r\n";
    }
    if (!has_cl) {
      wire += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    }
    if (!has_conn) {
      wire += r.keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    }
    wire += "\r\n";
    wire += r.body;
    out->append(wire);
    return Error{};
  }

 private:
  std::shared_ptr<HttpClientCodec::Shared> shared_;
  std::string default_host_;
};

}  // namespace

std::string_view HttpReasonPhrase(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 201:
      return "Created";
    case 204:
      return "No Content";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 413:
      return "Payload Too Large";
    case 426:
      return "Upgrade Required";
    case 500:
      return "Internal Server Error";
    case 501:
      return "Not Implemented";
    case 503:
      return "Service Unavailable";
    default:
      return "";
  }
}

std::string_view HttpRequest::Header(std::string_view name) const {
  const auto it = headers.find(ToLower(name));
  if (it == headers.end()) {
    return std::string_view();
  }
  return it->second;
}

std::string_view HttpRequest::path() const {
  const std::size_t q = target.find('?');
  return q == std::string::npos ? std::string_view(target) : std::string_view(target).substr(0, q);
}

std::string_view HttpRequest::query() const {
  const std::size_t q = target.find('?');
  return q == std::string::npos ? std::string_view() : std::string_view(target).substr(q + 1);
}

std::string UrlDecode(std::string_view s) {
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  };
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_val(s[i + 1]);
      const int lo = hex_val(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

std::unordered_map<std::string, std::string> ParseQueryString(std::string_view query) {
  std::unordered_map<std::string, std::string> out;
  std::size_t pos = 0;
  while (pos <= query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair =
        amp == std::string_view::npos ? query.substr(pos) : query.substr(pos, amp - pos);
    if (!pair.empty()) {
      const std::size_t eq = pair.find('=');
      std::string_view key = eq == std::string_view::npos ? pair : pair.substr(0, eq);
      std::string_view val =
          eq == std::string_view::npos ? std::string_view() : pair.substr(eq + 1);
      auto decode_plus = [](std::string_view sv) {
        std::string tmp(sv);
        for (char& c : tmp) {
          if (c == '+') {
            c = ' ';
          }
        }
        return UrlDecode(tmp);
      };
      out[decode_plus(key)] = decode_plus(val);
    }
    if (amp == std::string_view::npos) {
      break;
    }
    pos = amp + 1;
  }
  return out;
}

HttpResponse HttpResponse::Ok(std::string body) {
  HttpResponse r;
  r.status = 200;
  r.reason = "OK";
  r.body = std::move(body);
  return r;
}

HttpResponse HttpResponse::Status(int code, std::string body) {
  HttpResponse r;
  r.status = code;
  r.reason = std::string(HttpReasonPhrase(code));
  r.body = std::move(body);
  return r;
}

HttpResponse& HttpResponse::SetHeader(const std::string& name, std::string value) {
  headers[ToLower(name)] = std::move(value);
  return *this;
}

HttpServerCodec::HttpServerCodec() : HttpServerCodec(Options()) {}

HttpServerCodec::HttpServerCodec(const Options& opt)
    : opt_(opt), shared_(std::make_shared<Shared>()) {}

std::unique_ptr<Decoder> HttpServerCodec::NewDecoder() const {
  return std::make_unique<HttpServerDecoder>(opt_, shared_);
}

std::unique_ptr<Encoder> HttpServerCodec::NewEncoder() const {
  return std::make_unique<HttpServerEncoder>(shared_);
}

HttpClientCodec::HttpClientCodec() : HttpClientCodec(Options()) {}

HttpClientCodec::HttpClientCodec(const Options& opt)
    : opt_(opt), shared_(std::make_shared<Shared>()) {}

std::unique_ptr<Decoder> HttpClientCodec::NewDecoder() const {
  return std::make_unique<HttpClientDecoder>(opt_, shared_);
}

std::unique_ptr<Encoder> HttpClientCodec::NewEncoder() const {
  return std::make_unique<HttpClientEncoder>(shared_, opt_.default_host);
}

}  // namespace netio

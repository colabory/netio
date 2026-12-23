#include "netio/sdk/http_client.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "netio/sdk/net_client.h"

namespace netio {

namespace {

using std::chrono::milliseconds;

std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ToLower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string ToUpper(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

// 去掉片段（'#' 起）。
std::string_view StripFragment(std::string_view s) {
  const std::size_t pos = s.find('#');
  return pos == std::string_view::npos ? s : s.substr(0, pos);
}

// 归一化以 '/' 开头的路径（可含 '?' 查询串）：折叠 "." / ".." 段，保留查询串。
std::string NormalizePath(std::string_view path_and_query) {
  std::string_view path = path_and_query;
  std::string_view query;
  const std::size_t qpos = path_and_query.find('?');
  if (qpos != std::string_view::npos) {
    path = path_and_query.substr(0, qpos);
    query = path_and_query.substr(qpos);
  }
  std::vector<std::string_view> segments;
  std::size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') {
      ++i;
    }
    const std::size_t start = i;
    while (i < path.size() && path[i] != '/') {
      ++i;
    }
    const std::string_view seg = path.substr(start, i - start);
    if (seg.empty() || seg == ".") {
      continue;
    }
    if (seg == "..") {
      if (!segments.empty()) {
        segments.pop_back();
      }
      continue;
    }
    segments.push_back(seg);
  }
  std::string out;
  if (segments.empty()) {
    out = "/";
  } else {
    for (const auto& seg : segments) {
      out.push_back('/');
      out += seg;
    }
  }
  out += query;
  return out;
}

bool IsRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool IsIdempotentMethod(const std::string& method_upper) {
  return method_upper == "GET" || method_upper == "HEAD" || method_upper == "PUT" ||
         method_upper == "DELETE" || method_upper == "OPTIONS";
}

std::string FindHeader(const std::unordered_map<std::string, std::string>& headers,
                       std::string_view lower_name) {
  const auto it = headers.find(std::string(lower_name));
  if (it != headers.end()) {
    return it->second;
  }
  for (const auto& kv : headers) {
    if (ToLower(kv.first) == lower_name) {
      return kv.second;
    }
  }
  return std::string();
}

std::string FormatUrl(const HttpUrl& url) {
  return "http://" + url.HostHeader() + url.path;
}

}  // namespace

std::string HttpUrl::HostHeader() const {
  if (port == 80) {
    return host;
  }
  return host + ":" + std::to_string(port);
}

Result<HttpUrl> ParseHttpUrl(std::string_view url) {
  url = Trim(url);
  if (url.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: empty url"};
  }
  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: missing scheme"};
  }
  const std::string scheme = ToLower(url.substr(0, scheme_end));
  if (scheme == "https") {
    return Error{ErrorCode::kUnsupported, 0, "HttpUrl: https requires TLS transport"};
  }
  if (scheme != "http") {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: unsupported scheme"};
  }
  std::string_view rest = StripFragment(url.substr(scheme_end + 3));
  if (rest.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: empty authority"};
  }
  const std::size_t auth_end = rest.find_first_of("/?");
  const std::string_view authority =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  std::string_view path =
      auth_end == std::string_view::npos ? std::string_view() : rest.substr(auth_end);
  if (authority.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: empty host"};
  }
  if (authority.front() == '[') {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: IPv6 literals unsupported"};
  }
  if (authority.find('@') != std::string_view::npos) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: userinfo unsupported"};
  }
  HttpUrl out;
  const std::size_t colon = authority.find(':');
  if (colon == std::string_view::npos) {
    out.host = std::string(authority);
  } else {
    out.host = std::string(authority.substr(0, colon));
    const std::string_view port_str = authority.substr(colon + 1);
    if (port_str.empty() || port_str.size() > 5) {
      return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: bad port"};
    }
    std::uint32_t port = 0;
    for (const char c : port_str) {
      if (c < '0' || c > '9') {
        return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: bad port"};
      }
      port = port * 10 + static_cast<std::uint32_t>(c - '0');
    }
    if (port == 0 || port > 65535) {
      return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: port out of range"};
    }
    out.port = static_cast<std::uint16_t>(port);
  }
  if (out.host.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: empty host"};
  }
  if (path.empty()) {
    out.path = "/";
  } else if (path.front() == '?') {
    out.path = "/" + std::string(path);
  } else {
    out.path = std::string(path);
  }
  return Result<HttpUrl>(std::move(out));
}

Result<HttpUrl> ResolveHttpUrl(const HttpUrl& base, std::string_view location) {
  location = Trim(StripFragment(location));
  if (location.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpUrl: empty location"};
  }
  if (location.rfind("//", 0) == 0) {
    return ParseHttpUrl("http:" + std::string(location));
  }
  if (location.find("://") != std::string_view::npos) {
    return ParseHttpUrl(location);
  }
  HttpUrl out = base;
  if (location.front() == '/') {
    out.path = NormalizePath(location);
    return Result<HttpUrl>(std::move(out));
  }
  const std::size_t qpos = base.path.find('?');
  std::string_view base_path(base.path);  // 注意：std::string::substr 返回临时串，不能直接构造 view
  base_path = base_path.substr(0, qpos);
  if (location.front() == '?') {
    out.path = std::string(base_path) + std::string(location);
    return Result<HttpUrl>(std::move(out));
  }
  const std::size_t slash = base_path.rfind('/');
  const std::string dir = slash == std::string_view::npos
                              ? std::string("/")
                              : std::string(base_path.substr(0, slash + 1));
  out.path = NormalizePath(dir + std::string(location));
  return Result<HttpUrl>(std::move(out));
}

HttpClient::HttpClient() : HttpClient(Options{}) {}

HttpClient::HttpClient(Options opt) : opt_(opt) {}

HttpClient::AttemptResult HttpClient::OneAttempt(
    const std::string& method, const HttpUrl& url, const std::string& body,
    const std::unordered_map<std::string, std::string>& headers) const {
  AttemptResult out;
  NetClient::Options copt;
  copt.addr = url.host + ":" + std::to_string(url.port);
  copt.protocol = "http_client";
  copt.connect_timeout = opt_.request_timeout;
  copt.max_reconnect_attempts = 0;
  const std::string host_header = url.HostHeader();
  copt.codec_factory = [default_host = url.host]() -> std::unique_ptr<Codec> {
    HttpClientCodec::Options o;
    o.default_host = default_host;
    return std::make_unique<HttpClientCodec>(o);
  };

  NetClient client(copt);
  std::mutex mu;
  std::condition_variable cv;
  bool connected = false;
  bool done = false;
  bool failed = false;
  Error failure{};
  HttpResponse response;

  client.SetOnConnected([&] {
    {
      std::lock_guard<std::mutex> lock(mu);
      connected = true;
    }
    cv.notify_all();
  });
  client.SetOnDisconnected([&](CloseReason) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!done) {
        failed = true;
        failure = Error{ErrorCode::kConnectionClosed, 0, "http client: connection closed"};
      }
    }
    cv.notify_all();
  });
  client.SetHandler([&](RequestContext&, MessagePtr msg) -> Error {
    auto* m = dynamic_cast<HttpResponseMessage*>(msg.get());
    if (m == nullptr) {
      return Error{};
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      response = std::move(m->response);
      done = true;
    }
    cv.notify_all();
    return Error{};
  });

  const auto deadline = std::chrono::steady_clock::now() + opt_.request_timeout;
  const auto connect_result = client.Connect();
  if (!connect_result.ok()) {
    out.error = connect_result.error();
    return out;
  }
  {
    std::unique_lock<std::mutex> lock(mu);
    while (!connected && !failed) {
      if (cv.wait_until(lock, deadline) == std::cv_status::timeout) {
        break;
      }
    }
    if (!connected) {
      const Error e =
          failed ? failure : Error{ErrorCode::kTimeout, 0, "http client: connect timeout"};
      lock.unlock();
      client.Disconnect();
      out.error = e;
      return out;
    }
  }

  HttpRequest req;
  req.method = method;
  req.target = url.path;
  for (const auto& kv : headers) {
    req.headers[ToLower(kv.first)] = kv.second;
  }
  if (req.headers.find("host") == req.headers.end()) {
    req.headers["host"] = host_header;
  }
  req.body = body;
  const auto sent = client.SendMessage(std::make_unique<HttpRequestMessage>(std::move(req)));
  if (!sent.ok() || sent.value().status == SendResult::Status::kRejected) {
    out.error = !sent.ok() ? sent.error() : sent.value().error;
    if (out.error.ok()) {
      out.error = Error{ErrorCode::kQueueFull, 0, "http client: send rejected"};
    }
    client.Disconnect();
    return out;
  }
  {
    std::unique_lock<std::mutex> lock(mu);
    while (!done && !failed) {
      if (cv.wait_until(lock, deadline) == std::cv_status::timeout) {
        break;
      }
    }
    if (done) {
      out.ok = true;
      out.response = std::move(response);
    } else if (failed) {
      out.error = failure;
    } else {
      out.error = Error{ErrorCode::kTimeout, 0, "http client: response timeout"};
    }
  }
  client.Disconnect();
  return out;
}

Result<HttpClientResult> HttpClient::Execute(
    const std::string& method, const std::string& url, const std::string& body,
    const std::unordered_map<std::string, std::string>& headers) {
  if (method.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpClient: empty method"};
  }
  const auto parsed = ParseHttpUrl(url);
  if (!parsed.ok()) {
    return parsed.error();
  }
  HttpUrl current = parsed.value();
  std::string current_method = ToUpper(method);
  std::string current_body = body;
  HttpClientResult result;
  int redirects = 0;
  for (;;) {
    int retries = 0;
    AttemptResult attempt;
    for (;;) {
      attempt = OneAttempt(current_method, current, current_body, headers);
      if (attempt.ok) {
        break;
      }
      const bool can_retry = retries < opt_.max_retries &&
                             (IsIdempotentMethod(current_method) || opt_.retry_non_idempotent);
      if (!can_retry) {
        return attempt.error;
      }
      ++retries;
      ++result.total_retries;
      if (opt_.retry_backoff > milliseconds::zero()) {
        std::this_thread::sleep_for(opt_.retry_backoff * retries);
      }
    }
    const int status = attempt.response.status;
    if (opt_.max_redirects > 0 && redirects < opt_.max_redirects && IsRedirectStatus(status)) {
      const std::string location = FindHeader(attempt.response.headers, "location");
      if (!location.empty()) {
        const auto next = ResolveHttpUrl(current, location);
        if (!next.ok()) {
          return next.error();
        }
        // 303：一律改 GET；301/302 对 POST 改 GET（浏览器惯例）；307/308 保持方法与体。
        if (status == 303 || ((status == 301 || status == 302) && current_method == "POST")) {
          current_method = "GET";
          current_body.clear();
        }
        current = next.value();
        ++redirects;
        result.redirects = redirects;
        continue;
      }
    }
    result.response = std::move(attempt.response);
    result.final_url = FormatUrl(current);
    return Result<HttpClientResult>(std::move(result));
  }
}

Result<HttpClientResult> HttpClient::Get(
    const std::string& url, const std::unordered_map<std::string, std::string>& headers) {
  return Execute("GET", url, std::string(), headers);
}

Result<HttpClientResult> HttpClient::Post(
    const std::string& url, const std::string& body,
    const std::unordered_map<std::string, std::string>& headers) {
  return Execute("POST", url, body, headers);
}

}  // namespace netio

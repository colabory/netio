#include "netio/sdk/http_router.h"

#include <chrono>
#include <utility>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

namespace {

std::string SanitizeMethod(std::string_view method) {
  if (method.empty() || method.size() > 8) {
    return "<other>";
  }
  for (char c : method) {
    if (c < 'A' || c > 'Z') {
      return "<other>";
    }
  }
  return std::string(method);
}

std::vector<std::string_view> SplitPath(std::string_view s) {
  std::vector<std::string_view> segs;
  std::size_t i = 0;
  while (i < s.size()) {
    if (s[i] == '/') {
      ++i;
      continue;
    }
    std::size_t j = i;
    while (j < s.size() && s[j] != '/') {
      ++j;
    }
    segs.push_back(s.substr(i, j - i));
    i = j;
  }
  return segs;
}

bool ValidPattern(std::string_view pattern) {
  if (pattern.empty() || pattern.front() != '/') {
    return false;
  }
  const auto segs = SplitPath(pattern);
  for (std::size_t i = 0; i < segs.size(); ++i) {
    if (segs[i] == "*" && i + 1 != segs.size()) {
      return false;  // '*' 必须位于末尾
    }
  }
  return true;
}

}  // namespace

struct HttpRouter::Metrics {
  MetricsRegistry* registry = nullptr;
  Histogram* duration = nullptr;
  std::mutex mu;
  std::unordered_map<std::string, Counter*> counters;

  void Observe(std::string_view method, const std::string& status, double seconds) {
    if (registry == nullptr) {
      return;
    }
    if (duration != nullptr) {
      duration->Observe(seconds);
    }
    const std::string m = SanitizeMethod(method);
    std::string key = m + ":" + status;
    Counter* counter = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu);
      const auto it = counters.find(key);
      if (it != counters.end()) {
        counter = it->second;
      } else {
        counter = registry->RegisterCounter(metrics::kHttpRequestsTotal,
                                            {{"method", m}, {"status", status}});
        counters.emplace(std::move(key), counter);
      }
    }
    if (counter != nullptr) {
      counter->Inc();
    }
  }
};

HttpRouter::HttpRouter(MetricsRegistry* metrics) : metrics_(std::make_shared<Metrics>()) {
  metrics_->registry = metrics;
  if (metrics != nullptr) {
    metrics_->duration = metrics->RegisterHistogram(metrics::kHttpRequestDurationSeconds);
  }
}

Result<void> HttpRouter::Route(std::string method, std::string pattern, Handler handler) {
  if (method.empty() || !handler || !ValidPattern(pattern)) {
    return Error{ErrorCode::kInvalidArgument, 0, "HttpRouter::Route invalid argument"};
  }
  std::lock_guard<std::mutex> lock(mu_);
  routes_.push_back(RouteEntry{std::move(method), std::move(pattern), std::move(handler)});
  return Result<void>();
}

void HttpRouter::SetNotFound(Handler handler) {
  std::lock_guard<std::mutex> lock(mu_);
  not_found_ = std::move(handler);
}

bool HttpRouter::MatchPath(std::string_view pattern, std::string_view path,
                           HttpPathParams* params) {
  const auto ps = SplitPath(pattern);
  const auto xs = SplitPath(path);
  HttpPathParams local;
  for (std::size_t i = 0; i < ps.size(); ++i) {
    if (ps[i] == "*") {
      std::string rest;
      for (std::size_t k = i; k < xs.size(); ++k) {
        if (!rest.empty()) {
          rest += '/';
        }
        rest.append(xs[k]);
      }
      local["*"] = std::move(rest);
      if (params != nullptr) {
        *params = std::move(local);
      }
      return true;
    }
    if (i >= xs.size()) {
      return false;
    }
    if (ps[i].size() > 1 && ps[i][0] == ':') {
      local[std::string(ps[i].substr(1))] = std::string(xs[i]);
      continue;
    }
    if (ps[i] != xs[i]) {
      return false;
    }
  }
  if (xs.size() != ps.size()) {
    return false;
  }
  if (params != nullptr) {
    *params = std::move(local);
  }
  return true;
}

AppHandler HttpRouter::AsAppHandler() const {
  const std::shared_ptr<Metrics> metrics = metrics_;
  return [this, metrics](RequestContext& ctx, MessagePtr msg) -> Error {
    auto* req_msg = dynamic_cast<HttpRequestMessage*>(msg.get());
    if (req_msg == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "HttpRouter: expected HttpRequestMessage"};
    }
    const HttpRequest& req = req_msg->request;
    const std::string_view path = req.path();
    const auto begin = std::chrono::steady_clock::now();

    Handler handler;
    Handler not_found;
    HttpPathParams params;
    bool path_exists = false;
    std::string allow;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (const auto& route : routes_) {
        HttpPathParams tmp;
        if (!MatchPath(route.pattern, path, &tmp)) {
          continue;
        }
        path_exists = true;
        // T224：HEAD 未显式注册时回退到同路径的 GET 处理器（响应体由服务端 codec 自动省略）。
        if ((route.method == req.method || (req.method == "HEAD" && route.method == "GET")) &&
            !handler) {
          handler = route.handler;
          params = std::move(tmp);
        }
        if (!allow.empty()) {
          allow += ", ";
        }
        allow += route.method;
      }
      not_found = not_found_;
    }

    std::string status_label;
    Error reply_err{};
    if (handler) {
      Result<HttpResponse> r = handler(ctx, req, params);
      if (r.ok() && r.value().status == 0) {
        // 处理器已自行回复（流式 / ReplyAsync）
        status_label = "stream";
      } else {
        HttpResponse resp =
            r.ok() ? std::move(r.value()) : HttpResponse::Status(500, "internal error");
        status_label = std::to_string(resp.status);
        reply_err = ctx.Reply(std::make_unique<HttpResponseMessage>(std::move(resp)));
      }
    } else if (path_exists) {
      HttpResponse resp = HttpResponse::Status(405, "method not allowed");
      resp.SetHeader("Allow", allow);
      status_label = "405";
      reply_err = ctx.Reply(std::make_unique<HttpResponseMessage>(std::move(resp)));
    } else if (not_found) {
      Result<HttpResponse> r = not_found(ctx, req, params);
      if (r.ok() && r.value().status == 0) {
        status_label = "stream";
      } else {
        HttpResponse resp =
            r.ok() ? std::move(r.value()) : HttpResponse::Status(500, "internal error");
        status_label = std::to_string(resp.status);
        reply_err = ctx.Reply(std::make_unique<HttpResponseMessage>(std::move(resp)));
      }
    } else {
      status_label = "404";
      reply_err =
          ctx.Reply(std::make_unique<HttpResponseMessage>(HttpResponse::Status(404, "not found")));
    }
    if (metrics != nullptr) {
      metrics->Observe(
          req.method, status_label,
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
    }
    return reply_err;
  };
}

}  // namespace netio

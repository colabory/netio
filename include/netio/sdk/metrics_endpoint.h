// NetIO public API: netio/sdk/metrics_endpoint.h (T065)
// 最小 HTTP/1.1 文本管理端点（GET /metrics、GET /health）：自有后台 EventLoop 线程；
// 每连接一次请求一响应后关闭（Connection: close）。
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"

namespace netio {

class MetricsEndpoint {
 public:
  // 返回响应正文；返回空串表示 404（/health 由端点内置返回 "OK\n"）。
  // 参数为去掉查询串后的请求路径（如 "/metrics"）。
  using BodyProvider = std::function<std::string(const std::string& path)>;

  MetricsEndpoint(std::string listen_addr, BodyProvider provider);
  ~MetricsEndpoint();

  MetricsEndpoint(const MetricsEndpoint&) = delete;
  MetricsEndpoint& operator=(const MetricsEndpoint&) = delete;

  Result<void> Start();
  void Stop();  // 幂等；停止并 join 后台线程
  std::string listen_addr() const;
  bool running() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace netio

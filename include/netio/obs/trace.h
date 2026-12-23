// NetIO public API: netio/obs/trace.h (T062/T063)
// 轻量追踪基础设施：TraceContext（trace_id/span_id）、采样器（可热更新速率）、
// 线程局部当前上下文 Scope。核心路径注入点（连接打开/消息/任务/关闭）尚未接入（见 tasks.md）。
#pragma once

#include <atomic>
#include <cstdint>

namespace netio {

struct TraceContext {
  std::uint64_t trace_id = 0;
  std::uint64_t span_id = 0;
  bool valid() const noexcept { return trace_id != 0; }
  bool operator==(const TraceContext& o) const noexcept {
    return trace_id == o.trace_id && span_id == o.span_id;
  }
  bool operator!=(const TraceContext& o) const noexcept { return !(*this == o); }
};

// 生成新的 TraceContext / 子 span（同 trace_id，新 span_id）。线程安全。
TraceContext NewTrace();
TraceContext NewChildSpan(const TraceContext& parent);

// 采样器：按速率采样（0.0 = 从不，1.0 = 总是；clamp 到 [0,1]）。
// 使用确定性等间隔计数采样（无随机设备开销，长期比例精确）；速率可热更新。
class TraceSampler {
 public:
  explicit TraceSampler(double sample_rate = 0.0);

  void SetRate(double rate) noexcept;
  double rate() const noexcept;
  bool ShouldSample() noexcept;

 private:
  static constexpr std::uint64_t kScale = 1u << 20;
  std::atomic<std::uint64_t> threshold_{0};
  std::atomic<std::uint64_t> counter_{0};
};

// 线程局部当前上下文（RAII 注入/恢复，支持嵌套）。
class TraceScope {
 public:
  explicit TraceScope(const TraceContext& ctx);
  ~TraceScope();
  TraceScope(const TraceScope&) = delete;
  TraceScope& operator=(const TraceScope&) = delete;

  static TraceContext Current() noexcept;

 private:
  TraceContext previous_;
};

}  // namespace netio

// NetIO public API: netio/obs/metrics.h (T028)
// 轻量指标基础设施：预注册句柄 + 热路径零分配原子更新；标签在注册时固定。
// 导出器（Prometheus / OpenTelemetry）见 T060/T064，通过 Registry 读取。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace netio {

using Labels = std::vector<std::pair<std::string, std::string>>;

class Counter {
 public:
  Counter(std::string name, Labels labels) : name_(std::move(name)), labels_(std::move(labels)) {}

  void Inc(std::uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
  std::uint64_t Value() const noexcept { return value_.load(std::memory_order_relaxed); }

  const std::string& name() const noexcept { return name_; }
  const Labels& labels() const noexcept { return labels_; }

 private:
  std::string name_;
  Labels labels_;
  alignas(64) std::atomic<std::uint64_t> value_{0};
};

class Gauge {
 public:
  Gauge(std::string name, Labels labels) : name_(std::move(name)), labels_(std::move(labels)) {}

  void Set(std::int64_t value) noexcept { value_.store(value, std::memory_order_relaxed); }
  void Add(std::int64_t delta) noexcept { value_.fetch_add(delta, std::memory_order_relaxed); }
  std::int64_t Value() const noexcept { return value_.load(std::memory_order_relaxed); }

  const std::string& name() const noexcept { return name_; }
  const Labels& labels() const noexcept { return labels_; }

 private:
  std::string name_;
  Labels labels_;
  alignas(64) std::atomic<std::int64_t> value_{0};
};

// 直方图：固定边界；counts_[i] 为落入 (bounds[i-1], bounds[i]] 的观测数，
// counts_[bounds.size()] 为 +Inf 溢出桶。观测为 O(1) 无分配。
class Histogram {
 public:
  // 默认延迟桶（单位：秒）
  static std::vector<double> DefaultLatencyBuckets();

  Histogram(std::string name, Labels labels, std::vector<double> bounds);

  void Observe(double value) noexcept;

  std::uint64_t Count() const noexcept;
  double Sum() const noexcept;
  std::size_t NumBounds() const noexcept { return bounds_.size(); }
  // i ∈ [0, NumBounds()]；最后一个为 +Inf 桶。
  std::uint64_t BucketCount(std::size_t i) const noexcept;
  const std::vector<double>& bounds() const noexcept { return bounds_; }

  const std::string& name() const noexcept { return name_; }
  const Labels& labels() const noexcept { return labels_; }

 private:
  std::size_t BucketIndex(double value) const noexcept;

  std::string name_;
  Labels labels_;
  std::vector<double> bounds_;
  // counts_[i] 非累计；长度为 bounds_.size() + 1（最后一个为 +Inf 桶）
  std::unique_ptr<std::atomic<std::uint64_t>[]> counts_;
  alignas(64) std::atomic<double> sum_{0.0};
};

class MetricsRegistry {
 public:
  MetricsRegistry() = default;
  ~MetricsRegistry() = default;
  MetricsRegistry(const MetricsRegistry&) = delete;
  MetricsRegistry& operator=(const MetricsRegistry&) = delete;

  // 进程级单例（核心模块使用）。
  static MetricsRegistry& Instance();

  // 幂等：相同 name+labels 返回同一指针；指针在 Registry 生命周期内有效。
  Counter* RegisterCounter(std::string_view name, const Labels& labels = {});
  Gauge* RegisterGauge(std::string_view name, const Labels& labels = {});
  Histogram* RegisterHistogram(
      std::string_view name, const Labels& labels = {},
      const std::vector<double>& bounds = Histogram::DefaultLatencyBuckets());

  std::size_t size() const;
  // 渲染为 Prometheus 文本格式（供测试与 T060/T064 导出器复用）。
  std::string ExportPrometheus() const;

 private:
  static std::string MakeKey(std::string_view name, const Labels& labels);

  mutable std::mutex mu_;
  std::deque<std::unique_ptr<Counter>> counters_;
  std::deque<std::unique_ptr<Gauge>> gauges_;
  std::deque<std::unique_ptr<Histogram>> histograms_;
  std::unordered_map<std::string, Counter*> counter_map_;
  std::unordered_map<std::string, Gauge*> gauge_map_;
  std::unordered_map<std::string, Histogram*> histogram_map_;
};

}  // namespace netio

#include "netio/obs/metrics.h"

#include <sstream>

namespace netio {

namespace {

std::string FormatLabels(const Labels& labels) {
  if (labels.empty()) {
    return {};
  }
  std::string out = "{";
  for (std::size_t i = 0; i < labels.size(); ++i) {
    if (i > 0) {
      out += ",";
    }
    out += labels[i].first;
    out += "=\"";
    out += labels[i].second;
    out += "\"";
  }
  out += "}";
  return out;
}

std::string FormatDouble(double value) {
  std::ostringstream oss;
  oss.precision(6);
  oss << value;
  return oss.str();
}

}  // namespace

// ---- Histogram ----

std::vector<double> Histogram::DefaultLatencyBuckets() {
  return {0.00001, 0.000025, 0.00005, 0.0001, 0.00025, 0.0005, 0.001, 0.0025, 0.005, 0.01, 0.05};
}

Histogram::Histogram(std::string name, Labels labels, std::vector<double> bounds)
    : name_(std::move(name)),
      labels_(std::move(labels)),
      bounds_(std::move(bounds)),
      counts_(std::make_unique<std::atomic<std::uint64_t>[]>(bounds_.size() + 1)) {
  for (std::size_t i = 0; i <= bounds_.size(); ++i) {
    counts_[i].store(0, std::memory_order_relaxed);
  }
}

std::size_t Histogram::BucketIndex(double value) const noexcept {
  for (std::size_t i = 0; i < bounds_.size(); ++i) {
    if (value <= bounds_[i]) {
      return i;
    }
  }
  return bounds_.size();
}

void Histogram::Observe(double value) noexcept {
  const std::size_t idx = BucketIndex(value);
  counts_[idx].fetch_add(1, std::memory_order_relaxed);

  double prev = sum_.load(std::memory_order_relaxed);
  while (!sum_.compare_exchange_weak(prev, prev + value, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
  }
}

std::uint64_t Histogram::Count() const noexcept {
  std::uint64_t total = 0;
  for (std::size_t i = 0; i <= bounds_.size(); ++i) {
    total += counts_[i].load(std::memory_order_relaxed);
  }
  return total;
}

double Histogram::Sum() const noexcept {
  return sum_.load(std::memory_order_relaxed);
}

std::uint64_t Histogram::BucketCount(std::size_t i) const noexcept {
  if (i > bounds_.size()) {
    return 0;
  }
  return counts_[i].load(std::memory_order_relaxed);
}

// ---- MetricsRegistry ----

MetricsRegistry& MetricsRegistry::Instance() {
  static MetricsRegistry instance;
  return instance;
}

std::string MetricsRegistry::MakeKey(std::string_view name, const Labels& labels) {
  std::string key(name);
  key += FormatLabels(labels);
  return key;
}

Counter* MetricsRegistry::RegisterCounter(std::string_view name, const Labels& labels) {
  const std::string key = MakeKey(name, labels);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = counter_map_.find(key);
  if (it != counter_map_.end()) {
    return it->second;
  }
  counters_.push_back(std::make_unique<Counter>(std::string(name), labels));
  Counter* const ptr = counters_.back().get();
  counter_map_.emplace(key, ptr);
  return ptr;
}

Gauge* MetricsRegistry::RegisterGauge(std::string_view name, const Labels& labels) {
  const std::string key = MakeKey(name, labels);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = gauge_map_.find(key);
  if (it != gauge_map_.end()) {
    return it->second;
  }
  gauges_.push_back(std::make_unique<Gauge>(std::string(name), labels));
  Gauge* const ptr = gauges_.back().get();
  gauge_map_.emplace(key, ptr);
  return ptr;
}

Histogram* MetricsRegistry::RegisterHistogram(std::string_view name, const Labels& labels,
                                              const std::vector<double>& bounds) {
  const std::string key = MakeKey(name, labels);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = histogram_map_.find(key);
  if (it != histogram_map_.end()) {
    return it->second;
  }
  histograms_.push_back(std::make_unique<Histogram>(std::string(name), labels, bounds));
  Histogram* const ptr = histograms_.back().get();
  histogram_map_.emplace(key, ptr);
  return ptr;
}

std::size_t MetricsRegistry::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return counters_.size() + gauges_.size() + histograms_.size();
}

std::string MetricsRegistry::ExportPrometheus() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::ostringstream out;

  for (const auto& c : counters_) {
    out << "# TYPE " << c->name() << " counter\n";
    out << c->name() << FormatLabels(c->labels()) << " " << c->Value() << "\n";
  }
  for (const auto& g : gauges_) {
    out << "# TYPE " << g->name() << " gauge\n";
    out << g->name() << FormatLabels(g->labels()) << " " << g->Value() << "\n";
  }
  for (const auto& h : histograms_) {
    out << "# TYPE " << h->name() << " histogram\n";
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < h->NumBounds(); ++i) {
      cumulative += h->BucketCount(i);
      Labels le_labels = h->labels();
      le_labels.emplace_back("le", FormatDouble(h->bounds()[i]));
      out << h->name() << "_bucket" << FormatLabels(le_labels) << " " << cumulative << "\n";
    }
    cumulative += h->BucketCount(h->NumBounds());
    Labels inf_labels = h->labels();
    inf_labels.emplace_back("le", "+Inf");
    out << h->name() << "_bucket" << FormatLabels(inf_labels) << " " << cumulative << "\n";
    out << h->name() << "_sum" << FormatLabels(h->labels()) << " " << FormatDouble(h->Sum())
        << "\n";
    out << h->name() << "_count" << FormatLabels(h->labels()) << " " << cumulative << "\n";
  }
  return out.str();
}

}  // namespace netio

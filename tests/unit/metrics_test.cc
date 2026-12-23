#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "netio/obs/metrics.h"

namespace netio {
namespace {

TEST(CounterTest, IncAndValue) {
  Counter c("test_counter", {});
  EXPECT_EQ(c.Value(), 0u);
  c.Inc();
  c.Inc(41);
  EXPECT_EQ(c.Value(), 42u);
  EXPECT_EQ(c.name(), "test_counter");
}

TEST(GaugeTest, SetAndAdd) {
  Gauge g("test_gauge", {});
  EXPECT_EQ(g.Value(), 0);
  g.Set(10);
  EXPECT_EQ(g.Value(), 10);
  g.Add(-3);
  EXPECT_EQ(g.Value(), 7);
  g.Set(-100);
  EXPECT_EQ(g.Value(), -100);
}

TEST(HistogramTest, ObserveBucketsAreCumulativeSemantics) {
  Histogram h("test_hist", {}, {1.0, 5.0, 10.0});
  EXPECT_EQ(h.Count(), 0u);
  EXPECT_EQ(h.NumBounds(), 3u);

  h.Observe(0.5);    // bucket 0 (<=1)
  h.Observe(5.0);    // 边界值 -> bucket 1 (<=5)
  h.Observe(7.0);    // bucket 2 (<=10)
  h.Observe(100.0);  // +Inf 桶 (index 3)

  EXPECT_EQ(h.Count(), 4u);
  EXPECT_EQ(h.BucketCount(0), 1u);
  EXPECT_EQ(h.BucketCount(1), 1u);
  EXPECT_EQ(h.BucketCount(2), 1u);
  EXPECT_EQ(h.BucketCount(3), 1u);
  EXPECT_EQ(h.BucketCount(4), 0u);  // 越界
  EXPECT_DOUBLE_EQ(h.Sum(), 112.5);
}

TEST(HistogramTest, DefaultLatencyBucketsAreAscending) {
  const auto buckets = Histogram::DefaultLatencyBuckets();
  ASSERT_FALSE(buckets.empty());
  for (std::size_t i = 1; i < buckets.size(); ++i) {
    EXPECT_LT(buckets[i - 1], buckets[i]);
  }
}

TEST(HistogramTest, ConcurrentObserve) {
  Histogram h("concurrent_hist", {}, {1.0, 10.0});
  constexpr int kThreads = 4;
  constexpr int kPerThread = 1000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < kPerThread; ++i) {
        h.Observe(0.5);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(h.Count(), static_cast<std::uint64_t>(kThreads * kPerThread));
  EXPECT_DOUBLE_EQ(h.Sum(), 0.5 * kThreads * kPerThread);
}

TEST(MetricsRegistryTest, RegisterIsIdempotentForKey) {
  MetricsRegistry reg;
  Counter* const a = reg.RegisterCounter("requests_total", {{"server", "s1"}});
  Counter* const b = reg.RegisterCounter("requests_total", {{"server", "s1"}});
  Counter* const c = reg.RegisterCounter("requests_total", {{"server", "s2"}});
  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);

  Gauge* const g1 = reg.RegisterGauge("conns", {{"server", "s1"}});
  Gauge* const g2 = reg.RegisterGauge("conns", {{"server", "s1"}});
  EXPECT_EQ(g1, g2);

  Histogram* const h1 = reg.RegisterHistogram("latency", {}, {0.1, 1.0});
  Histogram* const h2 = reg.RegisterHistogram("latency", {}, {0.1, 1.0});
  EXPECT_EQ(h1, h2);

  EXPECT_EQ(reg.size(), 4u);  // 2 counters + 1 gauge + 1 histogram
}

TEST(MetricsRegistryTest, SizeCountsAllKinds) {
  MetricsRegistry reg;
  EXPECT_EQ(reg.size(), 0u);
  (void)reg.RegisterCounter("c", {});
  (void)reg.RegisterGauge("g", {});
  (void)reg.RegisterHistogram("h", {}, {1.0});
  EXPECT_EQ(reg.size(), 3u);
}

TEST(MetricsRegistryTest, ExportPrometheusContainsAllMetricFamilies) {
  MetricsRegistry reg;
  Counter* const c = reg.RegisterCounter("netio_test_requests_total", {{"server", "s1"}});
  c->Inc(3);
  Gauge* const g = reg.RegisterGauge("netio_test_conns", {{"server", "s1"}});
  g->Set(7);
  Histogram* const h = reg.RegisterHistogram("netio_test_latency_seconds", {}, {0.1, 1.0});
  h->Observe(0.05);
  h->Observe(0.5);
  h->Observe(5.0);

  const std::string text = reg.ExportPrometheus();
  EXPECT_NE(text.find("# TYPE netio_test_requests_total counter"), std::string::npos);
  EXPECT_NE(text.find("netio_test_requests_total{server=\"s1\"} 3"), std::string::npos);
  EXPECT_NE(text.find("# TYPE netio_test_conns gauge"), std::string::npos);
  EXPECT_NE(text.find("netio_test_conns{server=\"s1\"} 7"), std::string::npos);
  EXPECT_NE(text.find("# TYPE netio_test_latency_seconds histogram"), std::string::npos);
  EXPECT_NE(text.find("netio_test_latency_seconds_bucket{le=\"0.1\"} 1"), std::string::npos);
  EXPECT_NE(text.find("netio_test_latency_seconds_bucket{le=\"1\"} 2"), std::string::npos);
  EXPECT_NE(text.find("netio_test_latency_seconds_bucket{le=\"+Inf\"} 3"), std::string::npos);
  EXPECT_NE(text.find("netio_test_latency_seconds_count 3"), std::string::npos);
  EXPECT_NE(text.find("netio_test_latency_seconds_sum"), std::string::npos);
}

TEST(MetricsRegistryTest, ConcurrentCounterIncrement) {
  Counter c("rc", {});
  constexpr int kThreads = 4;
  constexpr int kPerThread = 5000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < kPerThread; ++i) {
        c.Inc();
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(c.Value(), static_cast<std::uint64_t>(kThreads * kPerThread));
}

TEST(MetricsRegistryTest, InstanceIsSingleton) {
  EXPECT_EQ(&MetricsRegistry::Instance(), &MetricsRegistry::Instance());
  Counter* const c = MetricsRegistry::Instance().RegisterCounter("netio_singleton_probe", {});
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c, MetricsRegistry::Instance().RegisterCounter("netio_singleton_probe", {}));
}

}  // namespace
}  // namespace netio

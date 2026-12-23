#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <set>

#include "netio/obs/trace.h"

namespace netio {
namespace {

TEST(TraceTest, NewTraceProducesDistinctValidContexts) {
  std::set<std::uint64_t> trace_ids;
  for (int i = 0; i < 1000; ++i) {
    const TraceContext ctx = NewTrace();
    EXPECT_TRUE(ctx.valid());
    EXPECT_NE(ctx.span_id, 0u);
    trace_ids.insert(ctx.trace_id);
  }
  EXPECT_EQ(trace_ids.size(), 1000u);
}

TEST(TraceTest, ChildSpanKeepsTraceIdWithNewSpan) {
  const TraceContext root = NewTrace();
  const TraceContext child = NewChildSpan(root);
  EXPECT_EQ(child.trace_id, root.trace_id);
  EXPECT_NE(child.span_id, root.span_id);
  EXPECT_TRUE(child.valid());

  const TraceContext child_of_empty = NewChildSpan(TraceContext{});
  EXPECT_TRUE(child_of_empty.valid());
}

TEST(TraceTest, TraceScopeSetsRestoresAndNests) {
  EXPECT_FALSE(TraceScope::Current().valid());

  const TraceContext a = NewTrace();
  const TraceContext b = NewTrace();
  {
    TraceScope outer(a);
    EXPECT_EQ(TraceScope::Current(), a);
    {
      TraceScope inner(b);
      EXPECT_EQ(TraceScope::Current(), b);
    }
    EXPECT_EQ(TraceScope::Current(), a);
  }
  EXPECT_FALSE(TraceScope::Current().valid());
}

TEST(TraceTest, SamplerZeroNeverSamples) {
  TraceSampler sampler(0.0);
  for (int i = 0; i < 1000; ++i) {
    EXPECT_FALSE(sampler.ShouldSample());
  }
}

TEST(TraceTest, SamplerOneAlwaysSamples) {
  TraceSampler sampler(1.0);
  for (int i = 0; i < 1000; ++i) {
    EXPECT_TRUE(sampler.ShouldSample());
  }
}

TEST(TraceTest, SamplerQuarterRateIsDeterministic) {
  TraceSampler sampler(0.25);
  EXPECT_DOUBLE_EQ(sampler.rate(), 0.25);
  constexpr std::uint64_t kScale = 1u << 20;
  std::uint64_t sampled = 0;
  for (std::uint64_t i = 0; i < kScale; ++i) {
    if (sampler.ShouldSample()) {
      ++sampled;
    }
  }
  EXPECT_EQ(sampled, kScale / 4);
}

TEST(TraceTest, SamplerRateIsClampedAndHotUpdatable) {
  TraceSampler sampler(-5.0);
  EXPECT_DOUBLE_EQ(sampler.rate(), 0.0);
  sampler.SetRate(10.0);
  EXPECT_DOUBLE_EQ(sampler.rate(), 1.0);
  sampler.SetRate(std::numeric_limits<double>::quiet_NaN());
  EXPECT_DOUBLE_EQ(sampler.rate(), 0.0);
  sampler.SetRate(0.5);
  EXPECT_DOUBLE_EQ(sampler.rate(), 0.5);
}

}  // namespace
}  // namespace netio

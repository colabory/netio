#include "netio/memory/buffer_pool.h"

#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

namespace {

constexpr std::size_t kClassSizes[BufferPool::kClassCount] = {
    1024,
    4096,
    16384,
    65536,
};

constexpr const char* const kClassLabels[BufferPool::kClassCount] = {"1k", "4k", "16k", "64k"};

constexpr char kAllocSentinel = static_cast<char>(0xA5);
constexpr char kFreeSentinel = static_cast<char>(0xDD);

}  // namespace

struct BufferPool::Impl {
  Options opt;
  mutable std::mutex mu;
  std::vector<char*> free_lists[kClassCount];
  std::size_t tracked_bytes = 0;
  std::size_t acquired_blocks = 0;
  MetricsRegistry* metrics = nullptr;
  Gauge* cached_gauges[kClassCount] = {};

  // 调用方须持有 mu。
  void UpdateGaugesLocked() noexcept {
    if (metrics == nullptr) {
      return;
    }
    for (std::uint32_t c = 0; c < kClassCount; ++c) {
      if (cached_gauges[c] != nullptr) {
        cached_gauges[c]->Set(static_cast<std::int64_t>(free_lists[c].size() * kClassSizes[c]));
      }
    }
  }

  // 调用方须持有 mu。
  void ClearCachesLocked() noexcept {
    for (std::uint32_t c = 0; c < kClassCount; ++c) {
      for (char* p : free_lists[c]) {
        delete[] p;
      }
      free_lists[c].clear();
    }
    tracked_bytes = 0;
  }
};

BufferPool& BufferPool::Instance() {
  static BufferPool instance;
  return instance;
}

BufferPool::BufferPool() : BufferPool(Options{}) {}

BufferPool::BufferPool(const Options& opt) : impl_(std::make_unique<Impl>()) {
  impl_->opt = opt;
  // 预分配：受 max_total_bytes 约束。
  for (std::uint32_t c = 0; c < kClassCount; ++c) {
    for (std::size_t i = 0; i < opt.prealloc_blocks; ++i) {
      if (impl_->tracked_bytes + kClassSizes[c] > opt.max_total_bytes) {
        break;
      }
      char* p = new char[kClassSizes[c]];
      impl_->free_lists[c].push_back(p);
      impl_->tracked_bytes += kClassSizes[c];
    }
  }
}

BufferPool::~BufferPool() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->ClearCachesLocked();
}

Result<BufferPool::Block> BufferPool::Alloc(std::size_t min_capacity) {
  if (min_capacity == 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "BufferPool::Alloc(0)"};
  }

  // 选择尺寸等级；超出最大等级 → 直接 new[]（不池化）。
  std::uint32_t cls = kClassCount;
  for (std::uint32_t c = 0; c < kClassCount; ++c) {
    if (kClassSizes[c] >= min_capacity) {
      cls = c;
      break;
    }
  }
  if (cls == kClassCount) {
    char* p = new char[min_capacity];
    return Block{p, min_capacity, kExactClass};
  }

  const std::size_t size = kClassSizes[cls];
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->free_lists[cls].empty()) {
    char* p = impl_->free_lists[cls].back();
    impl_->free_lists[cls].pop_back();
    ++impl_->acquired_blocks;
    impl_->UpdateGaugesLocked();
    if (impl_->opt.debug_mode) {
      std::memset(p, kAllocSentinel, size);
    }
    return Block{p, size, cls};
  }
  // 受总上限约束：超限则退化为非池化块。
  if (impl_->tracked_bytes + size > impl_->opt.max_total_bytes) {
    char* p = new char[size];
    return Block{p, size, kExactClass};
  }
  char* p = new char[size];
  impl_->tracked_bytes += size;
  ++impl_->acquired_blocks;
  if (impl_->opt.debug_mode) {
    std::memset(p, kAllocSentinel, size);
  }
  return Block{p, size, cls};
}

void BufferPool::Free(const Block& block) noexcept {
  if (block.data == nullptr || block.class_id == kInlineClass) {
    return;
  }
  if (block.class_id == kExactClass) {
    delete[] block.data;
    return;
  }
  if (block.class_id >= kClassCount) {
    return;  // 非法 class_id：忽略
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->opt.debug_mode) {
    std::memset(block.data, kFreeSentinel, kClassSizes[block.class_id]);
  }
  impl_->free_lists[block.class_id].push_back(block.data);
  if (impl_->acquired_blocks > 0) {
    --impl_->acquired_blocks;
  }
  impl_->UpdateGaugesLocked();
}

Result<void> BufferPool::Configure(const Options& opt) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->acquired_blocks > 0) {
    return Error{ErrorCode::kInvalidState, 0, "BufferPool::Configure with live blocks"};
  }
  impl_->ClearCachesLocked();
  impl_->opt = opt;
  for (std::uint32_t c = 0; c < kClassCount; ++c) {
    for (std::size_t i = 0; i < opt.prealloc_blocks; ++i) {
      if (impl_->tracked_bytes + kClassSizes[c] > opt.max_total_bytes) {
        break;
      }
      char* p = new char[kClassSizes[c]];
      impl_->free_lists[c].push_back(p);
      impl_->tracked_bytes += kClassSizes[c];
    }
  }
  return Result<void>();
}

void BufferPool::SetMetrics(MetricsRegistry* metrics) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->metrics = metrics;
  for (std::uint32_t c = 0; c < kClassCount; ++c) {
    impl_->cached_gauges[c] =
        metrics != nullptr
            ? metrics->RegisterGauge(metrics::kMemoryBufferPoolBytes, {{"class", kClassLabels[c]}})
            : nullptr;
  }
  impl_->UpdateGaugesLocked();
}

std::size_t BufferPool::tracked_bytes() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->tracked_bytes;
}

std::size_t BufferPool::free_blocks() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mu);
  std::size_t total = 0;
  for (std::uint32_t c = 0; c < kClassCount; ++c) {
    total += impl_->free_lists[c].size();
  }
  return total;
}

std::size_t BufferPool::acquired_blocks() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->acquired_blocks;
}

const BufferPool::Options& BufferPool::options() const noexcept {
  return impl_->opt;
}

}  // namespace netio

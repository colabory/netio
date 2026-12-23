// T050 剩余：热路径分配计数断言（QAS-12）。
// 在测试进程内替换全局 operator new/delete 统计堆分配次数，在单线程测量窗口内断言
// 稳态热路径操作零分配：WriteQueue 块复用、Buffer 内联区、BufferPool 复用、指标原语、TraceSampler。
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "netio/memory/buffer.h"
#include "netio/memory/buffer_pool.h"
#include "netio/net/write_queue.h"
#include "netio/obs/metrics.h"
#include "netio/obs/trace.h"

namespace {

std::atomic<std::size_t> g_alloc_count{0};
bool g_counting = false;

class AllocCountScope {
 public:
  AllocCountScope() {
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_counting = true;
  }
  ~AllocCountScope() { g_counting = false; }
  AllocCountScope(const AllocCountScope&) = delete;
  AllocCountScope& operator=(const AllocCountScope&) = delete;
  std::size_t count() const { return g_alloc_count.load(std::memory_order_relaxed); }
};

}  // namespace

// 覆盖完整的全局分配族（普通/new[]/nothrow/aligned 及对应 delete）：GoogleTest 1.14 等
// 依赖会以 nothrow 形式分配，若仅覆盖普通 operator new 会与替换后的 delete 混用分配器
// （ASAN 报 alloc-dealloc-mismatch）。
static void* AllocateRaw(std::size_t n, std::align_val_t alignment) {
  if (g_counting) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
  }
  const std::size_t al = static_cast<std::size_t>(alignment);
  if (al <= alignof(std::max_align_t)) {
    void* p = std::malloc(n == 0 ? 1 : n);
    if (p == nullptr) {
      throw std::bad_alloc();
    }
    return p;
  }
  const std::size_t a = al < sizeof(void*) ? sizeof(void*) : al;
  const std::size_t bytes = ((n == 0 ? 1 : n) + a - 1) / a * a;
  void* p = nullptr;
  if (::posix_memalign(&p, a, bytes) != 0 || p == nullptr) {
    throw std::bad_alloc();
  }
  return p;
}

void* operator new(std::size_t n) {
  return AllocateRaw(n, std::align_val_t{alignof(std::max_align_t)});
}

void* operator new[](std::size_t n) {
  return ::operator new(n);
}

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  try {
    return ::operator new(n);
  } catch (...) {
    return nullptr;
  }
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  return ::operator new(n, std::nothrow);
}

void* operator new(std::size_t n, std::align_val_t al) {
  return AllocateRaw(n, al);
}

void* operator new[](std::size_t n, std::align_val_t al) {
  return AllocateRaw(n, al);
}

void* operator new(std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept {
  try {
    return AllocateRaw(n, al);
  } catch (...) {
    return nullptr;
  }
}

void* operator new[](std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept {
  try {
    return AllocateRaw(n, al);
  } catch (...) {
    return nullptr;
  }
}

void operator delete(void* p) noexcept {
  std::free(p);
}
void operator delete[](void* p) noexcept {
  std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
  std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
  std::free(p);
}
void operator delete(void* p, std::align_val_t) noexcept {
  std::free(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
  std::free(p);
}
void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
  std::free(p);
}
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
  std::free(p);
}

namespace netio {
namespace {

TEST(HotPathAllocTest, WriteQueueSteadyStateReusesChunks) {
  WriteQueue q;
  const std::string frame(4096, 'x');
  // 预热：让回收缓存与 vector 容量进入稳态。
  for (int i = 0; i < 8; ++i) {
    ASSERT_EQ(q.Push(frame.data(), frame.size()), WriteQueue::PushResult::kAccepted);
    q.Consume(frame.size());
  }
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 1000; ++i) {
      (void)q.Push(frame.data(), frame.size());
      q.Consume(frame.size());
    }
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
  EXPECT_TRUE(q.empty());
}

TEST(HotPathAllocTest, WriteQueueMultiChunkCycleReusesAll) {
  WriteQueue q;
  const std::string a(100, 'a');
  const std::string b(300, 'b');
  const std::string c(1200, 'c');
  for (int i = 0; i < 4; ++i) {  // 预热 chunks_ vector 容量（3 块）
    (void)q.Push(a.data(), a.size());
    (void)q.Push(b.data(), b.size());
    (void)q.Push(c.data(), c.size());
    q.Consume(a.size() + b.size() + c.size());
  }
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 200; ++i) {
      (void)q.Push(a.data(), a.size());
      (void)q.Push(b.data(), b.size());
      (void)q.Push(c.data(), c.size());
      BufferView iov[4];
      const std::size_t n = q.PeekIov(iov, 4);
      ASSERT_EQ(n, 3u);
      q.Consume(a.size() + b.size() + c.size());
    }
    allocs = scope.count();
  }
  // 块存储复用；仅 PeekIov 无分配。允许 0。
  EXPECT_EQ(allocs, 0u);
  EXPECT_TRUE(q.empty());
}

TEST(HotPathAllocTest, BufferInlinePathZeroAlloc) {
  char source[128];
  std::memset(source, 'z', sizeof(source));
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 500; ++i) {
      Buffer b;  // 栈上内联区（256B）
      const auto r = b.Reserve(128);
      ASSERT_TRUE(r.ok());
      std::memcpy(b.WriteBegin(), source, sizeof(source));
      b.Commit(sizeof(source));
      const auto view = b.ReadableView();
      ASSERT_EQ(view.size(), sizeof(source));
      b.Consume(view.size());
    }
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
}

TEST(HotPathAllocTest, BufferPoolBlockReuseZeroAlloc) {
  // 预热：从池取一个 1KiB 等级块并归还，使其进入空闲缓存。
  {
    Buffer warm;
    ASSERT_TRUE(warm.Reserve(1024).ok());
  }
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 200; ++i) {
      Buffer b;
      ASSERT_TRUE(b.Reserve(1024).ok());
      std::memset(b.WriteBegin(), 'p', 1024);
      b.Commit(1024);
      ASSERT_EQ(b.ReadableView().size(), 1024u);
    }
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
}

TEST(HotPathAllocTest, MetricsHotPrimitivesZeroAlloc) {
  MetricsRegistry registry;
  Counter* counter = registry.RegisterCounter("hot_counter");
  Gauge* gauge = registry.RegisterGauge("hot_gauge");
  Histogram* histogram = registry.RegisterHistogram("hot_histogram", {}, {1, 10, 100});
  ASSERT_NE(counter, nullptr);
  ASSERT_NE(gauge, nullptr);
  ASSERT_NE(histogram, nullptr);
  counter->Inc();
  gauge->Set(1);
  histogram->Observe(5);
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 1000; ++i) {
      counter->Inc();
      gauge->Set(static_cast<std::int64_t>(i));
      histogram->Observe(5.0);
    }
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
  EXPECT_EQ(counter->Value(), 1001u);
}

TEST(HotPathAllocTest, TraceSamplerShouldSampleZeroAlloc) {
  TraceSampler sampler;
  for (int i = 0; i < 16; ++i) {
    (void)sampler.ShouldSample();
  }
  std::size_t allocs = 0;
  {
    AllocCountScope scope;
    for (int i = 0; i < 1000; ++i) {
      (void)sampler.ShouldSample();
    }
    allocs = scope.count();
  }
  EXPECT_EQ(allocs, 0u);
}

}  // namespace
}  // namespace netio

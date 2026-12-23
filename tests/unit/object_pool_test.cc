#include <gtest/gtest.h>

#include "netio/memory/object_pool.h"

namespace netio {
namespace {

struct Tracked {
  static int constructions;
  static int destructions;
  int value = 0;
  Tracked() { ++constructions; }
  ~Tracked() { ++destructions; }
};
int Tracked::constructions = 0;
int Tracked::destructions = 0;

class ObjectPoolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    Tracked::constructions = 0;
    Tracked::destructions = 0;
  }
};

TEST_F(ObjectPoolTest, AcquireConstructsAndReleaseDestructs) {
  ObjectPool<Tracked> pool;
  Tracked* const a = pool.Acquire();
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(Tracked::constructions, 1);
  a->value = 42;
  pool.Release(a);
  EXPECT_EQ(Tracked::destructions, 1);
}

TEST_F(ObjectPoolTest, PreallocAvoidsHeapAllocations) {
  ObjectPool<Tracked> pool(4);
  EXPECT_EQ(pool.heap_allocations(), 4u);
  EXPECT_EQ(pool.cached(), 4u);

  Tracked* const a = pool.Acquire();
  EXPECT_EQ(pool.heap_allocations(), 4u);
  EXPECT_EQ(pool.cached(), 3u);

  pool.Release(a);
  EXPECT_EQ(pool.cached(), 4u);
}

TEST_F(ObjectPoolTest, ReusesReleasedObjects) {
  ObjectPool<Tracked> pool;
  Tracked* const a = pool.Acquire();
  pool.Release(a);
  Tracked* const b = pool.Acquire();
  EXPECT_EQ(a, b);
  EXPECT_EQ(pool.heap_allocations(), 1u);
  pool.Release(b);
}

TEST_F(ObjectPoolTest, ReleaseNullIsNoop) {
  ObjectPool<Tracked> pool;
  pool.Release(nullptr);
  EXPECT_EQ(pool.cached(), 0u);
  EXPECT_EQ(Tracked::constructions, 0);
}

TEST_F(ObjectPoolTest, BalancedConstructionDestruction) {
  {
    ObjectPool<Tracked> pool;
    Tracked* const a = pool.Acquire();
    Tracked* const b = pool.Acquire();
    pool.Release(a);
    pool.Release(b);
    EXPECT_EQ(pool.cached(), 2u);
  }
  EXPECT_EQ(Tracked::constructions, 2);
  EXPECT_EQ(Tracked::destructions, 2);
}

}  // namespace
}  // namespace netio

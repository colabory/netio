// NetIO public API: netio/memory/object_pool.h (T012)
// 内部对象 freelist：降低频繁构造/销毁的分配抖动。非线程安全（按 loop 线程使用）。
#pragma once

#include <cstddef>
#include <new>
#include <type_traits>
#include <vector>

namespace netio {

template <typename T>
class ObjectPool {
  static_assert(std::is_default_constructible_v<T>,
                "ObjectPool<T>: T must be default constructible");
  static_assert(alignof(T) <= alignof(std::max_align_t),
                "ObjectPool<T>: over-aligned T is not supported");

 public:
  explicit ObjectPool(std::size_t prealloc = 0) {
    free_.reserve(prealloc);
    for (std::size_t i = 0; i < prealloc; ++i) {
      free_.push_back(AllocateRaw());
    }
  }

  ~ObjectPool() {
    for (void* p : free_) {
      ::operator delete(p);
    }
  }

  ObjectPool(const ObjectPool&) = delete;
  ObjectPool& operator=(const ObjectPool&) = delete;

  // 从 freelist 取一个对象（placement new）；为空则新分配。
  T* Acquire() {
    void* mem = nullptr;
    if (!free_.empty()) {
      mem = free_.back();
      free_.pop_back();
    } else {
      mem = AllocateRaw();
    }
    return ::new (mem) T();
  }

  // 析构对象并放回 freelist。
  void Release(T* obj) {
    if (obj == nullptr) {
      return;
    }
    obj->~T();
    free_.push_back(obj);
  }

  std::size_t cached() const noexcept { return free_.size(); }
  std::size_t heap_allocations() const noexcept { return heap_allocations_; }

 private:
  void* AllocateRaw() {
    ++heap_allocations_;
    return ::operator new(sizeof(T));
  }

  std::vector<void*> free_;
  std::size_t heap_allocations_ = 0;
};

}  // namespace netio

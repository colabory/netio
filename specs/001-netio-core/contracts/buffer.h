// NetIO public contract: buffer.h
// 实现时落地到 include/netio/memory/
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

#include "error.h"

namespace netio {

// ---- BufferView：非拥有只读切片 ----
class BufferView {
 public:
  constexpr BufferView() noexcept = default;
  constexpr BufferView(const char* data, std::size_t size) noexcept
      : data_(data), size_(size) {}

  const char* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  const char* begin() const noexcept { return data_; }
  const char* end() const noexcept { return data_ + size_; }

  // 消费前 n 字节；n > size 时截断到 size。
  BufferView Consume(std::size_t n) const noexcept {
    n = n < size_ ? n : size_;
    return BufferView(data_ + n, size_ - n);
  }

  // 查找子串（实现使用 memchr/memmem 或简单循环；不得分配）。
  std::size_t Find(std::string_view needle) const noexcept;

 private:
  const char* data_ = nullptr;
  std::size_t size_ = 0;
};

// ---- Buffer：拥有/借用一段可读写的连续内存 ----
// 内联区：<= 256B 使用对象内嵌数组，不触发池或堆分配。
class Buffer {
 public:
  static constexpr std::size_t kInlineSize = 256;

  Buffer() noexcept;            // 使用内联区
  ~Buffer();                    // 归还池块（若拥有）
  Buffer(Buffer&&) noexcept;
  Buffer& operator=(Buffer&&) noexcept;
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  // 预留空间（可能触发从内联区迁移到池块或扩容）。
  Result<void> Reserve(std::size_t capacity);

  char* WriteBegin() noexcept;
  std::size_t WritableBytes() const noexcept;
  std::size_t ReadableBytes() const noexcept;

  void Commit(std::size_t n);          // 提交写入
  void Consume(std::size_t n);         // 消费已读
  void Clear() noexcept;

  BufferView ReadableView() const noexcept;
  std::string_view AsStringView() const noexcept;
  const char* Peek() const noexcept;

 private:
  char* data_ = nullptr;
  std::size_t read_pos_ = 0;
  std::size_t write_pos_ = 0;
  std::size_t capacity_ = 0;
  std::uint32_t class_id_ = kInlineClass;
  static constexpr std::uint32_t kInlineClass = 0xFFFFFFFFu;
};

// ---- BufferPool ----
// 线程安全；分尺寸等级 [1KiB, 4KiB, 16KiB, 64KiB]；每线程缓存 + 全局池。
class BufferPool {
 public:
  struct Options {
    std::size_t prealloc_blocks = 0;       // 预分配（每等级）
    std::size_t tcache_capacity_per_class = 64;
    std::size_t max_total_bytes = 256ull * 1024 * 1024;  // 全局池上限
    bool debug_mode = false;               // 哨兵/越界/禁用池统计
  };

  static BufferPool& Instance();           // 进程级单例（也可显式构造注入测试）

  explicit BufferPool(const Options& opt = {});
  ~BufferPool();

  // 返回的块以 class_id 标识，必须通过 Free 归还。
  struct Block {
    char* data = nullptr;
    std::size_t capacity = 0;
    std::uint32_t class_id = 0;
  };

  Result<Block> Alloc(std::size_t min_capacity);
  void Free(const Block& block) noexcept;

  // 选项变更仅允许在无活跃块时（初始化期）。
  Result<void> Configure(const Options& opt);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---- ObjectPool<T>：内部对象 freelist（线程安全可选） ----
// 用于 Connection 节点、定时器节点、任务对象，降低频繁分配。
}  // namespace netio

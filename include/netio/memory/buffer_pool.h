// NetIO public API: netio/memory/buffer_pool.h (T011)
// 分尺寸等级缓冲池：线程安全；空闲块缓存 + 全局上限；调试模式哨兵。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "netio/base/error.h"

namespace netio {

class MetricsRegistry;

class BufferPool {
 public:
  // 尺寸等级：[1KiB, 4KiB, 16KiB, 64KiB]
  static constexpr std::uint32_t kClassCount = 4;
  // 不来自池（Buffer 内联区 / 无效句柄）
  static constexpr std::uint32_t kInlineClass = 0xFFFFFFFFu;
  // 超出最大等级或超出池上限时直接 new[] 的块，Free 时 delete[]
  static constexpr std::uint32_t kExactClass = 0xFFFFFFFEu;

  struct Options {
    std::size_t prealloc_blocks = 0;             // 每等级预分配块数
    std::size_t tcache_capacity_per_class = 64;  // 预留：线程本地缓存容量（v1 未启用）
    std::size_t max_total_bytes = 256ull * 1024 * 1024;  // 池持有内存上限
    bool debug_mode = false;                             // 分配/归还时填充哨兵字节
  };

  struct Block {
    char* data = nullptr;
    std::size_t capacity = 0;
    std::uint32_t class_id = kInlineClass;
  };

  // 进程级单例（Buffer 使用）。
  static BufferPool& Instance();

  BufferPool();
  explicit BufferPool(const Options& opt);
  ~BufferPool();

  BufferPool(const BufferPool&) = delete;
  BufferPool& operator=(const BufferPool&) = delete;

  // 分配容量 >= min_capacity 的块。min_capacity == 0 返回 kInvalidArgument。
  Result<Block> Alloc(std::size_t min_capacity);

  // 归还块。block.data == nullptr 或 kInlineClass 时为空操作。
  void Free(const Block& block) noexcept;

  // 仅允许在无活跃借用块时调用（初始化期）；否则返回 kInvalidState。
  Result<void> Configure(const Options& opt);

  // 可选指标接线（T060）：netio_memory_buffer_pool_bytes{class}（各尺寸等级缓存字节数）。
  void SetMetrics(MetricsRegistry* metrics);

  // 观测（测试 / 指标）
  std::size_t tracked_bytes() const noexcept;    // 池持有的 pooled 块总字节（含缓存）
  std::size_t free_blocks() const noexcept;      // 缓存中的空闲块数量
  std::size_t acquired_blocks() const noexcept;  // 当前已借出未归还的块数量
  const Options& options() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace netio

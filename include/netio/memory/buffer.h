// NetIO public API: netio/memory/buffer.h (T010)
// 可读写缓冲：<= 256B 使用内联区（零分配）；更大容量按需从 BufferPool 取块。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "netio/base/error.h"
#include "netio/memory/buffer_pool.h"
#include "netio/memory/buffer_view.h"

namespace netio {

class Buffer {
 public:
  static constexpr std::size_t kInlineSize = 256;

  Buffer() noexcept;
  ~Buffer();
  Buffer(Buffer&& other) noexcept;
  Buffer& operator=(Buffer&& other) noexcept;
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  // 确保可写容量 >= target_capacity（先压缩已读前缀，再按需扩容）。
  // 扩容时从 BufferPool 取块；失败返回错误且保持原内容不变。
  Result<void> Reserve(std::size_t target_capacity);

  char* WriteBegin() noexcept;  // 写入位置（WriteBegin + WritableBytes() 为末尾）
  std::size_t WritableBytes() const noexcept;
  std::size_t ReadableBytes() const noexcept;

  // 提交写入 n 字节；n 超过 WritableBytes() 时截断。
  void Commit(std::size_t n);

  // 消费已读 n 字节；n 超过 ReadableBytes() 时截断。
  void Consume(std::size_t n);

  void Clear() noexcept;  // 清空已读与未读数据，保留容量

  BufferView ReadableView() const noexcept;
  std::string_view AsStringView() const noexcept;
  const char* Peek() const noexcept;

  std::size_t capacity() const noexcept;

 private:
  void ReleaseStorage() noexcept;
  void ResetToInline() noexcept;

  char inline_buf_[kInlineSize];  // 内联存储（必须为成员首位；data_ 可能指向它）
  char* data_ = inline_buf_;
  std::size_t read_pos_ = 0;
  std::size_t write_pos_ = 0;
  std::size_t capacity_ = kInlineSize;
  std::uint32_t class_id_ = BufferPool::kInlineClass;
};

}  // namespace netio

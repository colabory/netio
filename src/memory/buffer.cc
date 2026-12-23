#include "netio/memory/buffer.h"

#include <cstring>

namespace netio {

Buffer::Buffer() noexcept = default;

Buffer::~Buffer() {
  ReleaseStorage();
}

void Buffer::ReleaseStorage() noexcept {
  if (class_id_ != BufferPool::kInlineClass) {
    BufferPool::Instance().Free(BufferPool::Block{data_, capacity_, class_id_});
  }
  ResetToInline();
}

void Buffer::ResetToInline() noexcept {
  data_ = inline_buf_;
  read_pos_ = 0;
  write_pos_ = 0;
  capacity_ = kInlineSize;
  class_id_ = BufferPool::kInlineClass;
}

Buffer::Buffer(Buffer&& other) noexcept {
  if (other.class_id_ == BufferPool::kInlineClass) {
    const std::size_t readable = other.ReadableBytes();
    if (readable > 0) {
      std::memcpy(inline_buf_, other.data_ + other.read_pos_, readable);
    }
    data_ = inline_buf_;
    capacity_ = kInlineSize;
    class_id_ = BufferPool::kInlineClass;
    read_pos_ = 0;
    write_pos_ = readable;
    other.Clear();
  } else {
    data_ = other.data_;
    capacity_ = other.capacity_;
    class_id_ = other.class_id_;
    read_pos_ = other.read_pos_;
    write_pos_ = other.write_pos_;
    other.ResetToInline();
  }
}

Buffer& Buffer::operator=(Buffer&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  ReleaseStorage();
  if (other.class_id_ == BufferPool::kInlineClass) {
    const std::size_t readable = other.ReadableBytes();
    if (readable > 0) {
      std::memcpy(inline_buf_, other.data_ + other.read_pos_, readable);
    }
    read_pos_ = 0;
    write_pos_ = readable;
    other.Clear();
  } else {
    data_ = other.data_;
    capacity_ = other.capacity_;
    class_id_ = other.class_id_;
    read_pos_ = other.read_pos_;
    write_pos_ = other.write_pos_;
    other.ResetToInline();
  }
  return *this;
}

Result<void> Buffer::Reserve(std::size_t target_capacity) {
  // 1) 压缩：把未读数据移到头部，回收已读前缀空间。
  const std::size_t readable = ReadableBytes();
  if (read_pos_ > 0) {
    if (readable > 0) {
      std::memmove(data_, data_ + read_pos_, readable);
    }
    read_pos_ = 0;
    write_pos_ = readable;
  }
  if (target_capacity <= capacity_) {
    return Result<void>();
  }

  // 2) 扩容：向池申请新块。
  const std::size_t want = target_capacity < readable ? readable : target_capacity;
  auto alloc = BufferPool::Instance().Alloc(want);
  if (!alloc.ok()) {
    return alloc.error();
  }
  BufferPool::Block block = alloc.value();
  if (readable > 0) {
    std::memcpy(block.data, data_, readable);
  }
  if (class_id_ != BufferPool::kInlineClass) {
    BufferPool::Instance().Free(BufferPool::Block{data_, capacity_, class_id_});
  }
  data_ = block.data;
  capacity_ = block.capacity;
  class_id_ = block.class_id;
  read_pos_ = 0;
  write_pos_ = readable;
  return Result<void>();
}

char* Buffer::WriteBegin() noexcept {
  return data_ + write_pos_;
}

std::size_t Buffer::WritableBytes() const noexcept {
  return capacity_ - write_pos_;
}

std::size_t Buffer::ReadableBytes() const noexcept {
  return write_pos_ - read_pos_;
}

void Buffer::Commit(std::size_t n) {
  const std::size_t writable = WritableBytes();
  write_pos_ += n < writable ? n : writable;
}

void Buffer::Consume(std::size_t n) {
  const std::size_t readable = ReadableBytes();
  read_pos_ += n < readable ? n : readable;
  if (read_pos_ == write_pos_) {
    read_pos_ = 0;
    write_pos_ = 0;
  }
}

void Buffer::Clear() noexcept {
  read_pos_ = 0;
  write_pos_ = 0;
}

BufferView Buffer::ReadableView() const noexcept {
  return BufferView(data_ + read_pos_, ReadableBytes());
}

std::string_view Buffer::AsStringView() const noexcept {
  return std::string_view(data_ + read_pos_, ReadableBytes());
}

const char* Buffer::Peek() const noexcept {
  return data_ + read_pos_;
}

std::size_t Buffer::capacity() const noexcept {
  return capacity_;
}

}  // namespace netio

// NetIO public API: netio/memory/buffer_view.h (T009)
// 非拥有只读切片，零分配。契约见 specs/001-netio-core/contracts/buffer.h。
#pragma once

#include <cstddef>
#include <string_view>

namespace netio {

class BufferView {
 public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  constexpr BufferView() noexcept = default;

  constexpr BufferView(const char* data, std::size_t size) noexcept : data_(data), size_(size) {}

  constexpr BufferView(const char* begin, const char* end) noexcept
      : data_(begin), size_(static_cast<std::size_t>(end - begin)) {}

  // NOLINTNEXTLINE(google-explicit-constructor): 允许从 string_view 隐式构造
  constexpr BufferView(std::string_view s) noexcept : data_(s.data()), size_(s.size()) {}

  constexpr const char* data() const noexcept { return data_; }
  constexpr std::size_t size() const noexcept { return size_; }
  constexpr bool empty() const noexcept { return size_ == 0; }

  constexpr const char* begin() const noexcept { return data_; }
  constexpr const char* end() const noexcept { return data_ + size_; }

  // NOLINTNEXTLINE(google-explicit-constructor)
  constexpr operator std::string_view() const noexcept { return std::string_view(data_, size_); }

  // 消费前 n 字节；n > size 时截断到 size。
  constexpr BufferView Consume(std::size_t n) const noexcept {
    n = n < size_ ? n : size_;
    return BufferView(data_ + n, size_ - n);
  }

  // 从 offset 起取 len 字节；越界自动截断到有效范围。
  constexpr BufferView Subview(std::size_t offset, std::size_t len) const noexcept {
    if (offset >= size_) {
      return BufferView();
    }
    const std::size_t avail = size_ - offset;
    return BufferView(data_ + offset, len < avail ? len : avail);
  }

  constexpr bool StartsWith(std::string_view prefix) const noexcept {
    if (prefix.size() > size_) {
      return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
      if (data_[i] != prefix[i]) {
        return false;
      }
    }
    return true;
  }

  // 查找子串；找不到返回 npos。needle 为空返回 0。不分配内存。
  std::size_t Find(std::string_view needle) const noexcept;

 private:
  const char* data_ = nullptr;
  std::size_t size_ = 0;
};

}  // namespace netio

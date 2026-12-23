#include "netio/memory/buffer_view.h"

#include <cstring>

namespace netio {

std::size_t BufferView::Find(std::string_view needle) const noexcept {
  if (needle.empty()) {
    return 0;
  }
  if (data_ == nullptr || needle.size() > size_) {
    return npos;
  }
  const char* const last_start = data_ + (size_ - needle.size());
  const char* cur = data_;
  while (cur <= last_start) {
    const std::size_t remain = static_cast<std::size_t>(last_start - cur) + 1;
    const void* hit = std::memchr(cur, static_cast<unsigned char>(needle[0]), remain);
    if (hit == nullptr) {
      return npos;
    }
    const char* cand = static_cast<const char*>(hit);
    if (std::memcmp(cand, needle.data(), needle.size()) == 0) {
      return static_cast<std::size_t>(cand - data_);
    }
    cur = cand + 1;
  }
  return npos;
}

}  // namespace netio

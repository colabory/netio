#include "netio/net/write_queue.h"

#include <utility>

namespace netio {

WriteQueue::WriteQueue() : WriteQueue(Options{}) {}

WriteQueue::WriteQueue(const Options& opt) : opt_(opt) {}

void WriteQueue::RecycleChunk(std::string&& chunk) noexcept {
  const std::size_t cap = chunk.capacity();
  if (cap == 0 || cap > kMaxRecycleChunkCapacity || recycle_.size() >= kMaxRecycleChunks ||
      recycle_bytes_ + cap > kMaxRecycleBytes) {
    return;  // 超出上限：直接释放，避免为慢客户端保留过多内存
  }
  chunk.clear();
  recycle_bytes_ += cap;
  recycle_.push_back(std::move(chunk));
}

std::string WriteQueue::TakeChunk() {
  if (recycle_.empty()) {
    return std::string();
  }
  std::string chunk = std::move(recycle_.back());
  recycle_.pop_back();
  recycle_bytes_ -= chunk.capacity();
  return chunk;
}

void WriteQueue::PopFrontChunk() noexcept {
  RecycleChunk(std::move(chunks_[head_]));
  ++head_;
  front_offset_ = 0;
  if (head_ >= chunks_.size()) {
    // 全部消费完：清空序列但保留 vector 容量（不释放、不重新分配）。
    chunks_.clear();
    head_ = 0;
  } else if (head_ >= kCompactThreshold && head_ * 2 >= chunks_.size()) {
    // 前缀过长：前移活跃块（string 移动不分配），避免 vector 无界增长。
    chunks_.erase(chunks_.begin(), chunks_.begin() + static_cast<std::ptrdiff_t>(head_));
    head_ = 0;
  }
}

void WriteQueue::ResetChunks() noexcept {
  for (std::size_t i = head_; i < chunks_.size(); ++i) {
    RecycleChunk(std::move(chunks_[i]));
  }
  chunks_.clear();
  head_ = 0;
  front_offset_ = 0;
  bytes_ = 0;
}

WriteQueue::PushResult WriteQueue::Push(const char* data, std::size_t len) {
  if (len == 0) {
    return bytes_ == 0 ? PushResult::kAccepted : PushResult::kBuffered;
  }
  if (opt_.policy == BackpressurePolicy::kReject && bytes_ + len > opt_.high_watermark) {
    return PushResult::kRejected;
  }
  if (opt_.policy == BackpressurePolicy::kDropOldest) {
    DropOldestUntil(len);
  }
  const bool was_empty = empty();
  std::string chunk = TakeChunk();
  chunk.assign(data, len);  // 复用块容量足够时不分配
  chunks_.push_back(std::move(chunk));
  bytes_ += len;
  return was_empty ? PushResult::kAccepted : PushResult::kBuffered;
}

void WriteQueue::DropOldestUntil(std::size_t incoming) {
  while (!empty() && bytes_ + incoming > opt_.high_watermark) {
    const std::size_t avail = chunks_[head_].size() - front_offset_;
    bytes_ -= avail;
    PopFrontChunk();
  }
  if (bytes_ == 0) {
    front_offset_ = 0;
  }
}

std::size_t WriteQueue::PeekIov(BufferView* out, std::size_t max_iov) const {
  if (out == nullptr || max_iov == 0) {
    return 0;
  }
  std::size_t n = 0;
  std::size_t off = front_offset_;
  for (std::size_t i = head_; i < chunks_.size(); ++i) {
    if (n >= max_iov) {
      break;
    }
    const std::string& chunk = chunks_[i];
    if (off >= chunk.size()) {
      off = 0;
      continue;
    }
    out[n++] = BufferView(chunk.data() + off, chunk.size() - off);
    off = 0;
  }
  return n;
}

void WriteQueue::Consume(std::size_t n) {
  if (n > bytes_) {
    n = bytes_;
  }
  bytes_ -= n;
  while (n > 0 && !empty()) {
    const std::size_t avail = chunks_[head_].size() - front_offset_;
    if (n >= avail) {
      n -= avail;
      PopFrontChunk();
    } else {
      front_offset_ += n;
      n = 0;
    }
  }
  if (bytes_ == 0) {
    ResetChunks();
  }
}

void WriteQueue::Clear() noexcept {
  chunks_.clear();
  head_ = 0;
  front_offset_ = 0;
  bytes_ = 0;
  recycle_.clear();
  recycle_bytes_ = 0;
}

}  // namespace netio

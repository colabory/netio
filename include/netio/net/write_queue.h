// NetIO public API: netio/net/write_queue.h (T035)
// 有界写队列：分块存储、高/低水位、背压策略（Reject / DropOldest / Throttle / CloseSlow）。
// 非线程安全：仅在所属 EventLoop 线程访问。
// 块复用（T094 配套）：已消费块进入有界回收缓存，稳态 push→consume 循环零堆分配。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "netio/memory/buffer_view.h"

namespace netio {

enum class BackpressurePolicy : std::uint8_t {
  kReject,      // 超过高水位：拒绝入队（send 返回 Rejected(QueueFull)）
  kDropOldest,  // 超过高水位：丢弃最旧数据直到新数据可容纳
  kThrottle,    // 超过高水位：接受入队，由 Connection 暂停读（降低输入速率）
  kCloseSlow,   // 超过高水位：接受入队，由 Connection 启动排空计时，超时断开
};

class WriteQueue {
 public:
  struct Options {
    std::size_t high_watermark = 1u << 20;   // 1MiB
    std::size_t low_watermark = 256u << 10;  // 256KiB
    BackpressurePolicy policy = BackpressurePolicy::kReject;
  };

  enum class PushResult : std::uint8_t {
    kAccepted,  // 入队且此前队列为空（可能已直接写出）
    kBuffered,  // 入队，队列中仍有未写数据
    kRejected,  // 超水位且策略为 Reject：未入队
  };

  WriteQueue();
  explicit WriteQueue(const Options& opt);

  // 追加一段数据（内部拷贝）。
  // Reject 策略下：bytes + len > high_watermark 时返回 kRejected 且不入队；
  // DropOldest 策略下：先丢弃最旧数据腾出空间，再入队。
  PushResult Push(const char* data, std::size_t len);

  // 取至多 max_iov 段可写视图（用于 writev/聚合写）；不拷贝。
  // 返回实际填充的片段数；每段非空。
  std::size_t PeekIov(BufferView* out, std::size_t max_iov) const;

  // 消费（已写出）前 n 字节；n 超过队列长度时截断。
  void Consume(std::size_t n);

  void Clear() noexcept;

  std::size_t bytes() const noexcept { return bytes_; }
  std::size_t depth() const noexcept { return chunks_.size() - head_; }  // 块数量
  bool empty() const noexcept { return bytes_ == 0; }
  const Options& options() const noexcept { return opt_; }

 private:
  void DropOldestUntil(std::size_t incoming);
  // 块复用：已消费块移入有界回收缓存，后续 Push 复用其底层存储。
  // 单块上限 16KiB、每队列总上限 64KiB、最多 64 块。
  void RecycleChunk(std::string&& chunk) noexcept;
  std::string TakeChunk();
  void PopFrontChunk() noexcept;  // 最旧块回收并前移
  void ResetChunks() noexcept;    // 清空当前块序列（不释放回收缓存）

  static constexpr std::size_t kMaxRecycleChunkCapacity = 16u << 10;
  static constexpr std::size_t kMaxRecycleBytes = 64u << 10;
  static constexpr std::size_t kMaxRecycleChunks = 64;
  static constexpr std::size_t kCompactThreshold = 32;

  Options opt_;
  std::vector<std::string> chunks_;
  std::size_t head_ = 0;          // chunks_ 中首个活跃块下标（已消费前缀被跳过）
  std::size_t front_offset_ = 0;  // 首块已消费偏移
  std::size_t bytes_ = 0;
  std::vector<std::string> recycle_;
  std::size_t recycle_bytes_ = 0;
};

}  // namespace netio

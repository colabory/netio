// NetIO public API: netio/core/poller.h (T015)
// IO 多路复用后端抽象：epoll（默认）/ io_uring（可选）/ kqueue / IOCP 实现同一契约。
// 所有方法仅在所属 EventLoop 线程调用（Wakeup 线程安全）。
#pragma once

#include <cstdint>
#include <vector>

#include "netio/base/error.h"

namespace netio {

class Channel;

class Poller {
 public:
  struct Event {
    int fd = -1;
    std::uint32_t events = 0;
    Channel* channel = nullptr;
  };

  enum EventBits : std::uint32_t {
    kReadable = 1u << 0,
    kWritable = 1u << 1,
    kError = 1u << 2,
    kHangup = 1u << 3,
  };

  virtual ~Poller() = default;

  // 注册 fd 与关注事件（kReadable / kWritable 等）。重复 Add 返回 kInvalidState。
  virtual Result<void> Add(int fd, std::uint32_t events, Channel* ch) = 0;
  // 修改关注事件与绑定的 Channel。未知 fd 返回 kInvalidArgument。
  virtual Result<void> Mod(int fd, std::uint32_t events, Channel* ch) = 0;
  // 移除 fd。未知 fd 返回 kInvalidArgument。
  virtual Result<void> Del(int fd) = 0;
  // 等待就绪事件，追加到 out（不清空 out 原有内容）。timeout_ms < 0 表示无限等待。
  // 返回本次就绪事件数。
  virtual Result<int> Wait(int timeout_ms, std::vector<Event>* out) = 0;
  // 线程安全：唤醒阻塞在 Wait 的线程。
  virtual void Wakeup() = 0;
};

}  // namespace netio

// NetIO public API: netio/core/channel.h (T021)
// fd 与其关注事件/回调的绑定。仅在所属 EventLoop 线程使用。
// 读暂停即从 Poller 摘除 EPOLLIN，读恢复重新注册。
#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "netio/core/poller.h"

namespace netio {

class EventLoop;

class Channel {
 public:
  using Callback = std::function<void()>;

  Channel(EventLoop* loop, int fd) noexcept;
  ~Channel();  // 若已注册则自动从 Poller 移除

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  int fd() const noexcept { return fd_; }
  EventLoop* loop() const noexcept { return loop_; }
  std::uint32_t events() const noexcept { return events_; }
  bool is_reading() const noexcept { return (events_ & Poller::kReadable) != 0; }
  bool is_writing() const noexcept { return (events_ & Poller::kWritable) != 0; }
  bool added() const noexcept { return added_; }

  void EnableReading();
  void DisableReading();
  void EnableWriting();
  void DisableWriting();
  void DisableAll();

  // 显式移除：从 Poller 注销并标记为 removed，之后 HandleEvent 不再回调。
  void Remove();

  void SetReadCallback(Callback cb);
  void SetWriteCallback(Callback cb);
  void SetErrorCallback(Callback cb);
  void SetCloseCallback(Callback cb);

  // 生命周期保护：owner 失效后 HandleEvent 直接返回；回调期间持有 owner 强引用。
  void Tie(const std::shared_ptr<void>& owner);

  // 由 EventLoop 分发就绪事件。
  // 回调顺序：error → read → write → close（kHangup）。
  void HandleEvent(std::uint32_t revents);

 private:
  void Update();

  EventLoop* loop_ = nullptr;
  int fd_ = -1;
  std::uint32_t events_ = 0;
  std::uint32_t revents_ = 0;
  bool added_ = false;
  bool removed_ = false;

  Callback read_cb_;
  Callback write_cb_;
  Callback error_cb_;
  Callback close_cb_;

  std::weak_ptr<void> tie_;
  bool tied_ = false;
};

}  // namespace netio

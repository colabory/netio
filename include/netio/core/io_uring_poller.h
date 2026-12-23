// NetIO optional backend: netio/core/io_uring_poller.h (T091)
// Linux io_uring 就绪复用后端（Poller 实现）：原生系统调用（io_uring_setup/io_uring_enter，
// 无 liburing 依赖）+ POLL_ADD/ASYNC_CANCEL + eventfd 唤醒 + timerfd 超时。
// 用法：注入 EventLoop 即可替换默认 epoll 后端（默认仍为 EpollPoller，io_uring 默认关闭）：
//   auto loop = EventLoop(std::make_unique<IoUringPoller>(), &SystemClock::Instance());
// 边界：仅就绪通知（readiness，POLL_ADD），不包含 io_uring 原生异步读写（SQE Read/Write/
// Send/Recv）；若内核/环境禁用 io_uring，构造后 initialized()==false，Poller 方法返回
// kSystemError。
#pragma once

#include <cstdint>
#include <memory>

#include "netio/core/poller.h"

namespace netio {

class IoUringPoller final : public Poller {
 public:
  IoUringPoller();
  ~IoUringPoller() override;

  IoUringPoller(const IoUringPoller&) = delete;
  IoUringPoller& operator=(const IoUringPoller&) = delete;

  // 探测当前内核/环境是否允许 io_uring（io_uring_setup 探测后立即关闭，不保留实例）。
  static bool IsSupported() noexcept;

  // 构造是否成功初始化 ring（失败原因见 init_errno()）。
  bool initialized() const noexcept;
  int init_errno() const noexcept;

  Result<void> Add(int fd, std::uint32_t events, Channel* ch) override;
  Result<void> Mod(int fd, std::uint32_t events, Channel* ch) override;
  Result<void> Del(int fd) override;
  Result<int> Wait(int timeout_ms, std::vector<Event>* out) override;
  void Wakeup() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace netio

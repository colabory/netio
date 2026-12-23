// NetIO public API: netio/core/epoll_poller.h (T020)
// Linux epoll 实现的 Poller（默认传输后端）。内部含 eventfd 作为唤醒通道。
#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "netio/core/poller.h"

namespace netio {

class EpollPoller final : public Poller {
 public:
  EpollPoller();
  ~EpollPoller() override;

  EpollPoller(const EpollPoller&) = delete;
  EpollPoller& operator=(const EpollPoller&) = delete;

  Result<void> Add(int fd, std::uint32_t events, Channel* ch) override;
  Result<void> Mod(int fd, std::uint32_t events, Channel* ch) override;
  Result<void> Del(int fd) override;
  Result<int> Wait(int timeout_ms, std::vector<Event>* out) override;
  void Wakeup() override;

 private:
  void DrainWakeup() noexcept;

  int epfd_ = -1;
  int wakeup_fd_ = -1;
  int init_errno_ = 0;
  std::unordered_map<int, Channel*> channels_;
};

}  // namespace netio

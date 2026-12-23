#include "netio/core/epoll_poller.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

#include "netio/base/error.h"

namespace netio {

namespace {

constexpr int kMaxEventsPerWait = 64;

std::uint32_t ToEpollEvents(std::uint32_t events) {
  std::uint32_t out = EPOLLRDHUP;
  if ((events & Poller::kReadable) != 0) {
    out |= EPOLLIN;
  }
  if ((events & Poller::kWritable) != 0) {
    out |= EPOLLOUT;
  }
  return out;
}

std::uint32_t FromEpollEvents(std::uint32_t ep_events) {
  std::uint32_t out = 0;
  if ((ep_events & EPOLLIN) != 0) {
    out |= Poller::kReadable;
  }
  if ((ep_events & EPOLLOUT) != 0) {
    out |= Poller::kWritable;
  }
  if ((ep_events & EPOLLERR) != 0) {
    out |= Poller::kError;
  }
  if ((ep_events & (EPOLLHUP | EPOLLRDHUP)) != 0) {
    out |= Poller::kHangup;
  }
  return out;
}

}  // namespace

EpollPoller::EpollPoller() {
  epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (epfd_ < 0) {
    init_errno_ = errno;
    return;
  }
  wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wakeup_fd_ < 0) {
    init_errno_ = errno;
    ::close(epfd_);
    epfd_ = -1;
    return;
  }
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.fd = wakeup_fd_;
  if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, wakeup_fd_, &ev) != 0) {
    init_errno_ = errno;
    ::close(wakeup_fd_);
    ::close(epfd_);
    wakeup_fd_ = -1;
    epfd_ = -1;
  }
}

EpollPoller::~EpollPoller() {
  if (wakeup_fd_ >= 0) {
    ::close(wakeup_fd_);
  }
  if (epfd_ >= 0) {
    ::close(epfd_);
  }
}

Result<void> EpollPoller::Add(int fd, std::uint32_t events, Channel* ch) {
  if (fd < 0 || ch == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "EpollPoller::Add"};
  }
  if (epfd_ < 0) {
    return Error{ErrorCode::kSystemError, init_errno_, "EpollPoller not initialized"};
  }
  if (channels_.count(fd) != 0) {
    return Error{ErrorCode::kInvalidState, EEXIST, "EpollPoller::Add duplicate fd"};
  }
  epoll_event ev{};
  ev.events = ToEpollEvents(events);
  ev.data.fd = fd;
  if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
    const int err = errno;
    if (err == EEXIST) {
      return Error{ErrorCode::kInvalidState, err, "epoll_ctl ADD: exists"};
    }
    return MakeSystemError(err, "epoll_ctl ADD");
  }
  channels_.emplace(fd, ch);
  return Result<void>();
}

Result<void> EpollPoller::Mod(int fd, std::uint32_t events, Channel* ch) {
  if (fd < 0 || ch == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "EpollPoller::Mod"};
  }
  if (epfd_ < 0) {
    return Error{ErrorCode::kSystemError, init_errno_, "EpollPoller not initialized"};
  }
  auto it = channels_.find(fd);
  if (it == channels_.end()) {
    return Error{ErrorCode::kInvalidArgument, ENOENT, "EpollPoller::Mod unknown fd"};
  }
  epoll_event ev{};
  ev.events = ToEpollEvents(events);
  ev.data.fd = fd;
  if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
    const int err = errno;
    if (err == ENOENT) {
      return Error{ErrorCode::kInvalidArgument, err, "epoll_ctl MOD: not found"};
    }
    return MakeSystemError(err, "epoll_ctl MOD");
  }
  it->second = ch;
  return Result<void>();
}

Result<void> EpollPoller::Del(int fd) {
  if (fd < 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "EpollPoller::Del"};
  }
  if (epfd_ < 0) {
    return Error{ErrorCode::kSystemError, init_errno_, "EpollPoller not initialized"};
  }
  if (channels_.count(fd) == 0) {
    return Error{ErrorCode::kInvalidArgument, ENOENT, "EpollPoller::Del unknown fd"};
  }
  if (::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr) != 0) {
    const int err = errno;
    if (err == ENOENT || err == EBADF) {
      channels_.erase(fd);
      return Error{ErrorCode::kInvalidArgument, err, "epoll_ctl DEL: not found"};
    }
    return MakeSystemError(err, "epoll_ctl DEL");
  }
  channels_.erase(fd);
  return Result<void>();
}

Result<int> EpollPoller::Wait(int timeout_ms, std::vector<Event>* out) {
  if (out == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "EpollPoller::Wait null out"};
  }
  if (epfd_ < 0) {
    return Error{ErrorCode::kSystemError, init_errno_, "EpollPoller not initialized"};
  }
  epoll_event evs[kMaxEventsPerWait];
  const int n = ::epoll_wait(epfd_, evs, kMaxEventsPerWait, timeout_ms);
  if (n < 0) {
    if (errno == EINTR) {
      return Result<int>(0);
    }
    return MakeSystemError(errno, "epoll_wait");
  }
  int count = 0;
  for (int i = 0; i < n; ++i) {
    if (evs[i].data.fd == wakeup_fd_) {
      DrainWakeup();
      continue;  // 唤醒事件不对外暴露
    }
    auto it = channels_.find(evs[i].data.fd);
    if (it == channels_.end()) {
      continue;
    }
    Event event;
    event.fd = evs[i].data.fd;
    event.events = FromEpollEvents(evs[i].events);
    event.channel = it->second;
    out->push_back(event);
    ++count;
  }
  return Result<int>(count);
}

void EpollPoller::Wakeup() {
  if (wakeup_fd_ < 0) {
    return;
  }
  const std::uint64_t one = 1;
  const ssize_t n = ::write(wakeup_fd_, &one, sizeof(one));
  (void)n;  // 计数饱和（EAGAIN）也无妨：已有待处理唤醒
}

void EpollPoller::DrainWakeup() noexcept {
  if (wakeup_fd_ < 0) {
    return;
  }
  std::uint64_t value = 0;
  while (::read(wakeup_fd_, &value, sizeof(value)) > 0) {
  }
}

}  // namespace netio

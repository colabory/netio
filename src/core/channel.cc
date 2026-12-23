#include "netio/core/channel.h"

#include <utility>

#include "netio/core/event_loop.h"

namespace netio {

Channel::Channel(EventLoop* loop, int fd) noexcept : loop_(loop), fd_(fd) {}

Channel::~Channel() {
  if (added_ && loop_ != nullptr) {
    const auto r = loop_->poller()->Del(fd_);
    (void)r;
    added_ = false;
  }
}

void Channel::Update() {
  if (loop_ == nullptr || removed_) {
    return;
  }
  Poller* const poller = loop_->poller();
  if (events_ != 0) {
    if (!added_) {
      const auto r = poller->Add(fd_, events_, this);
      if (r.ok()) {
        added_ = true;
      }
    } else {
      const auto r = poller->Mod(fd_, events_, this);
      (void)r;
    }
  } else if (added_) {
    const auto r = poller->Del(fd_);
    (void)r;
    added_ = false;
  }
}

void Channel::EnableReading() {
  events_ |= Poller::kReadable;
  Update();
}

void Channel::DisableReading() {
  events_ &= ~Poller::kReadable;
  Update();
}

void Channel::EnableWriting() {
  events_ |= Poller::kWritable;
  Update();
}

void Channel::DisableWriting() {
  events_ &= ~Poller::kWritable;
  Update();
}

void Channel::DisableAll() {
  events_ = 0;
  Update();
}

void Channel::Remove() {
  DisableAll();
  removed_ = true;
}

void Channel::SetReadCallback(Callback cb) {
  read_cb_ = std::move(cb);
}
void Channel::SetWriteCallback(Callback cb) {
  write_cb_ = std::move(cb);
}
void Channel::SetErrorCallback(Callback cb) {
  error_cb_ = std::move(cb);
}
void Channel::SetCloseCallback(Callback cb) {
  close_cb_ = std::move(cb);
}

void Channel::Tie(const std::shared_ptr<void>& owner) {
  tie_ = owner;
  tied_ = true;
}

void Channel::HandleEvent(std::uint32_t revents) {
  if (removed_) {
    return;
  }
  std::shared_ptr<void> guard;
  if (tied_) {
    guard = tie_.lock();
    if (guard == nullptr) {
      return;  // owner 已销毁：不再回调
    }
  }

  revents_ = revents;
  if ((revents_ & Poller::kError) != 0 && error_cb_ && !removed_) {
    error_cb_();
    if (removed_) {
      revents_ = 0;
      return;
    }
  }
  if ((revents_ & Poller::kReadable) != 0 && read_cb_ && !removed_) {
    read_cb_();
    if (removed_) {
      revents_ = 0;
      return;
    }
  }
  if ((revents_ & Poller::kWritable) != 0 && write_cb_ && !removed_) {
    write_cb_();
    if (removed_) {
      revents_ = 0;
      return;
    }
  }
  if ((revents_ & Poller::kHangup) != 0 && close_cb_ && !removed_) {
    close_cb_();
  }
  revents_ = 0;
  (void)guard;
}

}  // namespace netio

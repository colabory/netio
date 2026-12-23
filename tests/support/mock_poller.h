// 测试用 MockPoller（T015）：内存实现，事件由测试显式注入，用于验证 EventLoop 逻辑。
#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "netio/core/poller.h"

namespace netio {

class MockPoller final : public Poller {
 public:
  Result<void> Add(int fd, std::uint32_t events, Channel* ch) override {
    if (fd < 0 || ch == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "MockPoller::Add"};
    }
    if (entries_.count(fd) != 0) {
      return Error{ErrorCode::kInvalidState, 0, "MockPoller::Add duplicate fd"};
    }
    entries_[fd] = Entry{events, ch};
    return Result<void>();
  }

  Result<void> Mod(int fd, std::uint32_t events, Channel* ch) override {
    auto it = entries_.find(fd);
    if (it == entries_.end() || ch == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "MockPoller::Mod"};
    }
    it->second = Entry{events, ch};
    return Result<void>();
  }

  Result<void> Del(int fd) override {
    if (entries_.erase(fd) == 0) {
      return Error{ErrorCode::kInvalidArgument, 0, "MockPoller::Del"};
    }
    return Result<void>();
  }

  Result<int> Wait(int /*timeout_ms*/, std::vector<Event>* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "MockPoller::Wait null out"};
    }
    int count = 0;
    for (const Pending& p : pending_) {
      auto it = entries_.find(p.fd);
      if (it == entries_.end()) {
        continue;  // 已移除的 fd 不再投递
      }
      Event ev;
      ev.fd = p.fd;
      ev.events = p.events;
      ev.channel = it->second.channel;
      out->push_back(ev);
      ++count;
    }
    pending_.clear();
    return Result<int>(count);
  }

  void Wakeup() override { ++wakeups_; }

  // ---- 测试辅助 ----
  void Inject(int fd, std::uint32_t events) { pending_.push_back(Pending{fd, events}); }
  bool Has(int fd) const { return entries_.count(fd) != 0; }
  std::uint32_t EventsOf(int fd) const {
    auto it = entries_.find(fd);
    return it == entries_.end() ? 0u : it->second.events;
  }
  Channel* ChannelOf(int fd) const {
    auto it = entries_.find(fd);
    return it == entries_.end() ? nullptr : it->second.channel;
  }
  std::size_t size() const { return entries_.size(); }
  int wakeups() const { return wakeups_; }

 private:
  struct Entry {
    std::uint32_t events = 0;
    Channel* channel = nullptr;
  };
  struct Pending {
    int fd = -1;
    std::uint32_t events = 0;
  };

  std::unordered_map<int, Entry> entries_;
  std::vector<Pending> pending_;
  int wakeups_ = 0;
};

}  // namespace netio

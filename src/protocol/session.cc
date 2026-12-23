#include "netio/protocol/session.h"

#include <utility>

#include "netio/core/event_loop.h"

namespace netio {

Session::Session(EventLoop* loop, Sender sender, std::size_t max_pending)
    : loop_(loop), sender_(std::move(sender)), max_pending_(max_pending) {}

Session::~Session() {
  if (loop_ != nullptr) {
    if (idle_timer_id_ != kInvalidTimerId) {
      loop_->CancelTimer(idle_timer_id_);
      idle_timer_id_ = kInvalidTimerId;
    }
    if (heartbeat_timer_id_ != kInvalidTimerId) {
      loop_->CancelTimer(heartbeat_timer_id_);
      heartbeat_timer_id_ = kInvalidTimerId;
    }
    for (auto& kv : pending_) {
      if (kv.second.timer_id != kInvalidTimerId) {
        loop_->CancelTimer(kv.second.timer_id);
      }
    }
  }
}

Error Session::Request(std::uint64_t request_id, MessagePtr msg, std::chrono::milliseconds timeout,
                       ResponseCallback cb) {
  return RegisterPending(request_id, std::move(msg), timeout, FinalPredicate(), std::move(cb));
}

Error Session::RequestStream(std::uint64_t request_id, MessagePtr msg,
                             std::chrono::milliseconds timeout, FinalPredicate is_final,
                             ResponseCallback cb) {
  if (!is_final) {
    return Error{ErrorCode::kInvalidArgument, 0, "Session::RequestStream null is_final"};
  }
  return RegisterPending(request_id, std::move(msg), timeout, std::move(is_final), std::move(cb));
}

Error Session::RegisterPending(std::uint64_t request_id, MessagePtr msg,
                               std::chrono::milliseconds timeout, FinalPredicate is_final,
                               ResponseCallback cb) {
  if (loop_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "Session: null loop"};
  }
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "Session::Request null callback"};
  }
  if (msg == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "Session::Request null message"};
  }
  if (pending_.count(request_id) != 0) {
    return Error{ErrorCode::kInvalidState, 0, "Session::Request duplicate id"};
  }
  if (pending_.size() >= max_pending_) {
    return Error{ErrorCode::kResourceExhausted, 0, "Session: too many pending requests"};
  }
  if (!sender_) {
    return Error{ErrorCode::kInvalidState, 0, "Session: no sender"};
  }

  const Error send_error = sender_(request_id, *msg);
  if (!send_error.ok()) {
    return send_error;  // 发送失败：不登记 pending
  }

  PendingEntry entry;
  entry.cb = std::move(cb);
  entry.is_final = std::move(is_final);
  if (timeout > std::chrono::milliseconds::zero()) {
    const auto t = loop_->ScheduleTimer(std::chrono::duration_cast<Duration>(timeout),
                                        [this, request_id] { OnRequestTimeout(request_id); });
    if (t.ok()) {
      entry.timer_id = t.value();
    }
  }
  pending_.emplace(request_id, std::move(entry));
  Touch();
  return Error{};
}

Error Session::HandleResponseOrChunk(std::uint64_t request_id, MessagePtr msg) {
  const auto it = pending_.find(request_id);
  if (it == pending_.end()) {
    return Error{ErrorCode::kInvalidArgument, 0, "Session::HandleResponse unknown id"};
  }
  if (it->second.is_final && msg != nullptr && !it->second.is_final(*msg)) {
    // 非终态分块：保留 pending（含总超时定时器），回调本次数据。
    ResponseCallback cb = it->second.cb;
    Touch();
    cb(Result<MessagePtr>(std::move(msg)));
    return Error{};
  }
  if (it->second.timer_id != kInvalidTimerId && loop_ != nullptr) {
    loop_->CancelTimer(it->second.timer_id);
  }
  ResponseCallback cb = std::move(it->second.cb);
  pending_.erase(it);
  Touch();
  cb(Result<MessagePtr>(std::move(msg)));
  return Error{};
}

Error Session::HandleResponse(std::uint64_t request_id, MessagePtr msg) {
  const auto it = pending_.find(request_id);
  if (it == pending_.end()) {
    return Error{ErrorCode::kInvalidArgument, 0, "Session::HandleResponse unknown id"};
  }
  if (it->second.timer_id != kInvalidTimerId && loop_ != nullptr) {
    loop_->CancelTimer(it->second.timer_id);
  }
  ResponseCallback cb = std::move(it->second.cb);
  pending_.erase(it);
  Touch();
  cb(Result<MessagePtr>(std::move(msg)));
  return Error{};
}

bool Session::Cancel(std::uint64_t request_id) {
  const auto it = pending_.find(request_id);
  if (it == pending_.end()) {
    return false;
  }
  if (it->second.timer_id != kInvalidTimerId && loop_ != nullptr) {
    loop_->CancelTimer(it->second.timer_id);
  }
  pending_.erase(it);
  return true;
}

void Session::FailAll(ErrorCode code) {
  auto entries = std::move(pending_);
  pending_.clear();
  for (auto& kv : entries) {
    if (kv.second.timer_id != kInvalidTimerId && loop_ != nullptr) {
      loop_->CancelTimer(kv.second.timer_id);
    }
    if (kv.second.cb) {
      kv.second.cb(Error{code, 0, "session failed"});
    }
  }
}

bool Session::IsPending(std::uint64_t request_id) const {
  return pending_.count(request_id) != 0;
}

void Session::OnRequestTimeout(std::uint64_t request_id) {
  const auto it = pending_.find(request_id);
  if (it == pending_.end()) {
    return;
  }
  ResponseCallback cb = std::move(it->second.cb);
  pending_.erase(it);
  if (cb) {
    cb(Error{ErrorCode::kTimeout, 0, "request timeout"});
  }
}

void Session::SetIdleTimeout(std::chrono::milliseconds timeout, std::function<void()> on_idle) {
  idle_timeout_ = timeout;
  on_idle_ = std::move(on_idle);
  if (loop_ == nullptr) {
    return;
  }
  if (idle_timer_id_ != kInvalidTimerId) {
    loop_->CancelTimer(idle_timer_id_);
    idle_timer_id_ = kInvalidTimerId;
  }
  if (idle_timeout_ > std::chrono::milliseconds::zero()) {
    ResetIdleTimer();
  }
}

void Session::SetHeartbeatInterval(std::chrono::milliseconds interval,
                                   std::function<void()> on_heartbeat) {
  if (loop_ == nullptr) {
    return;
  }
  if (heartbeat_timer_id_ != kInvalidTimerId) {
    loop_->CancelTimer(heartbeat_timer_id_);
    heartbeat_timer_id_ = kInvalidTimerId;
  }
  if (interval > std::chrono::milliseconds::zero()) {
    const auto t = loop_->ScheduleRepeating(std::chrono::duration_cast<Duration>(interval),
                                            [cb = std::move(on_heartbeat)] {
                                              if (cb) {
                                                cb();
                                              }
                                            });
    if (t.ok()) {
      heartbeat_timer_id_ = t.value();
    }
  }
}

void Session::Touch() {
  if (idle_timeout_ > std::chrono::milliseconds::zero() && loop_ != nullptr) {
    ResetIdleTimer();
  }
}

void Session::ResetIdleTimer() {
  if (idle_timer_id_ != kInvalidTimerId) {
    loop_->CancelTimer(idle_timer_id_);
    idle_timer_id_ = kInvalidTimerId;
  }
  const auto t = loop_->ScheduleTimer(std::chrono::duration_cast<Duration>(idle_timeout_), [this] {
    idle_timer_id_ = kInvalidTimerId;
    if (on_idle_) {
      on_idle_();
    }
  });
  if (t.ok()) {
    idle_timer_id_ = t.value();
  }
}

}  // namespace netio

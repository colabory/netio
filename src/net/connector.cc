#include "netio/net/connector.h"

#include <utility>

#include "netio/core/channel.h"
#include "netio/core/event_loop.h"

namespace netio {

Connector::Connector(EventLoop* loop, std::string addr) : loop_(loop), addr_(std::move(addr)) {}

Connector::~Connector() {
  Cancel();
  channel_.reset();
}

void Connector::Start(ResultCallback cb, std::chrono::milliseconds timeout) {
  if (loop_ == nullptr) {
    if (cb) {
      cb(Error{ErrorCode::kInvalidArgument, 0, "Connector null loop"});
    }
    return;
  }
  if (state_ == State::kConnecting) {
    if (cb) {
      const auto r = loop_->Post(
          [cb] { cb(Error{ErrorCode::kInvalidState, 0, "Connector already in progress"}); });
      (void)r;
    }
    return;
  }
  cb_ = std::move(cb);
  channel_.reset();  // 上一次连接遗留下来的 Channel（此时不在其回调栈内）

  const auto parsed = ParseIpv4Endpoint(addr_);
  if (!parsed.ok()) {
    Finish(parsed.error());
    return;
  }
  auto sock = Socket::CreateTcp();
  if (!sock.ok()) {
    Finish(sock.error());
    return;
  }
  socket_ = std::move(sock.value());
  state_ = State::kConnecting;

  const auto cr = socket_.Connect(parsed.value());
  if (cr.ok()) {
    Finish(Result<Socket>(std::move(socket_)));
    return;
  }
  if (cr.error().code != ErrorCode::kWouldBlock) {
    Finish(cr.error());
    return;
  }

  // 连接进行中：等可写事件（内核完成握手或失败）。
  channel_ = std::make_unique<Channel>(loop_, socket_.fd());
  channel_->SetWriteCallback([this] { HandleWritable(); });
  channel_->SetErrorCallback([this] { HandleError(); });
  channel_->SetCloseCallback([this] { HandleError(); });
  channel_->EnableWriting();

  if (timeout > std::chrono::milliseconds::zero()) {
    const auto t = loop_->ScheduleTimer(std::chrono::duration_cast<Duration>(timeout),
                                        [this] { HandleTimeout(); });
    if (t.ok()) {
      timer_id_ = t.value();
    }
  }
}

void Connector::Cancel() {
  if (state_ != State::kConnecting) {
    return;
  }
  cb_ = nullptr;
  Cleanup();
  state_ = State::kIdle;
}

void Connector::Cleanup() {
  if (loop_ != nullptr && timer_id_ != kInvalidTimerId) {
    loop_->CancelTimer(timer_id_);
  }
  timer_id_ = kInvalidTimerId;
  // 注意：此时可能正处于 Channel 回调栈内（HandleWritable/HandleError），
  // 不能同步销毁 Channel（HandleEvent 返回后仍会访问自身状态）。
  // 只从 Poller 注销；对象在下次 Start 或析构时释放。
  if (channel_) {
    channel_->Remove();
  }
  socket_.Close();
}

void Connector::HandleWritable() {
  if (state_ != State::kConnecting) {
    return;
  }
  const auto err = socket_.GetSocketError();
  if (!err.ok()) {
    Finish(err.error());
    return;
  }
  if (err.value() != 0) {
    Finish(MakeSystemError(err.value(), "connect failed"));
    return;
  }
  // 成功：先把 socket 移出，再清理 channel/timer。
  Socket connected = std::move(socket_);
  Cleanup();
  state_ = State::kIdle;
  ResultCallback cb = std::move(cb_);
  cb_ = nullptr;
  if (cb) {
    auto holder = std::make_shared<Result<Socket>>(Result<Socket>(std::move(connected)));
    const auto posted = loop_->Post([cb, holder] { cb(std::move(*holder)); });
    (void)posted;
  }
}

void Connector::HandleError() {
  if (state_ != State::kConnecting) {
    return;
  }
  const auto err = socket_.GetSocketError();
  if (err.ok() && err.value() != 0) {
    Finish(MakeSystemError(err.value(), "connect failed"));
    return;
  }
  Finish(Error{ErrorCode::kConnectionClosed, 0, "connect failed"});
}

void Connector::HandleTimeout() {
  if (state_ != State::kConnecting) {
    return;
  }
  timer_id_ = kInvalidTimerId;  // 定时器已触发
  Finish(Error{ErrorCode::kTimeout, 0, "connect timeout"});
}

void Connector::Finish(Result<Socket> result) {
  Cleanup();
  state_ = State::kIdle;
  ResultCallback cb = std::move(cb_);
  cb_ = nullptr;
  if (!cb) {
    return;
  }
  if (loop_ != nullptr && loop_->InLoopThread()) {
    // 统一异步：通过 Post 投递，避免在 Start 内重入回调。
    auto holder = std::make_shared<Result<Socket>>(std::move(result));
    const auto posted = loop_->Post([cb, holder] { cb(std::move(*holder)); });
    (void)posted;
  } else {
    cb(std::move(result));
  }
}

}  // namespace netio

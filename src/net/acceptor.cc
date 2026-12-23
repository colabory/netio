#include "netio/net/acceptor.h"

#include <cerrno>
#include <utility>

#include "netio/core/channel.h"
#include "netio/core/event_loop.h"
#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

Acceptor::Acceptor(EventLoop* loop, std::string listen_addr)
    : loop_(loop), listen_addr_str_(std::move(listen_addr)) {}

Acceptor::~Acceptor() {
  Stop();
}

void Acceptor::SetReuseAddr(bool on) {
  reuse_addr_ = on;
}

void Acceptor::SetReusePort(bool on) {
  reuse_port_ = on;
}

void Acceptor::SetBacklog(int backlog) {
  backlog_ = backlog;
}

void Acceptor::SetMetrics(MetricsRegistry* metrics) {
  accept_errors_metrics_ =
      metrics != nullptr ? metrics->RegisterCounter(metrics::kAcceptErrorsTotal) : nullptr;
}

Result<void> Acceptor::Start(NewConnectionCallback cb) {
  if (listening_) {
    return Error{ErrorCode::kInvalidState, 0, "Acceptor already started"};
  }
  if (loop_ == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "Acceptor null loop"};
  }
  const auto parsed = ParseIpv4Endpoint(listen_addr_str_);
  if (!parsed.ok()) {
    return parsed.error();
  }

  auto sock = Socket::CreateTcp();
  if (!sock.ok()) {
    return sock.error();
  }
  Socket& s = sock.value();
  if (reuse_addr_) {
    const auto r = s.SetReuseAddr(true);
    if (!r.ok()) {
      return r.error();
    }
  }
  if (reuse_port_) {
    const auto r = s.SetReusePort(true);
    if (!r.ok()) {
      return r.error();
    }
  }
  auto r = s.Bind(parsed.value());
  if (!r.ok()) {
    return r.error();
  }
  r = s.Listen(backlog_);
  if (!r.ok()) {
    return r.error();
  }

  const auto local = s.LocalAddr();
  if (local.ok()) {
    bound_addr_ = FormatIpv4Endpoint(local.value());
  }

  socket_ = std::move(s);
  cb_ = std::move(cb);
  channel_ = std::make_unique<Channel>(loop_, socket_.fd());
  channel_->SetReadCallback([this] { HandleRead(); });
  channel_->EnableReading();
  listening_ = true;
  paused_ = false;
  return Result<void>();
}

void Acceptor::Stop() {
  if (channel_) {
    channel_->Remove();
    channel_.reset();
  }
  socket_.Close();
  listening_ = false;
  paused_ = false;
  bound_addr_.clear();
}

void Acceptor::PauseAccept() {
  if (!listening_ || paused_) {
    return;
  }
  paused_ = true;
  if (channel_) {
    channel_->DisableReading();
  }
}

void Acceptor::ResumeAccept() {
  if (!listening_ || !paused_) {
    return;
  }
  paused_ = false;
  if (channel_) {
    channel_->EnableReading();
  }
}

std::string Acceptor::listen_addr() const {
  return bound_addr_.empty() ? listen_addr_str_ : bound_addr_;
}

int Acceptor::fd() const noexcept {
  return listening_ ? socket_.fd() : -1;
}

void Acceptor::HandleRead() {
  if (!listening_ || paused_) {
    return;
  }
  while (listening_ && !paused_) {
    std::string peer;
    auto accepted = socket_.Accept(&peer);
    if (!accepted.ok()) {
      const Error& err = accepted.error();
      if (err.code == ErrorCode::kWouldBlock) {
        break;
      }
      ++accept_errors_;
      if (accept_errors_metrics_ != nullptr) {
        accept_errors_metrics_->Inc();
      }
      if (err.sys_errno == EMFILE || err.sys_errno == ENFILE || err.sys_errno == ENOBUFS ||
          err.sys_errno == ENOMEM) {
        PauseAccept();  // 资源耗尽：暂停 accept，等待上层 Resume
      }
      break;
    }
    if (cb_) {
      cb_(std::move(accepted.value()), peer);
    } else {
      accepted.value().Close();
    }
  }
}

}  // namespace netio

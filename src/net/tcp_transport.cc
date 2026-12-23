#include "netio/net/tcp_transport.h"

#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <cerrno>
#include <utility>

#include "netio/base/error.h"
#include "netio/core/event_loop.h"

namespace netio {

TcpTransport::TcpTransport(EventLoop* loop, Socket sock) : loop_(loop), socket_(std::move(sock)) {
  channel_ = std::make_unique<Channel>(loop_, socket_.fd());
  // Channel 回调统一转发到当前用户回调（用户可在之后任意设置）。
  channel_->SetReadCallback([this] {
    if (read_cb_) {
      read_cb_();
    }
  });
  channel_->SetWriteCallback([this] {
    if (write_cb_) {
      write_cb_();
    }
  });
  channel_->SetErrorCallback([this] {
    if (error_cb_) {
      error_cb_();
    }
  });
  channel_->SetCloseCallback([this] {
    if (hangup_cb_) {
      hangup_cb_();
    }
  });
}

TcpTransport::~TcpTransport() {
  Close();
}

int TcpTransport::fd() const noexcept {
  return socket_.fd();
}

void TcpTransport::TieOwner(const std::shared_ptr<void>& owner) {
  if (channel_) {
    channel_->Tie(owner);
  }
}

void TcpTransport::SetReadCallback(IoEventCallback cb) {
  read_cb_ = std::move(cb);
}
void TcpTransport::SetWriteCallback(IoEventCallback cb) {
  write_cb_ = std::move(cb);
}
void TcpTransport::SetErrorCallback(IoEventCallback cb) {
  error_cb_ = std::move(cb);
}
void TcpTransport::SetHangupCallback(IoEventCallback cb) {
  hangup_cb_ = std::move(cb);
}

void TcpTransport::EnableReading() {
  channel_->EnableReading();
}
void TcpTransport::DisableReading() {
  channel_->DisableReading();
}
void TcpTransport::EnableWriting() {
  channel_->EnableWriting();
}
void TcpTransport::DisableWriting() {
  channel_->DisableWriting();
}

Result<std::size_t> TcpTransport::ReadSome(void* buf, std::size_t len) {
  if (closed_) {
    return Error{ErrorCode::kConnectionClosed, 0, "TcpTransport closed"};
  }
  if (buf == nullptr && len != 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "TcpTransport::ReadSome null buf"};
  }
  return socket_.Recv(buf, len);
}

Result<std::size_t> TcpTransport::WriteSome(const BufferView* iov, std::size_t iov_count) {
  if (closed_) {
    return Error{ErrorCode::kConnectionClosed, 0, "TcpTransport closed"};
  }
  if (iov == nullptr || iov_count == 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "TcpTransport::WriteSome empty iov"};
  }
  const std::size_t n = iov_count < kMaxIov ? iov_count : kMaxIov;
  iovec vecs[kMaxIov];
  for (std::size_t i = 0; i < n; ++i) {
    vecs[i].iov_base = const_cast<char*>(iov[i].data());
    vecs[i].iov_len = iov[i].size();
  }
  msghdr msg{};
  msg.msg_iov = vecs;
  msg.msg_iovlen = n;
  const ssize_t r = ::sendmsg(socket_.fd(), &msg, MSG_NOSIGNAL);
  if (r < 0) {
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) {
      return Error{ErrorCode::kWouldBlock, err, "sendmsg would block"};
    }
    return MakeSystemError(err, "sendmsg");
  }
  return Result<std::size_t>(static_cast<std::size_t>(r));
}

Result<std::size_t> TcpTransport::SendFile(int file_fd, std::int64_t* offset, std::size_t len) {
  if (closed_) {
    return Error{ErrorCode::kConnectionClosed, 0, "TcpTransport closed"};
  }
  if (file_fd < 0 || offset == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "TcpTransport::SendFile invalid args"};
  }
  if (len == 0) {
    return Result<std::size_t>(0);
  }
  off_t off = static_cast<off_t>(*offset);
  const ssize_t r = ::sendfile(socket_.fd(), file_fd, &off, len);
  if (r < 0) {
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) {
      return Error{ErrorCode::kWouldBlock, err, "sendfile would block"};
    }
    return MakeSystemError(err, "sendfile");
  }
  *offset = static_cast<std::int64_t>(off);
  return Result<std::size_t>(static_cast<std::size_t>(r));
}

Result<void> TcpTransport::ShutdownWrite() {
  if (closed_) {
    return Error{ErrorCode::kConnectionClosed, 0, "TcpTransport closed"};
  }
  return socket_.ShutdownWrite();
}

void TcpTransport::Close() {
  if (closed_) {
    return;
  }
  closed_ = true;
  // 可能正处于 Channel 回调栈内（Connection 在事件回调中关闭连接）：
  // 仅从 Poller 注销，不在此处销毁 Channel 对象（HandleEvent 返回后仍会访问自身）。
  // Channel 随 TcpTransport 析构释放。
  if (channel_) {
    channel_->Remove();
  }
  socket_.Close();
}

std::string TcpTransport::PeerAddr() const {
  const auto r = socket_.PeerAddr();
  return r.ok() ? FormatIpv4Endpoint(r.value()) : std::string();
}

std::string TcpTransport::LocalAddr() const {
  const auto r = socket_.LocalAddr();
  return r.ok() ? FormatIpv4Endpoint(r.value()) : std::string();
}

}  // namespace netio

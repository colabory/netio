#include "netio/tls/tls_transport.h"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <limits>
#include <utility>

#include "netio/tls/tls_context.h"

namespace netio {

namespace {

Error HandshakeFailedError() {
  const unsigned long err = ERR_get_error();
  if (err != 0) {
    char buf[256] = {};
    ERR_error_string_n(err, buf, sizeof(buf));
    return Error{ErrorCode::kProtocolError, 0, "TLS handshake failed"};
  }
  return Error{ErrorCode::kProtocolError, 0, "TLS handshake failed"};
}

}  // namespace

TlsTransport::TlsTransport(std::shared_ptr<TlsContext> ctx, std::unique_ptr<Transport> inner)
    : ctx_(std::move(ctx)), inner_(std::move(inner)) {}

TlsTransport::~TlsTransport() {
  Close();
}

Result<std::unique_ptr<TlsTransport>> TlsTransport::Create(std::shared_ptr<TlsContext> ctx,
                                                           std::unique_ptr<Transport> inner,
                                                           bool is_server) {
  if (ctx == nullptr || inner == nullptr || ctx->native_handle() == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "TlsTransport: invalid ctx/inner"};
  }
  std::unique_ptr<TlsTransport> tls(new TlsTransport(std::move(ctx), std::move(inner)));
  SSL* const ssl = SSL_new(static_cast<SSL_CTX*>(tls->ctx_->native_handle()));
  if (ssl == nullptr) {
    return Error{ErrorCode::kSystemError, 0, "TlsTransport: SSL_new failed"};
  }
  if (SSL_set_fd(ssl, tls->inner_->fd()) != 1) {
    SSL_free(ssl);
    return Error{ErrorCode::kSystemError, 0, "TlsTransport: SSL_set_fd failed"};
  }
  if (is_server) {
    SSL_set_accept_state(ssl);
  } else {
    SSL_set_connect_state(ssl);
  }
  // T219：客户端 SNI / 主机名校验参数；T2xx：恢复会话（须在 set_connect_state 之后调用——
  // SSL_set_connect_state 会清理 SSL 内部会话状态，提前设置会被丢弃）。
  tls->ctx_->ApplyToSsl(ssl);
  tls->ssl_ = ssl;

  tls->inner_->SetReadCallback([raw = tls.get()] { raw->OnInnerRead(); });
  tls->inner_->SetWriteCallback([raw = tls.get()] { raw->OnInnerWrite(); });
  tls->inner_->SetErrorCallback([raw = tls.get()] { raw->OnInnerError(); });
  tls->inner_->SetHangupCallback([raw = tls.get()] { raw->OnInnerHangup(); });

  tls->DriveHandshake();  // 启动握手（客户端发送 ClientHello；服务端注册读需求）
  return Result<std::unique_ptr<TlsTransport>>(std::move(tls));
}

int TlsTransport::fd() const noexcept {
  return inner_ != nullptr ? inner_->fd() : -1;
}

std::string TlsTransport::selected_alpn() const {
  return TlsContext::SelectedAlpn(ssl_);
}

bool TlsTransport::session_reused() const noexcept {
  return ssl_ != nullptr && SSL_session_reused(static_cast<SSL*>(ssl_)) != 0;
}

EventLoop* TlsTransport::loop() const noexcept {
  return inner_ != nullptr ? inner_->loop() : nullptr;
}

void TlsTransport::TieOwner(const std::shared_ptr<void>& owner) {
  if (inner_ != nullptr) {
    inner_->TieOwner(owner);
  }
}

void TlsTransport::SetReadCallback(IoEventCallback cb) {
  read_cb_ = std::move(cb);
}
void TlsTransport::SetWriteCallback(IoEventCallback cb) {
  write_cb_ = std::move(cb);
}
void TlsTransport::SetErrorCallback(IoEventCallback cb) {
  error_cb_ = std::move(cb);
}
void TlsTransport::SetHangupCallback(IoEventCallback cb) {
  hangup_cb_ = std::move(cb);
}

void TlsTransport::EnableReading() {
  wants_read_ = true;
  UpdateInnerInterest();
}
void TlsTransport::DisableReading() {
  wants_read_ = false;
  UpdateInnerInterest();
}
void TlsTransport::EnableWriting() {
  wants_write_ = true;
  UpdateInnerInterest();
}
void TlsTransport::DisableWriting() {
  wants_write_ = false;
  UpdateInnerInterest();
}

void TlsTransport::UpdateInnerInterest() {
  if (inner_ == nullptr || closed_) {
    return;
  }
  if (state_ == HandshakeState::kHandshaking) {
    // 握手期间由 SSL 需求驱动关注事件（避免 TCP 可写导致的空转）
    if (hs_wants_read_) {
      inner_->EnableReading();
    } else {
      inner_->DisableReading();
    }
    if (hs_wants_write_) {
      inner_->EnableWriting();
    } else {
      inner_->DisableWriting();
    }
    return;
  }
  const bool need_read = wants_read_ || hs_wants_read_;
  const bool need_write = wants_write_ || hs_wants_write_;
  if (need_read) {
    inner_->EnableReading();
  } else {
    inner_->DisableReading();
  }
  if (need_write) {
    inner_->EnableWriting();
  } else {
    inner_->DisableWriting();
  }
}

void TlsTransport::DriveHandshake() {
  if (ssl_ == nullptr || state_ != HandshakeState::kHandshaking) {
    return;
  }
  const int rc = SSL_do_handshake(static_cast<SSL*>(ssl_));
  if (rc == 1) {
    state_ = HandshakeState::kOpen;
    hs_wants_read_ = false;
    hs_wants_write_ = false;
    UpdateInnerInterest();
    if (ctx_ != nullptr) {
      ctx_->OnHandshakeComplete(ssl_);  // 客户端缓存可复用会话（T2xx）
    }
    NotifyReady();
    return;
  }
  const int err = SSL_get_error(static_cast<SSL*>(ssl_), rc);
  if (err == SSL_ERROR_WANT_READ) {
    hs_wants_read_ = true;
    hs_wants_write_ = false;
    UpdateInnerInterest();
  } else if (err == SSL_ERROR_WANT_WRITE) {
    hs_wants_read_ = false;
    hs_wants_write_ = true;
    UpdateInnerInterest();
  } else {
    state_ = HandshakeState::kFailed;
    (void)HandshakeFailedError();
    if (error_cb_) {
      error_cb_();
    }
  }
}

void TlsTransport::NotifyReady() {
  // 握手完成：按用户关注的事件通知上层（驱动 Connection 的读/写流程，含握手期间缓冲的写队列）
  if (wants_read_ && read_cb_) {
    read_cb_();
  }
  if (!closed_ && wants_write_ && write_cb_) {
    write_cb_();
  }
}

void TlsTransport::OnInnerRead() {
  if (closed_) {
    return;
  }
  if (state_ == HandshakeState::kHandshaking) {
    DriveHandshake();
    return;
  }
  if (state_ == HandshakeState::kOpen && wants_read_ && read_cb_) {
    read_cb_();
  }
}

void TlsTransport::OnInnerWrite() {
  if (closed_) {
    return;
  }
  if (state_ == HandshakeState::kHandshaking) {
    DriveHandshake();
    return;
  }
  if (state_ == HandshakeState::kOpen && wants_write_ && write_cb_) {
    write_cb_();
  }
}

void TlsTransport::OnInnerError() {
  if (state_ == HandshakeState::kHandshaking) {
    state_ = HandshakeState::kFailed;
  }
  if (error_cb_) {
    error_cb_();
  }
}

void TlsTransport::OnInnerHangup() {
  if (state_ == HandshakeState::kHandshaking) {
    state_ = HandshakeState::kFailed;
  }
  if (hangup_cb_) {
    hangup_cb_();
  }
}

Result<std::size_t> TlsTransport::ReadSome(void* buf, std::size_t len) {
  if (closed_ || state_ == HandshakeState::kClosed) {
    return Error{ErrorCode::kConnectionClosed, 0, "TlsTransport closed"};
  }
  if (state_ == HandshakeState::kFailed) {
    return Error{ErrorCode::kProtocolError, 0, "TLS handshake failed"};
  }
  if (state_ == HandshakeState::kHandshaking) {
    return Error{ErrorCode::kWouldBlock, 0, "TLS handshake in progress"};
  }
  if (buf == nullptr && len != 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "TlsTransport::ReadSome null buf"};
  }
  const std::size_t capped = len > static_cast<std::size_t>(std::numeric_limits<int>::max())
                                 ? static_cast<std::size_t>(std::numeric_limits<int>::max())
                                 : len;
  const int n = SSL_read(static_cast<SSL*>(ssl_), buf, static_cast<int>(capped));
  if (n > 0) {
    hs_wants_read_ = false;
    hs_wants_write_ = false;
    return Result<std::size_t>(static_cast<std::size_t>(n));
  }
  const int err = SSL_get_error(static_cast<SSL*>(ssl_), n);
  if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
    hs_wants_read_ = (err == SSL_ERROR_WANT_READ);
    hs_wants_write_ = (err == SSL_ERROR_WANT_WRITE);
    UpdateInnerInterest();
    return Error{ErrorCode::kWouldBlock, 0, "SSL_read would block"};
  }
  if (err == SSL_ERROR_ZERO_RETURN) {
    return Result<std::size_t>(0);  // close_notify：干净关闭
  }
  if (err == SSL_ERROR_SYSCALL && n == 0) {
    return Result<std::size_t>(0);  // 对端未发 close_notify 直接关闭
  }
  return Error{ErrorCode::kProtocolError, 0, "SSL_read failed"};
}

Result<std::size_t> TlsTransport::WriteSome(const BufferView* iov, std::size_t iov_count) {
  if (closed_ || state_ == HandshakeState::kClosed) {
    return Error{ErrorCode::kConnectionClosed, 0, "TlsTransport closed"};
  }
  if (iov == nullptr || iov_count == 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "TlsTransport::WriteSome empty iov"};
  }
  if (state_ == HandshakeState::kFailed) {
    return Error{ErrorCode::kProtocolError, 0, "TLS handshake failed"};
  }
  if (state_ == HandshakeState::kHandshaking) {
    return Error{ErrorCode::kWouldBlock, 0, "TLS handshake in progress"};
  }
  const std::size_t n = iov_count < kMaxIov ? iov_count : kMaxIov;
  std::string scratch;
  const char* data = nullptr;
  std::size_t total = 0;
  for (std::size_t i = 0; i < n; ++i) {
    total += iov[i].size();
  }
  if (n == 1) {
    data = iov[0].data();
    total = iov[0].size();
  } else {
    scratch.reserve(total);
    for (std::size_t i = 0; i < n; ++i) {
      scratch.append(iov[i].data(), iov[i].size());
    }
    data = scratch.data();
  }
  if (total == 0) {
    return Result<std::size_t>(0);
  }
  const std::size_t capped = total > static_cast<std::size_t>(std::numeric_limits<int>::max())
                                 ? static_cast<std::size_t>(std::numeric_limits<int>::max())
                                 : total;
  const int written = SSL_write(static_cast<SSL*>(ssl_), data, static_cast<int>(capped));
  if (written > 0) {
    hs_wants_read_ = false;
    hs_wants_write_ = false;
    return Result<std::size_t>(static_cast<std::size_t>(written));
  }
  const int err = SSL_get_error(static_cast<SSL*>(ssl_), written);
  if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
    hs_wants_read_ = (err == SSL_ERROR_WANT_READ);
    hs_wants_write_ = (err == SSL_ERROR_WANT_WRITE);
    UpdateInnerInterest();
    return Error{ErrorCode::kWouldBlock, 0, "SSL_write would block"};
  }
  return Error{ErrorCode::kProtocolError, 0, "SSL_write failed"};
}

Result<void> TlsTransport::ShutdownWrite() {
  if (closed_) {
    return Error{ErrorCode::kConnectionClosed, 0, "TlsTransport closed"};
  }
  if (ssl_ != nullptr && state_ == HandshakeState::kOpen) {
    (void)SSL_shutdown(static_cast<SSL*>(ssl_));  // 尽力发送 close_notify
  }
  if (inner_ != nullptr) {
    return inner_->ShutdownWrite();
  }
  return Result<void>();
}

void TlsTransport::Close() {
  if (closed_) {
    return;
  }
  closed_ = true;
  const bool was_open = state_ == HandshakeState::kOpen;
  state_ = HandshakeState::kClosed;
  if (ssl_ != nullptr) {
    if (was_open) {
      (void)SSL_shutdown(static_cast<SSL*>(ssl_));  // 尽力发送 close_notify（对端可识别有序关闭）
    }
    SSL_free(static_cast<SSL*>(ssl_));
    ssl_ = nullptr;
  }
  if (inner_ != nullptr) {
    inner_->Close();
  }
}

std::string TlsTransport::PeerAddr() const {
  return inner_ != nullptr ? inner_->PeerAddr() : std::string();
}

std::string TlsTransport::LocalAddr() const {
  return inner_ != nullptr ? inner_->LocalAddr() : std::string();
}

}  // namespace netio

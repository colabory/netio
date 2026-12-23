// NetIO optional module: netio/tls/tls_transport.h (T104)
// TLS 装饰器：包装已连接的 Transport（如 TcpTransport），非阻塞完成握手后提供明文读写。
// 事件驱动在所属 EventLoop 线程；握手期间内部关注事件由握手需求驱动，完成后转发用户回调。
// 仅当 -DNETIO_WITH_TLS=ON 时构建（OpenSSL 依赖只在 netio_tls 目标内）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/net/transport.h"

namespace netio {

class TlsContext;

class TlsTransport final : public Transport {
 public:
  enum class HandshakeState : std::uint8_t { kHandshaking, kOpen, kFailed, kClosed };

  // 接管 inner（已连接/已注册到 loop 的 Transport，例如 TcpTransport）的所有权；is_server
  // 决定角色。 创建后应立即（或由上层传输 on_read/on_write）驱动握手；上层可照常
  // EnableReading/Writing。
  static Result<std::unique_ptr<TlsTransport>> Create(std::shared_ptr<TlsContext> ctx,
                                                      std::unique_ptr<Transport> inner,
                                                      bool is_server);
  ~TlsTransport() override;

  TlsTransport(const TlsTransport&) = delete;
  TlsTransport& operator=(const TlsTransport&) = delete;

  int fd() const noexcept override;
  EventLoop* loop() const noexcept override;
  void TieOwner(const std::shared_ptr<void>& owner) override;

  void SetReadCallback(IoEventCallback cb) override;
  void SetWriteCallback(IoEventCallback cb) override;
  void SetErrorCallback(IoEventCallback cb) override;
  void SetHangupCallback(IoEventCallback cb) override;

  void EnableReading() override;
  void DisableReading() override;
  void EnableWriting() override;
  void DisableWriting() override;

  // 握手未完成时返回 kWouldBlock（上层可缓冲并等待可写/握手完成回调重试）。
  Result<std::size_t> ReadSome(void* buf, std::size_t len) override;
  Result<std::size_t> WriteSome(const BufferView* iov, std::size_t iov_count) override;

  Result<void> ShutdownWrite() override;
  void Close() override;

  std::string PeerAddr() const override;
  std::string LocalAddr() const override;

  HandshakeState handshake_state() const noexcept { return state_; }

  // 握手完成后协商到的 ALPN 协议（未协商返回空串；T219）。
  std::string selected_alpn() const;

  // T2xx：本次握手是否复用了会话（SSL_session_reused；客户端与服务端均可查询）。
  bool session_reused() const noexcept;

 private:
  TlsTransport(std::shared_ptr<TlsContext> ctx, std::unique_ptr<Transport> inner);

  void DriveHandshake();
  void UpdateInnerInterest();
  void NotifyReady();
  void OnInnerRead();
  void OnInnerWrite();
  void OnInnerError();
  void OnInnerHangup();

  std::shared_ptr<TlsContext> ctx_;
  std::unique_ptr<Transport> inner_;
  HandshakeState state_ = HandshakeState::kHandshaking;
  // 用户层关注事件
  bool wants_read_ = false;
  bool wants_write_ = false;
  // 握手期间 SSL 需求
  bool hs_wants_read_ = false;
  bool hs_wants_write_ = false;
  bool closed_ = false;
  IoEventCallback read_cb_;
  IoEventCallback write_cb_;
  IoEventCallback error_cb_;
  IoEventCallback hangup_cb_;
  void* ssl_ = nullptr;  // SSL*
};

}  // namespace netio

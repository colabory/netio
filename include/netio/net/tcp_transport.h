// NetIO public API: netio/net/tcp_transport.h (T031)
// 基于非阻塞 TCP socket + Channel 的 Transport 实现。
// 写路径使用 sendmsg(MSG_NOSIGNAL) 聚合多段缓冲区，避免 SIGPIPE 与多次系统调用。
#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "netio/core/channel.h"
#include "netio/net/socket.h"
#include "netio/net/transport.h"

namespace netio {

class TcpTransport final : public Transport {
 public:
  // 接管已连接/监听 socket 的所有权；socket 必须是 non-blocking。
  TcpTransport(EventLoop* loop, Socket sock);
  ~TcpTransport() override;

  TcpTransport(const TcpTransport&) = delete;
  TcpTransport& operator=(const TcpTransport&) = delete;

  int fd() const noexcept override;
  EventLoop* loop() const noexcept override { return loop_; }
  void TieOwner(const std::shared_ptr<void>& owner) override;

  void SetReadCallback(IoEventCallback cb) override;
  void SetWriteCallback(IoEventCallback cb) override;
  void SetErrorCallback(IoEventCallback cb) override;
  void SetHangupCallback(IoEventCallback cb) override;

  void EnableReading() override;
  void DisableReading() override;
  void EnableWriting() override;
  void DisableWriting() override;

  Result<std::size_t> ReadSome(void* buf, std::size_t len) override;
  Result<std::size_t> WriteSome(const BufferView* iov, std::size_t iov_count) override;
  // 零拷贝文件发送（::sendfile，T092）。
  Result<std::size_t> SendFile(int file_fd, std::int64_t* offset, std::size_t len) override;

  Result<void> ShutdownWrite() override;
  void Close() override;

  std::string PeerAddr() const override;
  std::string LocalAddr() const override;

  bool closed() const noexcept { return closed_; }

 private:
  EventLoop* loop_ = nullptr;
  Socket socket_;
  std::unique_ptr<Channel> channel_;
  IoEventCallback read_cb_;
  IoEventCallback write_cb_;
  IoEventCallback error_cb_;
  IoEventCallback hangup_cb_;
  bool closed_ = false;
};

}  // namespace netio

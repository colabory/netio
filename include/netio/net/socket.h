// NetIO public API: netio/net/socket.h (T016)
// RAII fd 封装：非阻塞、CLOEXEC、常用 socket 选项与 IPv4 端点解析。
// 仅 POSIX（Linux 优先）。所有方法不抛异常，返回 Result。
#pragma once

#include <netinet/in.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "netio/base/error.h"

namespace netio {

// 解析 "ip:port"（仅 IPv4 数字地址，port 0..65535，允许 0.0.0.0）。
Result<sockaddr_in> ParseIpv4Endpoint(std::string_view host_port);

// 格式化为 "ip:port"。
std::string FormatIpv4Endpoint(const sockaddr_in& addr);

class Socket {
 public:
  Socket() noexcept = default;
  explicit Socket(int fd) noexcept : fd_(fd) {}
  ~Socket();

  Socket(Socket&& other) noexcept;
  Socket& operator=(Socket&& other) noexcept;
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  bool valid() const noexcept { return fd_ >= 0; }
  int fd() const noexcept { return fd_; }

  void Close() noexcept;
  // 放弃所有权并返回 fd（调用方负责关闭）。
  int Release() noexcept;

  // 创建非阻塞 + CLOEXEC 的 TCP socket。
  static Result<Socket> CreateTcp();
  // 创建非阻塞 + CLOEXEC 的 UDP socket。
  static Result<Socket> CreateUdp();

  Result<void> Bind(const sockaddr_in& addr) const;
  Result<void> Listen(int backlog = 1024) const;

  // 接受连接（accept4: 非阻塞 + CLOEXEC）。没有待处理连接时返回 kWouldBlock。
  // peer_endpoint 非空时写入对端 "ip:port"。
  Result<Socket> Accept(std::string* peer_endpoint = nullptr) const;

  // 发起非阻塞连接：kOk 表示已连接；kWouldBlock 表示进行中（等 EPOLLOUT 后查 GetSocketError）。
  Result<void> Connect(const sockaddr_in& addr) const;

  // getsockopt(SO_ERROR) 的结果（0 表示无错误）。
  Result<int> GetSocketError() const;

  // 返回发送/接收字节数；EAGAIN 返回 kWouldBlock；Recv 返回 0 表示对端关闭（EOF）。
  Result<std::size_t> Send(const void* data, std::size_t len) const;
  Result<std::size_t> Recv(void* buf, std::size_t len) const;
  // UDP：发送数据报；EAGAIN 返回 kWouldBlock。
  Result<std::size_t> SendTo(const sockaddr_in& peer, const void* data, std::size_t len) const;
  // UDP：接收一个数据报；peer 非空时写入来源地址；无数据返回 kWouldBlock。
  Result<std::size_t> RecvFrom(void* buf, std::size_t len, sockaddr_in* peer = nullptr) const;

  Result<void> ShutdownWrite() const;

  Result<void> SetNonBlocking(bool on) const;
  Result<void> SetReuseAddr(bool on) const;
  Result<void> SetReusePort(bool on) const;
  Result<void> SetNoDelay(bool on) const;

  Result<sockaddr_in> LocalAddr() const;
  Result<sockaddr_in> PeerAddr() const;

 private:
  int fd_ = -1;
};

}  // namespace netio

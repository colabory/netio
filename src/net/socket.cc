#include "netio/net/socket.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace netio {

namespace {

Error FromErrno(int err, const char* detail) {
  if (err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS) {
    return Error{ErrorCode::kWouldBlock, err, detail};
  }
  return MakeSystemError(err, detail);
}

Result<void> SetIntOption(int fd, int level, int optname, int value, const char* detail) {
  if (::setsockopt(fd, level, optname, &value, sizeof(value)) != 0) {
    return FromErrno(errno, detail);
  }
  return Result<void>();
}

}  // namespace

Result<sockaddr_in> ParseIpv4Endpoint(std::string_view host_port) {
  const std::size_t colon = host_port.rfind(':');
  if (colon == std::string_view::npos || colon == 0 || colon + 1 >= host_port.size()) {
    return Error{ErrorCode::kInvalidArgument, 0, "ParseIpv4Endpoint: expected ip:port"};
  }
  const std::string_view ip = host_port.substr(0, colon);
  const std::string_view port_str = host_port.substr(colon + 1);

  std::uint32_t port = 0;
  for (char c : port_str) {
    if (c < '0' || c > '9') {
      return Error{ErrorCode::kInvalidArgument, 0, "ParseIpv4Endpoint: bad port"};
    }
    port = port * 10u + static_cast<std::uint32_t>(c - '0');
    if (port > 65535u) {
      return Error{ErrorCode::kInvalidArgument, 0, "ParseIpv4Endpoint: port out of range"};
    }
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<std::uint16_t>(port));
  const std::string ip_str(ip);  // inet_pton 需要 NUL 结尾
  if (::inet_pton(AF_INET, ip_str.c_str(), &addr.sin_addr) != 1) {
    return Error{ErrorCode::kInvalidArgument, 0, "ParseIpv4Endpoint: bad address"};
  }
  return Result<sockaddr_in>(addr);
}

std::string FormatIpv4Endpoint(const sockaddr_in& addr) {
  char buf[INET_ADDRSTRLEN] = {};
  ::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
  return std::string(buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

Socket::~Socket() {
  Close();
}

Socket::Socket(Socket&& other) noexcept : fd_(other.fd_) {
  other.fd_ = -1;
}

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    Close();
    fd_ = other.fd_;
    other.fd_ = -1;
  }
  return *this;
}

void Socket::Close() noexcept {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

int Socket::Release() noexcept {
  const int fd = fd_;
  fd_ = -1;
  return fd;
}

Result<Socket> Socket::CreateTcp() {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return FromErrno(errno, "socket(AF_INET, SOCK_STREAM)");
  }
  return Socket(fd);
}

Result<Socket> Socket::CreateUdp() {
  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return FromErrno(errno, "socket(AF_INET, SOCK_DGRAM)");
  }
  return Socket(fd);
}

Result<void> Socket::Bind(const sockaddr_in& addr) const {
  if (::bind(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    return FromErrno(errno, "bind");
  }
  return Result<void>();
}

Result<void> Socket::Listen(int backlog) const {
  if (::listen(fd_, backlog) != 0) {
    return FromErrno(errno, "listen");
  }
  return Result<void>();
}

Result<Socket> Socket::Accept(std::string* peer_endpoint) const {
  sockaddr_in peer{};
  socklen_t peer_len = sizeof(peer);
  const int conn =
      ::accept4(fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (conn < 0) {
    return FromErrno(errno, "accept4");
  }
  if (peer_endpoint != nullptr) {
    *peer_endpoint = FormatIpv4Endpoint(peer);
  }
  return Socket(conn);
}

Result<void> Socket::Connect(const sockaddr_in& addr) const {
  if (::connect(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
    return Result<void>();
  }
  const int err = errno;
  if (err == EINPROGRESS) {
    return Error{ErrorCode::kWouldBlock, err, "connect in progress"};
  }
  return FromErrno(err, "connect");
}

Result<int> Socket::GetSocketError() const {
  int err = 0;
  socklen_t len = sizeof(err);
  if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
    return FromErrno(errno, "getsockopt(SO_ERROR)");
  }
  return Result<int>(err);
}

Result<std::size_t> Socket::Send(const void* data, std::size_t len) const {
  const ssize_t n = ::send(fd_, data, len, MSG_NOSIGNAL);
  if (n < 0) {
    return FromErrno(errno, "send");
  }
  return Result<std::size_t>(static_cast<std::size_t>(n));
}

Result<std::size_t> Socket::Recv(void* buf, std::size_t len) const {
  const ssize_t n = ::recv(fd_, buf, len, 0);
  if (n < 0) {
    return FromErrno(errno, "recv");
  }
  return Result<std::size_t>(static_cast<std::size_t>(n));
}

Result<std::size_t> Socket::SendTo(const sockaddr_in& peer, const void* data,
                                   std::size_t len) const {
  const ssize_t n = ::sendto(fd_, data, len, MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&peer),
                             sizeof(peer));
  if (n < 0) {
    return FromErrno(errno, "sendto");
  }
  return Result<std::size_t>(static_cast<std::size_t>(n));
}

Result<std::size_t> Socket::RecvFrom(void* buf, std::size_t len, sockaddr_in* peer) const {
  sockaddr_in src{};
  socklen_t src_len = sizeof(src);
  const ssize_t n = ::recvfrom(fd_, buf, len, 0, reinterpret_cast<sockaddr*>(&src), &src_len);
  if (n < 0) {
    return FromErrno(errno, "recvfrom");
  }
  if (peer != nullptr) {
    *peer = src;
  }
  return Result<std::size_t>(static_cast<std::size_t>(n));
}

Result<void> Socket::ShutdownWrite() const {
  if (::shutdown(fd_, SHUT_WR) != 0) {
    return FromErrno(errno, "shutdown(SHUT_WR)");
  }
  return Result<void>();
}

Result<void> Socket::SetNonBlocking(bool on) const {
  const int flags = ::fcntl(fd_, F_GETFL, 0);
  if (flags < 0) {
    return FromErrno(errno, "fcntl(F_GETFL)");
  }
  const int new_flags = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  if (::fcntl(fd_, F_SETFL, new_flags) < 0) {
    return FromErrno(errno, "fcntl(F_SETFL)");
  }
  return Result<void>();
}

Result<void> Socket::SetReuseAddr(bool on) const {
  return SetIntOption(fd_, SOL_SOCKET, SO_REUSEADDR, on ? 1 : 0, "setsockopt(SO_REUSEADDR)");
}

Result<void> Socket::SetReusePort(bool on) const {
#ifdef SO_REUSEPORT
  return SetIntOption(fd_, SOL_SOCKET, SO_REUSEPORT, on ? 1 : 0, "setsockopt(SO_REUSEPORT)");
#else
  (void)on;
  return Error{ErrorCode::kUnsupported, 0, "SO_REUSEPORT unsupported"};
#endif
}

Result<void> Socket::SetNoDelay(bool on) const {
  return SetIntOption(fd_, IPPROTO_TCP, TCP_NODELAY, on ? 1 : 0, "setsockopt(TCP_NODELAY)");
}

Result<sockaddr_in> Socket::LocalAddr() const {
  sockaddr_in addr{};
  socklen_t len = sizeof(addr);
  if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    return FromErrno(errno, "getsockname");
  }
  return Result<sockaddr_in>(addr);
}

Result<sockaddr_in> Socket::PeerAddr() const {
  sockaddr_in addr{};
  socklen_t len = sizeof(addr);
  if (::getpeername(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    return FromErrno(errno, "getpeername");
  }
  return Result<sockaddr_in>(addr);
}

}  // namespace netio

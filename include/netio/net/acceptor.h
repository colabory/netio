// NetIO public API: netio/net/acceptor.h (T032)
// 监听接入：绑定/监听 IPv4 地址，非阻塞 accept 循环；
// 支持 SO_REUSEADDR / SO_REUSEPORT；fd 耗尽（EMFILE/ENFILE）自动 PauseAccept 并可 Resume。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/net/socket.h"

namespace netio {

class Channel;
class EventLoop;
class MetricsRegistry;
class Counter;

class Acceptor {
 public:
  // 新连接回调：accepted socket 的所有权移交给回调；peer 为对端 "ip:port"。
  using NewConnectionCallback = std::function<void(Socket accepted, const std::string& peer)>;

  Acceptor(EventLoop* loop, std::string listen_addr);
  ~Acceptor();

  Acceptor(const Acceptor&) = delete;
  Acceptor& operator=(const Acceptor&) = delete;

  // 启动前配置（默认 reuse_addr=true, reuse_port=false）。
  void SetReuseAddr(bool on);
  void SetReusePort(bool on);
  void SetBacklog(int backlog);
  // 可选指标接线（T060）：netio_accept_errors_total。
  void SetMetrics(MetricsRegistry* metrics);

  // 解析地址 → 创建 socket → bind/listen → 注册到 loop 开始 accept。
  Result<void> Start(NewConnectionCallback cb);
  void Stop();

  // 暂停 accept（摘除 EPOLLIN）；用于 fd 耗尽或上层限流。
  void PauseAccept();
  void ResumeAccept();

  bool is_listening() const noexcept { return listening_; }
  bool paused() const noexcept { return paused_; }
  // 实际绑定地址（如 "127.0.0.1:43210"）；未启动时返回配置字符串。
  std::string listen_addr() const;
  int fd() const noexcept;
  std::size_t accept_errors() const noexcept { return accept_errors_; }

 private:
  void HandleRead();

  EventLoop* loop_ = nullptr;
  std::string listen_addr_str_;
  std::string bound_addr_;
  Socket socket_;
  std::unique_ptr<Channel> channel_;
  NewConnectionCallback cb_;

  bool reuse_addr_ = true;
  bool reuse_port_ = false;
  int backlog_ = 1024;

  bool listening_ = false;
  bool paused_ = false;
  std::size_t accept_errors_ = 0;

  Counter* accept_errors_metrics_ = nullptr;
};

}  // namespace netio

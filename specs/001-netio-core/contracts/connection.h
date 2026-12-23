// NetIO public contract: transport.h / connection.h
// 实现时落地到 include/netio/net/
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "buffer.h"
#include "error.h"

namespace netio {

class EventLoop;
class Channel;
class Pipeline;
class Session;

enum class ConnectionState : std::uint8_t {
  kInit, kConnecting, kOpen, kHalfClosed, kDraining, kClosed,
};

enum class CloseReason : std::uint8_t {
  kPeerClosed, kLocalClose, kError, kIdleTimeout, kConnectTimeout,
  kSlowClient, kDecodeError, kFrameTooLarge, kBackpressureReject,
  kShutdown, kServerStop, kResourceExhausted,
};

enum class BackpressurePolicy : std::uint8_t {
  kReject,      // 发送返回 Rejected(QueueFull)
  kDropOldest,  // 丢弃最旧未发送数据
  kThrottle,    // 降低读速率（读侧暂停）
  kCloseSlow,   // 启动排空计时，超时断开
};

struct SendResult {
  enum class Status : std::uint8_t {
    kAccepted,   // 已写出或已编码入队且队列未超水位
    kBuffered,   // 已入队，尚未写出（可注册 drain 通知）
    kRejected,   // 队列满/连接关闭/策略拒绝
  };
  Status status = Status::kAccepted;
  Error error{};
};

using ConnectionId = std::uint64_t;

// ---- Transport：传输抽象（TCP/TLS/io_uring 后端实现） ----
class Transport {
 public:
  virtual ~Transport() = default;

  using IoCallback = std::function<void(Result<std::size_t>)>;

  virtual int fd() const noexcept = 0;
  virtual Result<void> Listen(const std::string& addr) = 0;
  virtual Result<void> Connect(const std::string& addr) = 0;

  // 异步读/写；回调在所属 EventLoop 线程执行。
  virtual void Read(Buffer* out, IoCallback cb) = 0;
  virtual void Write(const BufferView* iov, std::size_t iov_count,
                     IoCallback cb) = 0;

  virtual void ShutdownWrite() = 0;   // 发送 FIN
  virtual void Close() = 0;

  virtual std::string PeerAddr() const = 0;
  virtual std::string LocalAddr() const = 0;
};

// ---- Connection：连接运行时对象（线程安全公开方法） ----
class Connection : public std::enable_shared_from_this<Connection> {
 public:
  using OpenCallback = std::function<void(Connection*)>;
  using CloseCallback = std::function<void(Connection*, CloseReason)>;
  using DrainCallback = std::function<void(Connection*)>;

  ~Connection();

  ConnectionId id() const noexcept;
  ConnectionState state() const noexcept;
  EventLoop* loop() const noexcept;
  std::string peer_addr() const;
  std::string local_addr() const;

  // send：任意线程可调用。不阻塞；不抛异常；编码在 loop 线程完成。
  // 若 msg 非空，走 pipeline 的 Encoder；否则直接发送原始字节。
  Result<SendResult> Send(const BufferView& raw_bytes);
  template <typename MessageT>  // 模板仅源码级；热路径零虚调用
  Result<SendResult> SendMessage(std::unique_ptr<MessageT> msg);

  // 任意线程可调用。优雅：排空写队列后关闭；强制：立即 Close。
  void Close();
  void GracefulClose();

  // 管线 / 会话 / 上下文（仅在 loop 线程访问）。
  Pipeline& pipeline() noexcept;
  Session* session() const noexcept;
  void SetSession(std::unique_ptr<Session> session);
  template <typename T>
  T* GetContext() const noexcept;
  template <typename T>
  void SetContext(std::unique_ptr<T> ctx);

  // 写队列当前字节数 / 深度（指标/调试）。
  std::size_t WriteQueueBytes() const noexcept;
  std::size_t WriteQueueDepth() const noexcept;

  // 写队列降到低水位时的回调（仅 loop 线程注册）。
  Result<void> OnDrain(DrainCallback cb);

  // 调试/内部使用：由 ConnectionManager 创建与驱动。
  static std::shared_ptr<Connection> Create(EventLoop* loop,
                                            std::unique_ptr<Transport> tr);
};

// ---- Acceptor / Connector ----
class Acceptor {
 public:
  using NewConnectionCallback =
      std::function<void(std::unique_ptr<Transport>, EventLoop*)>;

  Acceptor(EventLoop* loop, const std::string& listen_addr);
  ~Acceptor();

  Result<void> Start(NewConnectionCallback cb);
  void Stop();
  void PauseAccept();   // fd 耗尽等场景
  void ResumeAccept();
};

class Connector {
 public:
  using ResultCallback = std::function<void(Result<Connection*>)>;

  Connector(EventLoop* loop, const std::string& addr);
  ~Connector();

  void Start(ResultCallback cb, std::chrono::milliseconds timeout);
  void Cancel();
};

}  // namespace netio

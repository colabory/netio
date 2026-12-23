// NetIO public API: netio/net/transport.h (T030)
// 传输抽象：已连接 socket 的非阻塞 IO + 就绪事件回调。
// 所有方法须在所属 EventLoop 线程调用。TCP / TLS 装饰器 / io_uring 实现同一契约。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/memory/buffer_view.h"

namespace netio {

class EventLoop;

class Transport {
 public:
  using IoEventCallback = std::function<void()>;
  static constexpr std::size_t kMaxIov = 64;

  virtual ~Transport() = default;

  virtual int fd() const noexcept = 0;
  virtual EventLoop* loop() const noexcept = 0;

  // 生命周期保护：owner 失效后不再分发就绪事件（由 Connection 绑定自身）。
  virtual void TieOwner(const std::shared_ptr<void>& owner) = 0;

  // 就绪事件回调（在所属 EventLoop 线程调用）。
  virtual void SetReadCallback(IoEventCallback cb) = 0;
  virtual void SetWriteCallback(IoEventCallback cb) = 0;
  virtual void SetErrorCallback(IoEventCallback cb) = 0;
  virtual void SetHangupCallback(IoEventCallback cb) = 0;

  // 关注事件开关：DisableReading 即从 Poller 摘除 EPOLLIN（读侧背压）。
  virtual void EnableReading() = 0;
  virtual void DisableReading() = 0;
  virtual void EnableWriting() = 0;
  virtual void DisableWriting() = 0;

  // 非阻塞读：kWouldBlock = 暂无数据；返回 0 = 对端关闭（EOF）。
  virtual Result<std::size_t> ReadSome(void* buf, std::size_t len) = 0;

  // 聚合写（writev 语义，最多 kMaxIov 个片段）：返回实际写出字节数；
  // kWouldBlock = 发送缓冲已满（调用方等待可写事件）。
  virtual Result<std::size_t> WriteSome(const BufferView* iov, std::size_t iov_count) = 0;

  // 可选（T092）：零拷贝文件发送（如 Linux sendfile）。从 *offset 起至多 len 字节；
  // 成功返回写出字节数并推进 *offset；kWouldBlock = 发送缓冲满。默认实现返回 kUnsupported。
  // 注意：Linux sendfile 无 MSG_NOSIGNAL —— 对端可能提前关闭时调用方应忽略 SIGPIPE。
  virtual Result<std::size_t> SendFile(int file_fd, std::int64_t* offset, std::size_t len) {
    (void)file_fd;
    (void)offset;
    (void)len;
    return Error{ErrorCode::kUnsupported, 0, "SendFile not supported by transport"};
  }

  // 发送 FIN（半关闭写方向）。
  virtual Result<void> ShutdownWrite() = 0;
  // 从 Poller 注销并关闭 fd（幂等）。
  virtual void Close() = 0;

  // 端点字符串（"ip:port"）；不可用时返回空串。
  virtual std::string PeerAddr() const = 0;
  virtual std::string LocalAddr() const = 0;
};

}  // namespace netio

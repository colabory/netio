// NetIO public API: netio/sdk/connection_handle.h (T211)
// 连接的安全句柄：持有 Connection 弱引用，可跨线程 / 跨回调长期保存，用于服务端主动推送、
// 延迟回复（RequestContext::ReplyAsync）与连接关闭。
// 线程约定：
//  - Post/Send/Close 线程安全：内部投递到连接所属 loop 线程执行；连接已关闭/销毁或投递失败返回
//  false。
//  - 生命周期警示：调用本句柄的工作线程 / 定时器必须在 NetServer::GracefulShutdown 完成前停止或排空
//    （关闭完成后 loop 与 EventLoop 被销毁，之后调用属于使用错误）。
#pragma once

#include <functional>
#include <memory>

#include "netio/net/connection.h"
#include "netio/protocol/codec.h"

namespace netio {

class ConnectionHandle {
 public:
  ConnectionHandle() = default;
  // 由连接 shared_ptr 构造（如 conn->shared_from_this()）。
  explicit ConnectionHandle(const std::shared_ptr<Connection>& conn);

  // 底层连接对象仍存活（未被销毁）。
  bool valid() const noexcept { return !weak_.expired(); }
  ConnectionId id() const noexcept { return id_; }

  // 在连接所属 loop 线程执行 fn(Connection&)；连接已关闭/销毁或投递队列满返回 false。
  bool Post(std::function<void(Connection&)> fn) const;
  // 在连接所属 loop 线程经 Pipeline 编码并发送消息（SendMessage）。
  bool Send(MessagePtr msg) const;
  // 在连接所属 loop 线程发起优雅关闭（排空写队列后关闭）。
  bool Close() const;

 private:
  std::weak_ptr<Connection> weak_;
  ConnectionId id_ = 0;
};

}  // namespace netio

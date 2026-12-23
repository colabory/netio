#include "netio/sdk/connection_handle.h"

#include <utility>

#include "netio/core/event_loop.h"
#include "netio/sdk/net_server.h"

namespace netio {

ConnectionHandle::ConnectionHandle(const std::shared_ptr<Connection>& conn) {
  if (conn != nullptr) {
    weak_ = conn;
    id_ = conn->id();
  }
}

bool ConnectionHandle::Post(std::function<void(Connection&)> fn) const {
  if (!fn) {
    return false;
  }
  auto conn = weak_.lock();
  if (conn == nullptr || conn->state() == ConnectionState::kClosed) {
    return false;
  }
  // EventLoop::Post 接收 std::function（要求可拷贝），move-only 状态经 shared_ptr 转移。
  auto fn_holder = std::make_shared<std::function<void(Connection&)>>(std::move(fn));
  const auto posted = conn->loop()->Post([conn, fn_holder] {
    if (conn->state() == ConnectionState::kClosed) {
      return;
    }
    (*fn_holder)(*conn);
  });
  return posted.ok();
}

bool ConnectionHandle::Send(MessagePtr msg) const {
  if (msg == nullptr) {
    return false;
  }
  auto conn = weak_.lock();
  if (conn == nullptr || conn->state() == ConnectionState::kClosed) {
    return false;
  }
  auto msg_holder = std::make_shared<MessagePtr>(std::move(msg));
  const auto posted = conn->loop()->Post([conn, msg_holder] {
    if (conn->state() == ConnectionState::kClosed) {
      return;
    }
    const Error e = SendMessage(conn.get(), std::move(*msg_holder));
    (void)e;
  });
  return posted.ok();
}

bool ConnectionHandle::Close() const {
  auto conn = weak_.lock();
  if (conn == nullptr) {
    return false;
  }
  conn->GracefulClose();
  return true;
}

}  // namespace netio

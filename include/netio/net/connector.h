// NetIO public API: netio/net/connector.h (T033)
// 非阻塞连接器：connect → 等待可写 → 检查 SO_ERROR；支持超时与取消。
// 必须在本 EventLoop 线程调用；结果回调经由 loop Post 异步投递（不在 Start 内重入）。
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/core/timer.h"
#include "netio/net/socket.h"

namespace netio {

class Channel;
class EventLoop;

class Connector {
 public:
  using ResultCallback = std::function<void(Result<Socket>)>;

  Connector(EventLoop* loop, std::string addr);
  ~Connector();

  Connector(const Connector&) = delete;
  Connector& operator=(const Connector&) = delete;

  // 开始连接。回调恰好调用一次（除非 Cancel）：成功返回已连接的 Socket，失败返回 Error。
  // timeout <= 0 表示不设超时。
  void Start(ResultCallback cb, std::chrono::milliseconds timeout = std::chrono::milliseconds(0));
  // 取消进行中的连接：清理资源，不调用回调。
  void Cancel();

  bool in_progress() const noexcept { return state_ == State::kConnecting; }
  const std::string& addr() const noexcept { return addr_; }

 private:
  enum class State : std::uint8_t { kIdle, kConnecting };

  void HandleWritable();
  void HandleError();
  void HandleTimeout();
  void Finish(Result<Socket> result);
  void Cleanup();

  EventLoop* loop_ = nullptr;
  std::string addr_;
  State state_ = State::kIdle;
  Socket socket_;
  std::unique_ptr<Channel> channel_;
  TimerId timer_id_ = kInvalidTimerId;
  ResultCallback cb_;
};

}  // namespace netio

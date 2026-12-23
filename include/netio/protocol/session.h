// NetIO public API: netio/protocol/session.h (T047)
// 应用层会话：请求-响应关联（有界 pending + 超时）、空闲超时、心跳。
// 仅在所属 EventLoop 线程使用（非线程安全）。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>

#include "netio/base/error.h"
#include "netio/core/timer.h"
#include "netio/protocol/codec.h"

namespace netio {

class EventLoop;

class Session {
 public:
  // 响应回调：成功给出响应消息；超时返回 kTimeout；连接关闭返回对应错误码。
  using ResponseCallback = std::function<void(Result<MessagePtr>)>;
  // 发送器：上层负责把请求消息编码并发送（可把 request_id 写入协议载荷）；
  // 返回错误表示发送失败（Request 会立即返回该错误且不登记 pending）。
  using Sender = std::function<Error(std::uint64_t request_id, const Message& msg)>;

  static constexpr std::size_t kDefaultMaxPending = 1024;

  Session(EventLoop* loop, Sender sender, std::size_t max_pending = kDefaultMaxPending);
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // 发起请求：调用 sender → 登记 pending（带超时定时器）。
  // 失败条件：空回调/空消息 → kInvalidArgument；重复 id → kInvalidState；
  // pending 已满 → kResourceExhausted；sender 错误原样返回。
  Error Request(std::uint64_t request_id, MessagePtr msg, std::chrono::milliseconds timeout,
                ResponseCallback cb);

  // 收到对端响应：匹配 pending → 取消超时 → 回调(Ok(msg))（恰好一次）。
  // 未知 id 返回 kInvalidArgument（回调不触发）。
  Error HandleResponse(std::uint64_t request_id, MessagePtr msg);

  // 流式请求（T2xx）：登记 pending 时附带终态判定谓词 is_final（入参为响应消息）。
  // 配合 HandleResponseOrChunk 使用：非终态响应保留 pending 并逐块回调；终态/超时/断开
  // 与普通请求一致恰好结束一次。timeout 为整个流的总超时（>0 生效，块到达不重置）。
  using FinalPredicate = std::function<bool(const Message&)>;
  Error RequestStream(std::uint64_t request_id, MessagePtr msg, std::chrono::milliseconds timeout,
                      FinalPredicate is_final, ResponseCallback cb);

  // 响应/分块投递（T2xx）：pending 登记了终态谓词且 is_final(msg)==false 时，保留 pending
  // 并回调 cb(Ok(msg))；否则等价 HandleResponse（结束 pending 并回调）。
  Error HandleResponseOrChunk(std::uint64_t request_id, MessagePtr msg);

  // 主动取消某个 pending（不调用回调）。
  bool Cancel(std::uint64_t request_id);

  // 连接关闭/失败：所有 pending 以给定错误码回调并清空。
  void FailAll(ErrorCode code);

  std::size_t pending_count() const noexcept { return pending_.size(); }
  bool IsPending(std::uint64_t request_id) const;

  // ---- 空闲 / 心跳（可选） ----
  // 空闲超时：距最后一次活动（Touch / Request / HandleResponse）超过 timeout 触发 on_idle；
  // timeout <= 0 关闭。触发后不自动重排（等下一次 Touch 重新计时）。
  void SetIdleTimeout(std::chrono::milliseconds timeout, std::function<void()> on_idle);
  // 心跳：每 interval 触发一次 on_heartbeat；interval <= 0 关闭。
  void SetHeartbeatInterval(std::chrono::milliseconds interval, std::function<void()> on_heartbeat);
  // 记录活动：重置空闲计时。
  void Touch();

 private:
  void OnRequestTimeout(std::uint64_t request_id);
  void ResetIdleTimer();

  EventLoop* loop_ = nullptr;
  Sender sender_;
  std::size_t max_pending_ = kDefaultMaxPending;

  struct PendingEntry {
    ResponseCallback cb;
    FinalPredicate is_final;  // 仅流式请求非空
    TimerId timer_id = kInvalidTimerId;
  };
  Error RegisterPending(std::uint64_t request_id, MessagePtr msg, std::chrono::milliseconds timeout,
                        FinalPredicate is_final, ResponseCallback cb);
  std::unordered_map<std::uint64_t, PendingEntry> pending_;

  std::chrono::milliseconds idle_timeout_{0};
  std::function<void()> on_idle_;
  TimerId idle_timer_id_ = kInvalidTimerId;
  TimerId heartbeat_timer_id_ = kInvalidTimerId;
};

}  // namespace netio

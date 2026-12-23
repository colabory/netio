// NetIO public API: netio/net/connection.h (T034–T037)
// 连接运行时对象：显式状态机、有界写队列与背压、读侧暂停、连接级定时器。
// 线程约定：Send/Close/GracefulClose 可从任意线程调用；其余方法仅在所属 EventLoop 线程。
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/core/timer.h"
#include "netio/memory/buffer_view.h"
#include "netio/net/transport.h"
#include "netio/net/write_queue.h"
#include "netio/obs/trace.h"

namespace netio {

class EventLoop;
class MetricsRegistry;
class Counter;
class Gauge;

enum class ConnectionState : std::uint8_t {
  kInit,
  kConnecting,
  kOpen,
  kHalfClosed,
  kDraining,
  kClosed,
};

enum class CloseReason : std::uint8_t {
  kPeerClosed,
  kLocalClose,
  kError,
  kIdleTimeout,
  kConnectTimeout,
  kSlowClient,
  kDecodeError,
  kFrameTooLarge,
  kBackpressureReject,
  kShutdown,
  kServerStop,
  kResourceExhausted,
};

struct SendResult {
  enum class Status : std::uint8_t {
    kAccepted,  // 已入队且队列已写空（或已直接写出）
    kBuffered,  // 已入队，尚未写出（或跨线程投递已受理）
    kRejected,  // 未入队：队列满 / 连接已关闭 / 投递队列满
  };
  Status status = Status::kAccepted;
  Error error{};
};

using ConnectionId = std::uint64_t;

class Connection : public std::enable_shared_from_this<Connection> {
 public:
  using ReadCallback = std::function<void(Connection*, BufferView)>;
  using CloseCallback = std::function<void(Connection*, CloseReason)>;
  using DrainCallback = std::function<void(Connection*)>;

  struct Options {
    WriteQueue::Options write_queue{};
    std::chrono::milliseconds close_slow_timeout{5000};  // kCloseSlow 策略的排空时限
    std::chrono::milliseconds idle_timeout{0};           // 0 = 不启用空闲超时
    // 读回调执行器（T055，可选）：空 = 在 loop 线程内联执行（默认，最低延迟）；
    // 非空 = 读到的每个数据块被拷贝后交给执行器，返回 false 表示拒绝
    //        （以 CloseReason::kResourceExhausted 关闭连接）。
    // 典型组合：Strand::Post（同 loop 串行、让出式）或 ThreadPool::Submit（并行，回调可能跨线程；
    // 进入执行器后不可再修改回调，回调内需自行保证业务状态同步）。
    std::function<bool(std::function<void()>)> read_executor;
    // 指标注册表（T060，可选，非拥有；生命周期须长于 Connection）。
    // 非空时接线：connections_current/opened/closed{reason}、bytes_read/written、
    // write_queue_bytes/depth、backpressure_events{policy}、slow_client_events。
    MetricsRegistry* metrics = nullptr;
  };

  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // 控制块：接管已连接 Transport 的所有权；绑定 Channel 生命周期保护；进入 kOpen 并开始读。
  static std::shared_ptr<Connection> Create(EventLoop* loop, std::unique_ptr<Transport> transport);
  static std::shared_ptr<Connection> Create(EventLoop* loop, std::unique_ptr<Transport> transport,
                                            const Options& options);

  ConnectionId id() const noexcept { return id_; }
  ConnectionState state() const noexcept { return state_.load(std::memory_order_acquire); }
  EventLoop* loop() const noexcept { return loop_; }
  // 连接级追踪上下文（T062）：Create 时生成；读回调执行期间经 TraceScope 注入为线程当前上下文。
  const TraceContext& trace_context() const noexcept { return trace_; }
  std::string peer_addr() const;
  std::string local_addr() const;

  // ---- 线程安全 ----
  // 发送原始字节：loop 线程内直接入队并尝试写出；跨线程拷贝数据后投递到 loop
  // （返回 kBuffered；若 loop 投递队列满返回 kRejected(kQueueFull)）。
  // 跨线程投递后在 loop 侧遇到写队列满（Reject 策略）时，以 CloseReason::kBackpressureReject
  // 关闭连接。
  Result<SendResult> Send(const BufferView& raw_bytes);

  // 立即关闭（幂等）。on_close(CloseReason::kLocalClose) 恰好触发一次。
  void Close();
  // 以指定原因立即关闭（线程安全；如消息收齐超时用 kIdleTimeout）。on_close(reason) 恰好一次。
  void CloseWithReason(CloseReason reason);
  // 优雅关闭：停止读 → 排空写队列 → ShutdownWrite → 关闭（on_close(kLocalClose)）。
  void GracefulClose();

  // ---- 仅 loop 线程 ----
  void PauseReading();  // 摘除 EPOLLIN（读侧背压）
  void ResumeReading();

  std::size_t WriteQueueBytes() const noexcept { return write_queue_.bytes(); }
  std::size_t WriteQueueDepth() const noexcept { return write_queue_.depth(); }

  void SetReadCallback(ReadCallback cb);
  void SetCloseCallback(CloseCallback cb);
  void SetDrainCallback(DrainCallback cb);  // 写队列从高水位完全排空时触发

  template <typename T>
  void SetContext(std::shared_ptr<T> ctx) {
    context_ = std::move(ctx);
  }
  template <typename T>
  T* GetContext() const {
    return static_cast<T*>(context_.get());
  }
  // 业务上下文槽位（T211）：与框架内部槽位（NetServer 占用存放 Pipeline）隔离。
  // 应用可挂载任意类型的每连接状态（如会话数据）；访问约定同 GetContext（loop 线程，
  // 或由业务自行保证跨线程安全）。NetServer::Builder::OnConnect 是推荐初始化时机。
  template <typename T>
  void SetUserContext(std::shared_ptr<T> ctx) {
    user_context_ = std::move(ctx);
  }
  template <typename T>
  T* GetUserContext() const {
    return static_cast<T*>(user_context_.get());
  }

 private:
  Connection(EventLoop* loop, std::unique_ptr<Transport> transport, const Options& options);

  void HandleRead();        // 读事件：循环读取直到 kWouldBlock（含读侧背压暂停）
  void HandlePeerClosed();  // 挂断/EOF
  void Flush();             // 写队列 → transport（kWouldBlock 时监听可写事件）
  SendResult SendOnLoop(const char* data, std::size_t len);
  void CloseOnLoop(CloseReason reason);
  void GracefulCloseOnLoop();
  void OnWriteQueueHighWatermark();
  void OnWriteQueueDrained();
  void ResetIdleTimer();
  void CancelTimers() noexcept;
  bool IsClosed() const noexcept {
    return state_.load(std::memory_order_acquire) == ConnectionState::kClosed;
  }

  EventLoop* loop_ = nullptr;
  std::unique_ptr<Transport> transport_;
  ConnectionId id_ = 0;
  std::atomic<ConnectionState> state_{ConnectionState::kInit};
  WriteQueue write_queue_;
  Options options_;

  ReadCallback read_cb_;
  CloseCallback close_cb_;
  DrainCallback drain_cb_;
  std::shared_ptr<void> context_;
  std::shared_ptr<void> user_context_;
  TraceContext trace_{};

  TimerId idle_timer_ = kInvalidTimerId;
  TimerId slow_timer_ = kInvalidTimerId;
  bool paused_reading_ = false;
  bool throttled_ = false;
  bool high_watermark_ = false;

  // 指标句柄（T060）：仅当 Options::metrics 非空时有效。
  MetricsRegistry* metrics_ = nullptr;
  Counter* m_opened_ = nullptr;
  Counter* m_bytes_read_ = nullptr;
  Counter* m_bytes_written_ = nullptr;
  Gauge* m_current_ = nullptr;
  Gauge* m_wq_bytes_ = nullptr;
  Gauge* m_wq_depth_ = nullptr;
  static constexpr std::size_t kCloseReasonCount = 12;
  std::array<Counter*, kCloseReasonCount> m_closed_{};
  static constexpr std::size_t kPolicyCount = 4;
  std::array<Counter*, kPolicyCount> m_backpressure_{};
};

}  // namespace netio

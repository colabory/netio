#include "netio/net/connection.h"

#include <utility>

#include "netio/core/event_loop.h"
#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

namespace {

ConnectionId NextConnectionIdSeed() {
  return static_cast<ConnectionId>(SteadyClock::now().time_since_epoch().count()) | 1u;
}

std::atomic<ConnectionId>& ConnectionIdCounter() {
  static std::atomic<ConnectionId> counter{NextConnectionIdSeed()};
  return counter;
}

const char* ReasonLabel(CloseReason reason) noexcept {
  switch (reason) {
    case CloseReason::kPeerClosed:
      return "peer_closed";
    case CloseReason::kLocalClose:
      return "local_close";
    case CloseReason::kError:
      return "error";
    case CloseReason::kIdleTimeout:
      return "idle_timeout";
    case CloseReason::kConnectTimeout:
      return "connect_timeout";
    case CloseReason::kSlowClient:
      return "slow_client";
    case CloseReason::kDecodeError:
      return "decode_error";
    case CloseReason::kFrameTooLarge:
      return "frame_too_large";
    case CloseReason::kBackpressureReject:
      return "backpressure_reject";
    case CloseReason::kShutdown:
      return "shutdown";
    case CloseReason::kServerStop:
      return "server_stop";
    case CloseReason::kResourceExhausted:
      return "resource_exhausted";
  }
  return "unknown";
}

const char* PolicyLabel(BackpressurePolicy policy) noexcept {
  switch (policy) {
    case BackpressurePolicy::kReject:
      return "reject";
    case BackpressurePolicy::kDropOldest:
      return "drop_oldest";
    case BackpressurePolicy::kThrottle:
      return "throttle";
    case BackpressurePolicy::kCloseSlow:
      return "close_slow";
  }
  return "unknown";
}

}  // namespace

Connection::Connection(EventLoop* loop, std::unique_ptr<Transport> transport,
                       const Options& options)
    : loop_(loop),
      transport_(std::move(transport)),
      id_(ConnectionIdCounter().fetch_add(1, std::memory_order_relaxed)),
      write_queue_(options.write_queue),
      options_(options) {}

Connection::~Connection() {
  if (transport_) {
    transport_->Close();
  }
}

std::shared_ptr<Connection> Connection::Create(EventLoop* loop,
                                               std::unique_ptr<Transport> transport) {
  return Create(loop, std::move(transport), Options{});
}

std::shared_ptr<Connection> Connection::Create(EventLoop* loop,
                                               std::unique_ptr<Transport> transport,
                                               const Options& options) {
  if (loop == nullptr || transport == nullptr) {
    return nullptr;
  }
  std::shared_ptr<Connection> conn(new Connection(loop, std::move(transport), options));
  // Channel 生命周期保护：回调分发期间持有 Connection 强引用；Connection 销毁后不再分发。
  conn->transport_->TieOwner(conn);
  Connection* const raw = conn.get();
  conn->transport_->SetReadCallback([raw] { raw->HandleRead(); });
  conn->transport_->SetWriteCallback([raw] { raw->Flush(); });
  conn->transport_->SetErrorCallback([raw] { raw->CloseOnLoop(CloseReason::kError); });
  conn->transport_->SetHangupCallback([raw] { raw->HandlePeerClosed(); });
  conn->state_.store(ConnectionState::kOpen, std::memory_order_release);
  conn->trace_ = NewTrace();  // 追踪注入点：连接打开（T062）
  conn->ResetIdleTimer();
  // 指标接线（T060）
  if (options.metrics != nullptr) {
    MetricsRegistry& reg = *options.metrics;
    conn->metrics_ = &reg;
    conn->m_opened_ = reg.RegisterCounter(metrics::kConnectionsOpenedTotal);
    conn->m_bytes_read_ = reg.RegisterCounter(metrics::kBytesReadTotal);
    conn->m_bytes_written_ = reg.RegisterCounter(metrics::kBytesWrittenTotal);
    conn->m_current_ = reg.RegisterGauge(metrics::kConnectionsCurrent);
    conn->m_wq_bytes_ = reg.RegisterGauge(metrics::kWriteQueueBytes);
    conn->m_wq_depth_ = reg.RegisterGauge(metrics::kWriteQueueDepth);
    conn->m_opened_->Inc();
    conn->m_current_->Add(1);
  }
  conn->transport_->EnableReading();
  return conn;
}

std::string Connection::peer_addr() const {
  return transport_ ? transport_->PeerAddr() : std::string();
}

std::string Connection::local_addr() const {
  return transport_ ? transport_->LocalAddr() : std::string();
}

void Connection::SetReadCallback(ReadCallback cb) {
  read_cb_ = std::move(cb);
}
void Connection::SetCloseCallback(CloseCallback cb) {
  close_cb_ = std::move(cb);
}
void Connection::SetDrainCallback(DrainCallback cb) {
  drain_cb_ = std::move(cb);
}

// ---------------------------------------------------------------------------
// 发送
// ---------------------------------------------------------------------------

Result<SendResult> Connection::Send(const BufferView& raw_bytes) {
  if (loop_->InLoopThread()) {
    return Result<SendResult>(SendOnLoop(raw_bytes.data(), raw_bytes.size()));
  }
  // 跨线程：拷贝后投递（BufferView 指向调用方内存，不可跨线程持有）。
  const ConnectionState st = state_.load(std::memory_order_acquire);
  if (st != ConnectionState::kOpen && st != ConnectionState::kHalfClosed) {
    return Result<SendResult>(
        SendResult{SendResult::Status::kRejected,
                   Error{ErrorCode::kConnectionClosed, 0, "Connection not open"}});
  }
  std::string copy(raw_bytes.data(), raw_bytes.size());
  auto self = shared_from_this();
  const auto posted = loop_->Post([self, data = std::move(copy)]() mutable {
    const SendResult sr = self->SendOnLoop(data.data(), data.size());
    if (sr.status == SendResult::Status::kRejected && sr.error.code == ErrorCode::kQueueFull) {
      // 跨线程调用无法同步收到拒绝：按背压策略关闭慢连接。
      self->CloseOnLoop(CloseReason::kBackpressureReject);
    }
  });
  if (!posted.ok()) {
    return Result<SendResult>(SendResult{SendResult::Status::kRejected, posted.error()});
  }
  return Result<SendResult>(SendResult{SendResult::Status::kBuffered, Error{}});
}

SendResult Connection::SendOnLoop(const char* data, std::size_t len) {
  const ConnectionState st = state_.load(std::memory_order_acquire);
  if (st != ConnectionState::kOpen && st != ConnectionState::kHalfClosed) {
    return SendResult{SendResult::Status::kRejected,
                      Error{ErrorCode::kConnectionClosed, 0, "Connection not open"}};
  }
  const WriteQueue::PushResult pr = write_queue_.Push(data, len);
  if (pr == WriteQueue::PushResult::kRejected) {
    if (metrics_ != nullptr) {
      const std::size_t pidx = static_cast<std::size_t>(write_queue_.options().policy);
      if (pidx < kPolicyCount) {
        if (m_backpressure_[pidx] == nullptr) {
          m_backpressure_[pidx] =
              metrics_->RegisterCounter(metrics::kBackpressureEventsTotal,
                                        {{"policy", PolicyLabel(write_queue_.options().policy)}});
        }
        m_backpressure_[pidx]->Inc();
      }
    }
    return SendResult{SendResult::Status::kRejected,
                      Error{ErrorCode::kQueueFull, 0, "write queue full"}};
  }
  if (!high_watermark_ && write_queue_.bytes() >= write_queue_.options().high_watermark) {
    high_watermark_ = true;
    OnWriteQueueHighWatermark();
  }
  if (m_wq_bytes_ != nullptr) {
    m_wq_bytes_->Set(static_cast<std::int64_t>(write_queue_.bytes()));
    m_wq_depth_->Set(static_cast<std::int64_t>(write_queue_.depth()));
  }
  ResetIdleTimer();
  Flush();
  if (IsClosed()) {
    return SendResult{SendResult::Status::kRejected,
                      Error{ErrorCode::kConnectionClosed, 0, "connection closed during send"}};
  }
  if (write_queue_.empty()) {
    return SendResult{SendResult::Status::kAccepted, Error{}};
  }
  return SendResult{SendResult::Status::kBuffered, Error{}};
}

void Connection::Flush() {
  if (IsClosed()) {
    return;
  }
  while (!write_queue_.empty()) {
    BufferView iov[Transport::kMaxIov];
    const std::size_t n = write_queue_.PeekIov(iov, Transport::kMaxIov);
    if (n == 0) {
      break;
    }
    const auto r = transport_->WriteSome(iov, n);
    if (!r.ok()) {
      if (r.error().code == ErrorCode::kWouldBlock) {
        transport_->EnableWriting();  // 等可写事件再刷
        break;
      }
      CloseOnLoop(CloseReason::kError);
      return;
    }
    if (r.value() == 0) {
      transport_->EnableWriting();
      break;
    }
    if (m_bytes_written_ != nullptr) {
      m_bytes_written_->Inc(r.value());
    }
    write_queue_.Consume(r.value());
    if (m_wq_bytes_ != nullptr) {
      m_wq_bytes_->Set(static_cast<std::int64_t>(write_queue_.bytes()));
      m_wq_depth_->Set(static_cast<std::int64_t>(write_queue_.depth()));
    }
  }

  if (write_queue_.empty()) {
    transport_->DisableWriting();
    OnWriteQueueDrained();
    if (state_.load(std::memory_order_acquire) == ConnectionState::kDraining) {
      const auto shutdown_result = transport_->ShutdownWrite();
      (void)shutdown_result;
      CloseOnLoop(CloseReason::kLocalClose);
    }
  } else if (state_.load(std::memory_order_acquire) == ConnectionState::kDraining) {
    transport_->EnableWriting();
  }
}

void Connection::OnWriteQueueHighWatermark() {
  const WriteQueue::Options& wq = write_queue_.options();
  if (metrics_ != nullptr) {
    const std::size_t pidx = static_cast<std::size_t>(wq.policy);
    if (pidx < kPolicyCount) {
      if (m_backpressure_[pidx] == nullptr) {
        m_backpressure_[pidx] = metrics_->RegisterCounter(metrics::kBackpressureEventsTotal,
                                                          {{"policy", PolicyLabel(wq.policy)}});
      }
      m_backpressure_[pidx]->Inc();
    }
  }
  if (wq.policy == BackpressurePolicy::kCloseSlow && slow_timer_ == kInvalidTimerId) {
    const auto r = loop_->ScheduleTimer(
        std::chrono::duration_cast<Duration>(options_.close_slow_timeout), [this] {
          slow_timer_ = kInvalidTimerId;
          if (IsClosed()) {
            return;
          }
          if (write_queue_.bytes() >= write_queue_.options().high_watermark) {
            CloseOnLoop(CloseReason::kSlowClient);
          }
        });
    if (r.ok()) {
      slow_timer_ = r.value();
    }
  }
  if (wq.policy == BackpressurePolicy::kThrottle) {
    throttled_ = true;
    transport_->DisableReading();
  }
}

void Connection::OnWriteQueueDrained() {
  const bool was_high = high_watermark_;
  high_watermark_ = false;
  if (slow_timer_ != kInvalidTimerId) {
    loop_->CancelTimer(slow_timer_);
    slow_timer_ = kInvalidTimerId;
  }
  if (throttled_) {
    throttled_ = false;
    if (!paused_reading_ && state_.load(std::memory_order_acquire) == ConnectionState::kOpen) {
      transport_->EnableReading();
    }
  }
  if (was_high && drain_cb_) {
    drain_cb_(this);
  }
}

// ---------------------------------------------------------------------------
// 读
// ---------------------------------------------------------------------------

void Connection::HandleRead() {
  if (IsClosed()) {
    return;
  }
  char buf[64 * 1024];
  while (!IsClosed()) {
    if (paused_reading_ || throttled_) {
      transport_->DisableReading();
      return;
    }
    const auto r = transport_->ReadSome(buf, sizeof(buf));
    if (!r.ok()) {
      if (r.error().code == ErrorCode::kWouldBlock) {
        return;
      }
      CloseOnLoop(CloseReason::kError);
      return;
    }
    if (r.value() == 0) {
      HandlePeerClosed();
      return;
    }
    ResetIdleTimer();
    if (m_bytes_read_ != nullptr) {
      m_bytes_read_->Inc(r.value());
    }
    if (!read_cb_) {
      continue;
    }
    if (options_.read_executor) {
      // 读回调交给执行器：数据块拷贝为自有存储（栈缓冲不能跨调用存活）。
      auto data = std::make_shared<std::string>(buf, r.value());
      auto self = shared_from_this();
      const TraceContext trace = trace_;
      const bool accepted = options_.read_executor([self, data, trace] {
        if (self->IsClosed()) {
          return;
        }
        if (self->read_cb_) {
          TraceScope scope(trace);  // 追踪注入点：消息入站（T062）
          self->read_cb_(self.get(), BufferView(data->data(), data->size()));
        }
      });
      if (!accepted) {
        CloseOnLoop(CloseReason::kResourceExhausted);
        return;
      }
    } else {
      TraceScope scope(trace_);  // 追踪注入点：消息入站（T062）
      read_cb_(this, BufferView(buf, r.value()));
    }
  }
}

void Connection::HandlePeerClosed() {
  if (IsClosed()) {
    return;
  }
  CloseOnLoop(CloseReason::kPeerClosed);
}

void Connection::PauseReading() {
  paused_reading_ = true;
  if (transport_) {
    transport_->DisableReading();
  }
}

void Connection::ResumeReading() {
  if (!paused_reading_) {
    return;
  }
  paused_reading_ = false;
  if (!throttled_ && state_.load(std::memory_order_acquire) == ConnectionState::kOpen) {
    transport_->EnableReading();
  }
}

// ---------------------------------------------------------------------------
// 关闭与定时器
// ---------------------------------------------------------------------------

void Connection::Close() {
  CloseWithReason(CloseReason::kLocalClose);
}

void Connection::CloseWithReason(CloseReason reason) {
  if (loop_->InLoopThread()) {
    CloseOnLoop(reason);
    return;
  }
  auto self = shared_from_this();
  const auto r = loop_->Post([self, reason] { self->CloseOnLoop(reason); });
  (void)r;
}

void Connection::GracefulClose() {
  if (loop_->InLoopThread()) {
    GracefulCloseOnLoop();
    return;
  }
  auto self = shared_from_this();
  const auto r = loop_->Post([self] { self->GracefulCloseOnLoop(); });
  (void)r;
}

void Connection::GracefulCloseOnLoop() {
  const ConnectionState st = state_.load(std::memory_order_acquire);
  if (st == ConnectionState::kClosed) {
    return;
  }
  if (st != ConnectionState::kOpen) {
    CloseOnLoop(CloseReason::kLocalClose);
    return;
  }
  state_.store(ConnectionState::kDraining, std::memory_order_release);
  paused_reading_ = true;
  transport_->DisableReading();
  if (write_queue_.empty()) {
    const auto shutdown_result = transport_->ShutdownWrite();
    (void)shutdown_result;
    CloseOnLoop(CloseReason::kLocalClose);
  } else {
    Flush();  // 排空后由 Flush 完成 ShutdownWrite + Close
  }
}

void Connection::CloseOnLoop(CloseReason reason) {
  if (IsClosed()) {
    return;
  }
  state_.store(ConnectionState::kClosed, std::memory_order_release);
  CancelTimers();
  if (transport_) {
    transport_->Close();
  }
  if (metrics_ != nullptr) {
    if (m_current_ != nullptr) {
      m_current_->Add(-1);
    }
    if (m_wq_bytes_ != nullptr) {
      m_wq_bytes_->Set(0);
      m_wq_depth_->Set(0);
    }
    const std::size_t ridx = static_cast<std::size_t>(reason);
    if (ridx < kCloseReasonCount) {
      if (m_closed_[ridx] == nullptr) {
        m_closed_[ridx] = metrics_->RegisterCounter(metrics::kConnectionsClosedTotal,
                                                    {{"reason", ReasonLabel(reason)}});
      }
      m_closed_[ridx]->Inc();
    }
    if (reason == CloseReason::kSlowClient) {
      Counter* slow = metrics_->RegisterCounter(metrics::kSlowClientEventsTotal);
      slow->Inc();
    }
    if (reason == CloseReason::kError || reason == CloseReason::kDecodeError ||
        reason == CloseReason::kFrameTooLarge) {
      const char* code_label = "system_error";
      if (reason == CloseReason::kDecodeError) {
        code_label = "decode_error";
      } else if (reason == CloseReason::kFrameTooLarge) {
        code_label = "frame_too_large";
      }
      Counter* const ec = metrics_->RegisterCounter(metrics::kErrorsTotal, {{"code", code_label}});
      ec->Inc();
    }
  }
  write_queue_.Clear();
  paused_reading_ = false;
  throttled_ = false;
  high_watermark_ = false;
  CloseCallback cb = std::move(close_cb_);
  close_cb_ = nullptr;
  if (cb) {
    TraceScope scope(trace_);  // 追踪注入点：连接关闭（T062）
    cb(this, reason);
  }
}

void Connection::ResetIdleTimer() {
  if (options_.idle_timeout <= std::chrono::milliseconds::zero() || IsClosed()) {
    return;
  }
  if (idle_timer_ != kInvalidTimerId) {
    loop_->CancelTimer(idle_timer_);
    idle_timer_ = kInvalidTimerId;
  }
  const auto r =
      loop_->ScheduleTimer(std::chrono::duration_cast<Duration>(options_.idle_timeout), [this] {
        idle_timer_ = kInvalidTimerId;
        CloseOnLoop(CloseReason::kIdleTimeout);
      });
  if (r.ok()) {
    idle_timer_ = r.value();
  }
}

void Connection::CancelTimers() noexcept {
  if (idle_timer_ != kInvalidTimerId) {
    loop_->CancelTimer(idle_timer_);
    idle_timer_ = kInvalidTimerId;
  }
  if (slow_timer_ != kInvalidTimerId) {
    loop_->CancelTimer(slow_timer_);
    slow_timer_ = kInvalidTimerId;
  }
}

}  // namespace netio

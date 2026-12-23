#include "netio/sdk/udp_server.h"

#include <cstring>
#include <future>
#include <utility>

#include "netio/core/event_loop.h"
#include "netio/core/event_loop_group.h"
#include "netio/memory/buffer.h"
#include "netio/protocol/codec.h"

namespace netio {

namespace {

// T2xx（BufferPool 接入 UDP 载荷）：<= Buffer::kInlineSize 走 BufferMessage 内联区（零堆分配），
// 更大数据报经 BufferPool 取块；仅在池分配失败时回退为 ByteMessage（std::string）。
MessagePtr MakeDatagramMessage(BufferView data) {
  Buffer buffer;
  if (!data.empty()) {
    const auto r = buffer.Reserve(data.size());
    if (!r.ok()) {
      return std::make_unique<ByteMessage>(std::string(data.data(), data.size()));
    }
    std::memcpy(buffer.WriteBegin(), data.data(), data.size());
    buffer.Commit(data.size());
  }
  return std::make_unique<BufferMessage>(std::move(buffer));
}

}  // namespace

// ---------------------------------------------------------------------------
// UdpServer
// ---------------------------------------------------------------------------

UdpServer::UdpServer(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics)
    : loop_(loop), bind_addr_(std::move(bind_addr)), metrics_(metrics) {}

UdpServer::~UdpServer() {
  Stop();
}

Result<void> UdpServer::Start(AppHandler handler) {
  if (endpoint_ != nullptr && endpoint_->is_running()) {
    return Error{ErrorCode::kInvalidState, 0, "UdpServer already started"};
  }
  handler_ = std::move(handler);
  endpoint_ = std::make_unique<UdpEndpoint>(loop_, bind_addr_, metrics_);
  auto r = endpoint_->Start([this](const sockaddr_in& peer, BufferView data) {
    if (!handler_) {
      return;
    }
    RequestContext ctx = RequestContext::MakeForDatagram(endpoint_.get(), peer);
    const Error e = handler_(ctx, MakeDatagramMessage(data));
    (void)e;  // 处理器错误：数据报场景无连接可关，忽略（可观测性由业务自行记录）
  });
  if (!r.ok()) {
    endpoint_.reset();
    handler_ = nullptr;
    return r.error();
  }
  return Result<void>();
}

void UdpServer::Stop() {
  if (endpoint_ != nullptr) {
    endpoint_->Stop();
  }
}

bool UdpServer::is_running() const noexcept {
  return endpoint_ != nullptr && endpoint_->is_running();
}

std::string UdpServer::local_addr() const {
  return endpoint_ != nullptr ? endpoint_->local_addr() : bind_addr_;
}

Result<std::size_t> UdpServer::SendTo(const sockaddr_in& peer, const BufferView& data) {
  if (endpoint_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "UdpServer not started"};
  }
  return endpoint_->SendTo(peer, data);
}

std::size_t UdpServer::datagrams_received() const noexcept {
  return endpoint_ != nullptr ? endpoint_->datagrams_received() : 0;
}

// ---------------------------------------------------------------------------
// UdpServerGroup
// ---------------------------------------------------------------------------

UdpServerGroup::UdpServerGroup(std::string bind_addr, std::size_t io_threads,
                               MetricsRegistry* metrics)
    : bind_addr_(std::move(bind_addr)),
      io_threads_(io_threads == 0 ? 1 : io_threads),
      metrics_(metrics) {}

UdpServerGroup::~UdpServerGroup() {
  Stop();
}

void UdpServerGroup::Dispatch(UdpEndpoint* ep, const sockaddr_in& peer, BufferView data) {
  if (!handler_) {
    return;
  }
  RequestContext ctx = RequestContext::MakeForDatagram(ep, peer);
  const Error e = handler_(ctx, MakeDatagramMessage(data));
  (void)e;
}

Result<void> UdpServerGroup::Start(AppHandler handler) {
  if (running_) {
    return Error{ErrorCode::kInvalidState, 0, "UdpServerGroup already started"};
  }
  const auto parsed = ParseIpv4Endpoint(bind_addr_);
  if (!parsed.ok()) {
    return parsed.error();
  }
  handler_ = std::move(handler);
  group_ = std::make_unique<EventLoopGroup>(io_threads_, metrics_);
  group_->Start();
  endpoints_.clear();
  endpoints_.resize(group_->size());

  // 第一个 loop：绑定配置地址（端口 0 → 取实际地址）
  std::promise<Result<void>> first_p;
  std::promise<std::string> bound_p;
  EventLoop* const loop0 = group_->LoopAt(0);
  UdpServerGroup* const self = this;
  const auto posted0 = loop0->Post([self, loop0, &first_p, &bound_p] {
    auto ep = std::make_unique<UdpEndpoint>(loop0, self->bind_addr_, self->metrics_);
    ep->SetReusePort(self->io_threads_ > 1);
    UdpEndpoint* const raw = ep.get();
    const Result<void> r = ep->Start(
        [self, raw](const sockaddr_in& peer, BufferView data) { self->Dispatch(raw, peer, data); });
    bound_p.set_value(ep->local_addr());
    self->endpoints_[0] = std::move(ep);
    first_p.set_value(r);
  });
  if (!posted0.ok()) {
    first_p.set_value(posted0.error());
    bound_p.set_value(bind_addr_);
  }
  bound_addr_ = bound_p.get_future().get();
  const Result<void> first_r = first_p.get_future().get();
  if (!first_r.ok()) {
    group_->Stop();
    group_->Join();
    group_.reset();
    endpoints_.clear();
    handler_ = nullptr;
    return first_r.error();
  }

  // 其余 loop：复用实际绑定地址 + SO_REUSEPORT
  for (std::size_t i = 1; i < group_->size(); ++i) {
    EventLoop* const loop = group_->LoopAt(i);
    std::promise<Result<void>> result_p;
    const auto posted = loop->Post([self, loop, i, &result_p] {
      auto ep = std::make_unique<UdpEndpoint>(loop, self->bound_addr_, self->metrics_);
      ep->SetReusePort(true);
      UdpEndpoint* const raw = ep.get();
      const Result<void> r = ep->Start([self, raw](const sockaddr_in& peer, BufferView data) {
        self->Dispatch(raw, peer, data);
      });
      self->endpoints_[i] = std::move(ep);
      result_p.set_value(r);
    });
    if (!posted.ok()) {
      result_p.set_value(posted.error());
    }
    const Result<void> r = result_p.get_future().get();
    if (!r.ok()) {
      Stop();
      bound_addr_.clear();
      return r.error();
    }
  }
  running_ = true;
  return Result<void>();
}

void UdpServerGroup::Stop() {
  if (group_ == nullptr) {
    running_ = false;
    return;
  }
  for (std::size_t i = 0; i < endpoints_.size() && i < group_->size(); ++i) {
    EventLoop* const loop = group_->LoopAt(i);
    UdpEndpoint* const ep = endpoints_[i].get();
    std::promise<void> done;
    const auto posted = loop->Post([ep, &done] {
      if (ep != nullptr) {
        ep->Stop();
      }
      done.set_value();
    });
    if (posted.ok()) {
      done.get_future().wait();
    }
  }
  group_->Stop();
  group_->Join();
  endpoints_.clear();
  group_.reset();
  running_ = false;
  handler_ = nullptr;
}

bool UdpServerGroup::is_running() const noexcept {
  return running_;
}

std::string UdpServerGroup::local_addr() const {
  return bound_addr_.empty() ? bind_addr_ : bound_addr_;
}

std::size_t UdpServerGroup::loop_count() const noexcept {
  return group_ != nullptr ? group_->size() : 0;
}

std::size_t UdpServerGroup::datagrams_received() const noexcept {
  std::size_t total = 0;
  for (const auto& ep : endpoints_) {
    if (ep != nullptr) {
      total += ep->datagrams_received();
    }
  }
  return total;
}

}  // namespace netio

#include "netio/net/udp_endpoint.h"

#include <algorithm>
#include <cerrno>
#include <utility>

#include "netio/core/channel.h"
#include "netio/core/event_loop.h"
#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

UdpEndpoint::UdpEndpoint(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics)
    : UdpEndpoint(loop, std::move(bind_addr), metrics, Options()) {}

UdpEndpoint::UdpEndpoint(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics,
                         Options options)
    : loop_(loop), bind_addr_cfg_(std::move(bind_addr)), opt_(options) {
  if (opt_.batch_size == 0) {
    opt_.batch_size = 1;
  }
  if (opt_.datagram_slot_size == 0) {
    opt_.datagram_slot_size = kMaxDatagramSize;
  }
  if (metrics != nullptr) {
    m_received_ = metrics->RegisterCounter(metrics::kUdpDatagramsReceivedTotal);
    m_sent_ = metrics->RegisterCounter(metrics::kUdpDatagramsSentTotal);
    m_dropped_ = metrics->RegisterCounter(metrics::kUdpDatagramsDroppedTotal);
  }
}

UdpEndpoint::~UdpEndpoint() {
  Stop();
}

Result<void> UdpEndpoint::Start(RecvCallback cb) {
  if (running_) {
    return Error{ErrorCode::kInvalidState, 0, "UdpEndpoint already started"};
  }
  if (loop_ == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "UdpEndpoint null loop"};
  }
  const auto parsed = ParseIpv4Endpoint(bind_addr_cfg_);
  if (!parsed.ok()) {
    return parsed.error();
  }
  auto sock = Socket::CreateUdp();
  if (!sock.ok()) {
    return sock.error();
  }
  Socket& s = sock.value();
  if (const auto r = s.SetReuseAddr(true); !r.ok()) {
    return r.error();
  }
  if (reuse_port_) {
    if (const auto r = s.SetReusePort(true); !r.ok()) {
      return r.error();
    }
  }
  if (const auto r = s.Bind(parsed.value()); !r.ok()) {
    return r.error();
  }
  const auto local = s.LocalAddr();
  if (local.ok()) {
    bound_addr_ = FormatIpv4Endpoint(local.value());
  }
  socket_ = std::move(s);
  cb_ = std::move(cb);
  // 批量接收预分配区（arena = batch_size × datagram_slot_size；msghdr/iovec 一次性建立）。
  arena_.assign(opt_.batch_size * opt_.datagram_slot_size, '\0');
  iov_.resize(opt_.batch_size);
  msgs_.assign(opt_.batch_size, mmsghdr{});
  peers_.assign(opt_.batch_size, sockaddr_in{});
  for (std::size_t i = 0; i < opt_.batch_size; ++i) {
    iov_[i].iov_base = arena_.data() + i * opt_.datagram_slot_size;
    iov_[i].iov_len = opt_.datagram_slot_size;
    msgs_[i].msg_hdr.msg_iov = &iov_[i];
    msgs_[i].msg_hdr.msg_iovlen = 1;
    msgs_[i].msg_hdr.msg_name = &peers_[i];
  }
  channel_ = std::make_unique<Channel>(loop_, socket_.fd());
  channel_->SetReadCallback([this] { HandleRead(); });
  channel_->EnableReading();
  running_ = true;
  return Result<void>();
}

void UdpEndpoint::Stop() {
  if (channel_) {
    channel_->Remove();
    channel_.reset();
  }
  socket_.Close();
  running_ = false;
  cb_ = nullptr;
  bound_addr_.clear();
}

std::string UdpEndpoint::local_addr() const {
  return bound_addr_.empty() ? bind_addr_cfg_ : bound_addr_;
}

Result<std::size_t> UdpEndpoint::SendTo(const sockaddr_in& peer, const void* data,
                                        std::size_t len) {
  if (!running_) {
    return Error{ErrorCode::kInvalidState, 0, "UdpEndpoint not running"};
  }
  if (data == nullptr && len > 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "UdpEndpoint::SendTo null data"};
  }
  const auto r = socket_.SendTo(peer, data, len);
  if (r.ok() && m_sent_ != nullptr) {
    m_sent_->Inc();
  }
  return r;
}

Result<std::size_t> UdpEndpoint::SendTo(const sockaddr_in& peer, const BufferView& data) {
  return SendTo(peer, data.data(), data.size());
}

Result<std::size_t> UdpEndpoint::SendBatch(const sockaddr_in* peers, const BufferView* data,
                                           std::size_t count) {
  if (!running_) {
    return Error{ErrorCode::kInvalidState, 0, "UdpEndpoint not running"};
  }
  if (count == 0) {
    return Result<std::size_t>(0);
  }
  if (peers == nullptr || data == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "UdpEndpoint::SendBatch null input"};
  }
#if defined(__linux__)
  std::size_t sent_total = 0;
  std::size_t offset = 0;
  constexpr std::size_t kChunk = 64;  // 栈上批量窗口
  while (offset < count) {
    const std::size_t chunk = std::min<std::size_t>(count - offset, kChunk);
    mmsghdr msgs[kChunk] = {};
    iovec iov[kChunk] = {};
    for (std::size_t i = 0; i < chunk; ++i) {
      iov[i].iov_base = const_cast<char*>(data[offset + i].data());
      iov[i].iov_len = data[offset + i].size();
      msgs[i].msg_hdr.msg_iov = &iov[i];
      msgs[i].msg_hdr.msg_iovlen = 1;
      msgs[i].msg_hdr.msg_name = const_cast<sockaddr_in*>(&peers[offset + i]);
      msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
    }
    const int n = ::sendmmsg(socket_.fd(), msgs, static_cast<unsigned int>(chunk), MSG_NOSIGNAL);
    if (n < 0) {
      if (sent_total == 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          return Error{ErrorCode::kWouldBlock, errno, "sendmmsg"};
        }
        return MakeSystemError(errno, "sendmmsg");
      }
      break;  // 已部分发送：返回实际条数
    }
    if (n > 0) {
      sent_total += static_cast<std::size_t>(n);
      if (m_sent_ != nullptr) {
        m_sent_->Inc(static_cast<std::uint64_t>(n));
      }
    }
    if (static_cast<std::size_t>(n) < chunk) {
      break;  // 本轮未全部发出（发送缓冲满）→ 返回已发条数
    }
    offset += chunk;
  }
  return Result<std::size_t>(sent_total);
#else
  std::size_t sent_total = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const auto r = SendTo(peers[i], data[i].data(), data[i].size());
    if (!r.ok()) {
      if (sent_total == 0) {
        return r.error();
      }
      break;
    }
    ++sent_total;
  }
  return Result<std::size_t>(sent_total);
#endif
}

void UdpEndpoint::HandleRead() {
  if (!running_) {
    return;
  }
  const auto slot_size = opt_.datagram_slot_size;
#if defined(__linux__)
  // T218：recvmmsg 批量接收（每轮最多 batch_size 条），循环直至 EAGAIN。
  for (;;) {
    for (std::size_t i = 0; i < opt_.batch_size; ++i) {
      msgs_[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
      msgs_[i].msg_hdr.msg_flags = 0;
      msgs_[i].msg_hdr.msg_controllen = 0;
      iov_[i].iov_len = slot_size;
    }
    const int n = ::recvmmsg(socket_.fd(), msgs_.data(), static_cast<unsigned int>(opt_.batch_size),
                             MSG_DONTWAIT, nullptr);
    if (n < 0) {
      // EAGAIN：已读空；其它错误（EINTR/EMSGSIZE/ECONNREFUSED 等）也停止本轮读取。
      break;
    }
    if (n == 0) {
      break;
    }
    for (int i = 0; i < n; ++i) {
      const auto idx = static_cast<std::size_t>(i);
      if ((msgs_[idx].msg_hdr.msg_flags & MSG_TRUNC) != 0) {
        // 数据报大于槽位：内核截断并标记 MSG_TRUNC → 丢弃并计数（T218 截断检测）。
        datagrams_dropped_.fetch_add(1, std::memory_order_relaxed);
        if (m_dropped_ != nullptr) {
          m_dropped_->Inc();
        }
        continue;
      }
      datagrams_received_.fetch_add(1, std::memory_order_relaxed);
      if (m_received_ != nullptr) {
        m_received_->Inc();
      }
      if (cb_) {
        const BufferView view(static_cast<const char*>(iov_[idx].iov_base),
                              static_cast<std::size_t>(msgs_[idx].msg_len));
        cb_(peers_[idx], view);
      } else {
        datagrams_dropped_.fetch_add(1, std::memory_order_relaxed);
        if (m_dropped_ != nullptr) {
          m_dropped_->Inc();
        }
      }
    }
  }
#else
  char buf[kMaxDatagramSize];
  for (;;) {
    sockaddr_in peer{};
    const auto r = socket_.RecvFrom(buf, sizeof(buf), &peer);
    if (!r.ok()) {
      break;
    }
    datagrams_received_.fetch_add(1, std::memory_order_relaxed);
    if (m_received_ != nullptr) {
      m_received_->Inc();
    }
    if (cb_) {
      cb_(peer, BufferView(buf, r.value()));
    } else {
      datagrams_dropped_.fetch_add(1, std::memory_order_relaxed);
      if (m_dropped_ != nullptr) {
        m_dropped_->Inc();
      }
    }
  }
#endif
}

}  // namespace netio

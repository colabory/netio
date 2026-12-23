// NetIO public API: netio/net/udp_endpoint.h (T201)
// UDP 数据报端点（低层）：绑定 "ip:port"，可读事件驱动循环 recvfrom 到 kWouldBlock，逐包回调。
// 线程约定：Start/Stop/SendTo 仅在所属 EventLoop 线程调用；统一 Handler 包装见
// sdk/netio/sdk/udp_server.h。 边界：无重传/拥塞控制；无 multicast/broadcast 专用 API；IPv4
// 最大载荷 65507 字节，超过会被内核截断。
#pragma once

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "netio/base/error.h"
#include "netio/memory/buffer_view.h"
#include "netio/net/socket.h"

namespace netio {

class EventLoop;
class Channel;
class MetricsRegistry;
class Counter;

class UdpEndpoint {
 public:
  // 每个数据报回调一次；data 仅在回调期间有效（回调返回后即失效）。
  using RecvCallback = std::function<void(const sockaddr_in& peer, BufferView data)>;
  static constexpr std::size_t kMaxDatagramSize = 65535;

  // T218：批量接收参数（Linux recvmmsg）。slot_size 为单数据报槽位上限：超过该值的
  // 数据报会被标记截断（MSG_TRUNC）并按 dropped 计数丢弃。arena 大小 = batch_size * slot_size，
  // 在 Start() 时一次性分配（默认 8 × 64KiB）。
  struct Options {
    std::size_t batch_size = 8;
    std::size_t datagram_slot_size = kMaxDatagramSize;
  };

  // metrics 非空时接线：netio_udp_datagrams_received_total / _sent_total / _dropped_total。
  UdpEndpoint(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics = nullptr);
  UdpEndpoint(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics, Options options);
  ~UdpEndpoint();
  UdpEndpoint(const UdpEndpoint&) = delete;
  UdpEndpoint& operator=(const UdpEndpoint&) = delete;

  // 多 loop 共享同一端口时启用（SO_REUSEPORT）；须在 Start 前调用。
  void SetReusePort(bool on) { reuse_port_ = on; }

  Result<void> Start(RecvCallback cb);  // 重复 Start → kInvalidState；无效地址 → kInvalidArgument
  void Stop();

  bool is_running() const noexcept { return running_; }
  // 实际绑定地址（运行中为 系统分配后的 "ip:port"；停止后回退为配置值）。
  std::string local_addr() const;

  Result<std::size_t> SendTo(const sockaddr_in& peer, const void* data, std::size_t len);
  Result<std::size_t> SendTo(const sockaddr_in& peer, const BufferView& data);
  // 批量发送（T226，Linux sendmmsg）：一次系统调用链发送至多 count 个数据报
  // （peers[i] 对应 data[i]）。返回实际发送条数（0..count；部分发送时需调用方重试剩余项）。
  Result<std::size_t> SendBatch(const sockaddr_in* peers, const BufferView* data,
                                std::size_t count);

  std::size_t datagrams_received() const noexcept {
    return datagrams_received_.load(std::memory_order_relaxed);
  }
  std::size_t datagrams_dropped() const noexcept {
    return datagrams_dropped_.load(std::memory_order_relaxed);
  }

 private:
  void HandleRead();

  EventLoop* loop_ = nullptr;
  std::string bind_addr_cfg_;
  std::string bound_addr_;
  bool reuse_port_ = false;
  Options opt_;
  // 批量接收预分配区（Start 时按 options 一次性建立，避免热路径分配）
  std::string arena_;
  std::vector<iovec> iov_;
  std::vector<mmsghdr> msgs_;
  std::vector<sockaddr_in> peers_;
  Socket socket_;
  std::unique_ptr<Channel> channel_;
  RecvCallback cb_;
  bool running_ = false;
  std::atomic<std::size_t> datagrams_received_{0};
  std::atomic<std::size_t> datagrams_dropped_{0};
  Counter* m_received_ = nullptr;
  Counter* m_sent_ = nullptr;
  Counter* m_dropped_ = nullptr;
};

}  // namespace netio

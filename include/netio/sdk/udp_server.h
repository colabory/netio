// NetIO public API: netio/sdk/udp_server.h (T201/T208)
// 统一 Handler 风格的 UDP 服务端：
//   - UdpServer：单 loop（调用方持有 EventLoop；Start/Stop/SendTo 须在 loop 线程调用）。
//   - UdpServerGroup：自有 N 个 loop 线程 + SO_REUSEPORT 分发（多核扩展；handler
//   并发调用，须线程安全）。
// 每个数据报包装为 BufferMessage（载荷由 Buffer 承载：<=256B 内联零堆分配，更大经 BufferPool）
// 交给 AppHandler（ctx.protocol()=="udp"、ctx.has_peer()==true、ctx.peer() 为来源地址）；
// ctx.Reply 接受 ByteMessage 或 BufferMessage，自动发回对端。
#pragma once

#include <netinet/in.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "netio/base/error.h"
#include "netio/memory/buffer_view.h"
#include "netio/net/udp_endpoint.h"
#include "netio/sdk/app_handler.h"

namespace netio {

class EventLoop;
class EventLoopGroup;
class MetricsRegistry;

class UdpServer {
 public:
  // 需在 loop 线程调用 Start/Stop/SendTo；loop 生命周期须长于 UdpServer。
  // metrics 非空时接线 UDP 指标（netio_udp_datagrams_*）。
  UdpServer(EventLoop* loop, std::string bind_addr, MetricsRegistry* metrics = nullptr);
  ~UdpServer();
  UdpServer(const UdpServer&) = delete;
  UdpServer& operator=(const UdpServer&) = delete;

  Result<void> Start(AppHandler handler);
  void Stop();

  bool is_running() const noexcept;
  std::string local_addr() const;  // 运行中为实际绑定地址

  Result<std::size_t> SendTo(const sockaddr_in& peer, const BufferView& data);
  std::size_t datagrams_received() const noexcept;

 private:
  EventLoop* loop_ = nullptr;
  std::string bind_addr_;
  MetricsRegistry* metrics_ = nullptr;
  std::unique_ptr<UdpEndpoint> endpoint_;
  AppHandler handler_;
};

// 多 loop UDP 服务端组：每个 loop 一个 SO_REUSEPORT UdpEndpoint，内核按 4 元组哈希分发。
// 线程约定：Start/Stop 可从任意线程调用；handler 在多个 loop 线程上并发执行（须线程安全）；
// InLoop 语义与 UdpServer 相同（RequestContext::Reply 回调线程内可用）。
class UdpServerGroup {
 public:
  // io_threads == 0 按 1 处理。metrics 非空时传给 EventLoopGroup 与各端点。
  UdpServerGroup(std::string bind_addr, std::size_t io_threads = 0,
                 MetricsRegistry* metrics = nullptr);
  ~UdpServerGroup();  // Stop()
  UdpServerGroup(const UdpServerGroup&) = delete;
  UdpServerGroup& operator=(const UdpServerGroup&) = delete;

  // 启动内部 loop 线程并绑定（端口 0 时由第一个端点确定实际端口，其余复用）。
  Result<void> Start(AppHandler handler);
  // 停止所有端点并停止/回收内部 loop 线程（阻塞直至线程退出）。
  void Stop();

  bool is_running() const noexcept;
  std::string local_addr() const;  // 运行中为实际绑定地址；否则配置地址
  std::size_t loop_count() const noexcept;
  std::size_t datagrams_received() const noexcept;  // 各端点计数之和（近似）

 private:
  void Dispatch(UdpEndpoint* ep, const sockaddr_in& peer, BufferView data);

  std::string bind_addr_;
  std::size_t io_threads_ = 1;
  MetricsRegistry* metrics_ = nullptr;
  std::unique_ptr<EventLoopGroup> group_;
  std::vector<std::unique_ptr<UdpEndpoint>> endpoints_;
  AppHandler handler_;
  bool running_ = false;
  std::string bound_addr_;
};

}  // namespace netio

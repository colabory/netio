// NetIO public API: netio/sdk/net_server.h (T080)
// 面向二次开发者的服务端门面：Builder → Start → Wait/GracefulShutdown。
// 组合：EventLoopGroup（每 loop 一个 SO_REUSEPORT Acceptor）+ Connection + Pipeline + 指标 + 信号。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "netio/base/config.h"
#include "netio/base/error.h"
#include "netio/net/connection.h"
#include "netio/net/socket.h"
#include "netio/net/transport.h"
#include "netio/net/write_queue.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/codec.h"
#include "netio/protocol/pipeline.h"
#include "netio/sdk/app_handler.h"

namespace netio {

class EventLoop;

struct ServerOptions {
  std::string listen_addr = "0.0.0.0:9000";
  std::size_t io_threads = 0;  // 0 = min(4, max(1, cores/2))
  std::size_t max_connections = 200000;
  std::string protocol = "length_field";  // ProtocolRegistry 名称
  BackpressurePolicy bp_policy = BackpressurePolicy::kReject;
  std::size_t write_high_watermark = 1u << 20;
  std::size_t write_low_watermark = 256u << 10;
  std::chrono::milliseconds idle_timeout{0};
  std::chrono::milliseconds drain_timeout{5000};
  // 半条消息收齐超时（T206，慢速攻击防护）：从收到一条消息的首字节起，若超时内未收齐
  // 完整消息（HTTP 请求 / WebSocket 握手或帧 / LengthField 帧）则以 kIdleTimeout 关闭连接。
  // 0 = 关闭（默认）。
  std::chrono::milliseconds message_timeout{0};
  // 优雅关闭时的协议层关闭握手等待时间（T223，如 WebSocket：发送 Close 1001 后等待对端
  // Close/EOF；超时后强制关闭）。0 = 不等待（立即 GracefulClose）。
  std::chrono::milliseconds close_handshake_timeout{500};
  bool enable_metrics = true;
  bool install_signal_handlers = true;  // SIGINT/SIGTERM → GracefulShutdown
  // 传输工厂（可选）：为空 = TcpTransport；TLS 等装饰器在接入连接时注入：
  //   [ctx](EventLoop* loop, Socket s) { return TlsTransport::Create(ctx,
  //       std::make_unique<TcpTransport>(loop, std::move(s)), true); }
  std::function<std::unique_ptr<Transport>(EventLoop* loop, Socket accepted)> transport_factory;
};

class NetServer {
 public:
  // 帧处理器：Pipeline 解码 + 入站中间件之后调用；用 SendMessage() 编码并回复。
  using FrameHandler = std::function<Error(Connection*, MessagePtr)>;
  using CodecFactory = std::function<std::unique_ptr<Codec>()>;
  using TransportFactoryFn = std::function<std::unique_ptr<Transport>(EventLoop*, Socket)>;
  // 新连接回调（T211）：accept 完成、连接就绪后在其所属 loop 线程调用一次；
  // 推荐在此用 conn.SetUserContext<T>(...) 挂载每连接业务状态。
  using ConnectCallback = std::function<void(Connection&)>;

  class Builder {
   public:
    explicit Builder(ServerOptions opt = ServerOptions());
    // 从 Config 应用键值（T083）：server.listen/io_threads/max_connections/protocol/
    // install_signal_handlers、connection.write_high_watermark/write_low_watermark/
    // backpressure_policy/idle_timeout_ms、shutdown.drain_timeout_ms、obs.metrics_enabled。
    // 仅覆盖存在的键；未出现的键保持当前值。
    Builder& ApplyConfig(const Config& cfg);
    Builder& Listen(std::string addr);
    Builder& IoThreads(std::size_t n);
    Builder& MaxConnections(std::size_t n);
    Builder& Protocol(std::string name);
    Builder& SetCodecFactory(CodecFactory factory);  // 优先于 Protocol
    Builder& Backpressure(BackpressurePolicy policy, std::size_t high_watermark,
                          std::size_t low_watermark);
    Builder& IdleTimeout(std::chrono::milliseconds t);
    // 半条消息收齐超时（HTTP slowloris / WebSocket 握手超时防护）；0 = 关闭。
    Builder& MessageTimeout(std::chrono::milliseconds t);
    // 协议层关闭握手等待时间（WebSocket 等；0 = 不等待）。
    Builder& CloseHandshakeTimeout(std::chrono::milliseconds t);
    Builder& DrainTimeout(std::chrono::milliseconds t);
    Builder& Metrics(bool enabled);
    Builder& SignalHandlers(bool enabled);
    Builder& AddMiddleware(std::shared_ptr<Middleware> mw);
    Builder& OnMessage(FrameHandler handler);
    // 统一应用处理器（推荐入口）：TCP/TLS/HTTP/WebSocket/RPC 同一签名。
    // 协议控制帧自动处理：WebSocket 升级握手自动回复 101（业务只收到 WsMessage）；
    // HTTP 响应的 keep-alive/关闭由 RequestContext::Reply 自动收尾。与 OnMessage
    // 二选一（后设生效）。
    Builder& On(AppHandler handler);
    // 传输工厂（可选）：为空 = TcpTransport；TLS 工厂示例见 docs/protocols.md。
    Builder& TransportFactory(TransportFactoryFn factory);
    Builder& OnClose(Connection::CloseCallback cb);
    // 新连接回调（loop 线程）：初始化每连接业务上下文（conn.SetUserContext<T>）。
    Builder& OnConnect(ConnectCallback cb);
    std::unique_ptr<NetServer> Build();

   private:
    ServerOptions opt_;
    FrameHandler handler_;
    AppHandler app_handler_;
    Connection::CloseCallback on_close_;
    ConnectCallback on_connect_;
    std::vector<std::shared_ptr<Middleware>> middlewares_;
    CodecFactory codec_factory_;
  };

  ~NetServer();
  NetServer(const NetServer&) = delete;
  NetServer& operator=(const NetServer&) = delete;

  // 在当前线程阻塞 SIGINT/SIGTERM（POSIX），使其后创建的线程全部继承阻塞掩码。
  // 使用信号优雅关闭（install_signal_handlers）且程序自己在 NetServer::Start() 之前创建了
  // 其他线程（如 ThreadPool / Strand）时，必须在创建它们之前先调用本函数；否则这些线程
  // 未阻塞 SIGTERM，进程级 SIGTERM 可能被它们按默认处置直接终止（不触发优雅关闭）。
  // NetServer::Start() 会自动对调用线程执行同样的阻塞。
  static void BlockSignalMaskInCurrentThread();

  // 绑定监听、启动 IO 线程组（每 loop 一个 SO_REUSEPORT acceptor）。
  Result<void> Start();
  // 阻塞直到 GracefulShutdown 完成（信号或外部线程触发）。
  void Wait();
  // 停止 accept → 所有连接 GracefulClose → 等待排空（drain_timeout，超时强关）→ 停止 loop 线程。
  // 幂等；不可与信号线程并发二次调用。
  Result<void> GracefulShutdown();

  bool running() const noexcept;
  // 实际监听地址（配置端口为 0 时为系统分配的地址）。
  std::string listen_addr() const;
  std::size_t connection_count() const noexcept;
  // 指标注册表（enable_metrics=false 时为 nullptr；生命周期同 NetServer）。
  MetricsRegistry* metrics() noexcept;
  // 合并内置指标（metrics()->ExportPrometheus()）与插件导出器（PluginRegistry::CollectExports()）
  // 的 Prometheus 文本，供 /metrics 端点直接响应（T065）。
  std::string RenderMetrics() const;

 private:
  friend class Builder;
  NetServer(ServerOptions opt, FrameHandler handler, Connection::CloseCallback on_close,
            ConnectCallback on_connect, std::vector<std::shared_ptr<Middleware>> middlewares,
            CodecFactory codec_factory);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 通过连接的 Pipeline 编码并发送消息（供 FrameHandler/中间件使用）。
// 连接未绑定 Pipeline 时返回 kInvalidState；编码/发送失败返回对应错误。
Error SendMessage(Connection* conn, MessagePtr msg);

}  // namespace netio

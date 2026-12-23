// NetIO public contract: net_server.h / net_client.h / typed_codec.h
// 面向二次开发者的 SDK facade（源码集成）。
// 实现时落地到 include/netio/sdk/
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "connection.h"
#include "codec.h"
#include "event_loop.h"

namespace netio {

struct ServerOptions {
  std::string listen_addr = "0.0.0.0:9000";
  std::size_t io_threads = 0;              // 0 = min(4, cores/2)
  std::size_t business_threads = 0;        // 0 = cores
  std::size_t max_connections = 200000;
  std::string protocol = "length_field";
  BackpressurePolicy bp_policy = BackpressurePolicy::kReject;
  std::size_t write_high_watermark = 1u << 20;
  std::size_t write_low_watermark = 256u << 10;
  std::size_t read_high_watermark = 256u << 10;
  std::chrono::milliseconds idle_timeout{0};
  std::chrono::milliseconds drain_timeout{5000};
  bool enable_metrics = true;
  bool install_signal_handlers = true;
};

class NetServer {
 public:
  class Builder {
   public:
    explicit Builder(ServerOptions opt = {});
    Builder& Listen(std::string addr);
    Builder& IoThreads(std::size_t n);
    Builder& BusinessThreads(std::size_t n);
    Builder& MaxConnections(std::size_t n);
    Builder& Protocol(std::string name);
    Builder& Backpressure(BackpressurePolicy policy,
                          std::size_t high_watermark,
                          std::size_t low_watermark);
    Builder& IdleTimeout(std::chrono::milliseconds t);
    Builder& DrainTimeout(std::chrono::milliseconds t);
    Builder& Metrics(bool enabled);
    Builder& AddMiddleware(std::shared_ptr<Middleware> mw);
    Builder& SetCodec(std::unique_ptr<Codec> codec);  // 覆盖 Protocol 选择
    Builder& OnMessage(std::function<Error(Connection*, MessagePtr)> handler);
    Builder& OnOpen(Connection::OpenCallback cb);
    Builder& OnClose(Connection::CloseCallback cb);
    Builder& Config(const class Config& cfg);   // Config 见 base/config.h

    std::unique_ptr<NetServer> Build();
  };

  ~NetServer();

  Result<void> Start();                      // 绑定监听、启动 IO 线程
  void Wait();                               // 阻塞直到 Shutdown
  Result<void> GracefulShutdown();           // 停止 accept → 排空 → 关闭
  bool running() const noexcept;
  class MetricsRegistry* metrics();          // 指标注册表访问（只读句柄）
  std::size_t connection_count() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  friend class Builder;
};

class NetClient {
 public:
  struct Options {
    std::string addr;
    std::chrono::milliseconds connect_timeout{3000};
    std::chrono::milliseconds reconnect_min_backoff{200};
    std::chrono::milliseconds reconnect_max_backoff{30000};
    int max_reconnect_attempts = -1;         // -1 = 无限
    std::chrono::milliseconds heartbeat_interval{0};
    std::string protocol = "length_field";
  };

  explicit NetClient(Options opt);
  ~NetClient();

  Result<void> Connect();
  void Disconnect();
  Result<SendResult> Send(const BufferView& bytes);
  template <typename MessageT>
  Result<SendResult> SendMessage(std::unique_ptr<MessageT> msg);

  // 回调式请求-响应（可配超时）；协程适配层在 sdk/coroutine 提供 co_await 版本。
  using ResponseCallback = std::function<void(Result<MessagePtr>)>;
  Error Request(MessagePtr msg, ResponseCallback cb,
                std::chrono::milliseconds timeout);

  void OnConnected(std::function<void()> cb);
  void OnDisconnected(std::function<void(CloseReason)> cb);
  void OnMessage(std::function<void(MessagePtr)> cb);
  bool connected() const noexcept;
};

// ---- 模板适配：源码集成，不跨 ABI ----
template <typename T>
struct TypedCodec {
  static_assert(std::is_base_of_v<Message, T>, "T must derive Message");
  // 用户特化：
  //   static MessagePtr Decode(BufferView& bytes);   // 返回空表示需要更多数据
  //   static void Encode(const T& msg, Buffer* out);
  // 实现由用户提供；框架提供示例与测试夹具。
};

}  // namespace netio

// NetIO public API: netio/sdk/net_client.h (T078/T079)
// 客户端门面：自有后台 EventLoop 线程；连接 + 指数退避重连 + Pipeline 编解码收发。
// 回调在客户端 loop 线程执行；回调内不要同步等待（不要在回调内 join/阻塞）。
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "netio/base/error.h"
#include "netio/net/connection.h"
#include "netio/net/socket.h"
#include "netio/net/transport.h"
#include "netio/protocol/codec.h"
#include "netio/protocol/pipeline.h"
#include "netio/sdk/app_handler.h"

namespace netio {

class EventLoop;

class NetClient {
 public:
  struct Options {
    std::string addr;  // "ip:port"（必填）
    std::chrono::milliseconds connect_timeout{3000};
    std::chrono::milliseconds reconnect_min_backoff{200};
    std::chrono::milliseconds reconnect_max_backoff{30000};
    int max_reconnect_attempts = -1;        // -1 无限；0 = 不重连
    std::string protocol = "length_field";  // ProtocolRegistry 名称
    // 心跳（T078）：> 0 时每 interval 发送一个空载荷消息（长度为 0 的帧）；对端可忽略。
    std::chrono::milliseconds heartbeat_interval{0};
    // 传输工厂（可选）：为空 = TcpTransport；TLS 客户端示例见 docs/protocols.md。
    std::function<std::unique_ptr<Transport>(EventLoop* loop, Socket sock)> transport_factory;
    // 编解码器工厂（可选，T217）：为空 = 按 protocol 名称从 ProtocolRegistry 创建。
    // 需要非默认 codec 选项时（如 WebSocketClientCodec 子协议列表 / 固定 key、HttpClientCodec
    // default_host） 在此返回自定义实例。
    std::function<std::unique_ptr<Codec>()> codec_factory;
  };

  using ConnectedCallback = std::function<void()>;
  using DisconnectedCallback = std::function<void(CloseReason)>;
  using MessageCallback = std::function<void(MessagePtr)>;
  // 请求-响应回调：响应消息（已剥离 8 字节关联前缀）或错误（超时 kTimeout / 断开
  // kConnectionClosed）。
  using ResponseCallback = std::function<void(Result<MessagePtr>)>;

  NetClient();
  explicit NetClient(Options opt);
  ~NetClient();

  NetClient(const NetClient&) = delete;
  NetClient& operator=(const NetClient&) = delete;

  // 启动后台线程并开始连接（非阻塞）。重复调用返回 kInvalidState。
  Result<void> Connect();
  // 断开并停止后台线程（可从任意线程调用；不要在回调内调用）。
  void Disconnect();
  // 发送消息：经 Pipeline 编码后投递到连接（异步，返回 kBuffered）；
  // 未连接返回 kRejected(kConnectionClosed)。
  Result<SendResult> Send(ByteMessage msg);
  // 发送任意类型消息（经连接 Pipeline 编码，异步语义同 Send）：用于 HTTP 客户端
  // （HttpRequestMessage）、WebSocket 客户端（WsClientHandshakeRequest/WsMessage）等。
  Result<SendResult> SendMessage(MessagePtr msg);

  // 请求-响应（T079）：自动分配 8 字节大端 request_id 前缀并发送；
  // 对端响应需原样带回该 8 字节前缀（如回显），按 id 关联后剥离前缀交给 cb；
  // 超时 kTimeout / 连接关闭 kConnectionClosed / 发送失败都会恰好回调一次。
  // 未连接时同步返回 kConnectionClosed（不调用 cb）；未设置 cb 返回 kInvalidArgument。
  Error Request(ByteMessage msg, ResponseCallback cb, std::chrono::milliseconds timeout);

  // 流式请求（T2xx）：同一 request_id 可收到多次响应。pending 登记终态谓词 is_final
  // （入参为剥离 id 前缀后的响应消息）：
  //  - is_final(msg)==false 的非终态响应：cb(Ok(msg)) 可多次回调，pending 保留；
  //  - is_final(msg)==true 的终态响应：cb(Ok(msg)) 后结束 pending；
  //  - 超时 / 连接关闭 / 发送失败：cb(Error) 恰好一次（与 Request 相同的错误码）。
  // timeout 为整个流的总超时（>0 生效；块到达不重置）；timeout<=0 表示不设超时。
  // 未连接返回 kConnectionClosed（不调用 cb）；空回调/空 is_final 返回 kInvalidArgument。
  using FinalPredicate = std::function<bool(const Message&)>;
  Error RequestStream(ByteMessage msg, FinalPredicate is_final, ResponseCallback cb,
                      std::chrono::milliseconds timeout);

  bool connected() const noexcept;

  // 回调应在 Connect() 之前设置。
  void SetOnConnected(ConnectedCallback cb);
  void SetOnDisconnected(DisconnectedCallback cb);
  void SetOnMessage(MessageCallback cb);
  // 统一应用处理器（可选）：未被 Request 响应关联命中的入站消息交给 AppHandler；
  // RequestContext::Reply 在客户端连接上同样可用（双向协议推送），protocol() 为连接 codec 名。
  void SetHandler(AppHandler handler);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace netio

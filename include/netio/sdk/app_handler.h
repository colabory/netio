// NetIO public API: netio/sdk/app_handler.h (T201 统一 Handler 层 / T210 ReplyAsync / T212
// 流式响应) 协议无关的应用处理器抽象：服务器（TCP/TLS/HTTP/WebSocket/RPC）、客户端与 UDP
// 共用同一签名
//   using AppHandler = std::function<Error(RequestContext&, MessagePtr)>;
// 通过 RequestContext 获取连接/对端/协议名并协议感知地回复（Reply / ReplyAsync）或关闭（Close）。
#pragma once

#include <netinet/in.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "netio/base/error.h"
#include "netio/protocol/codec.h"
#include "netio/sdk/connection_handle.h"

namespace netio {

class Connection;
class UdpEndpoint;
class MetricsRegistry;
struct HttpRequest;
struct HttpResponse;

// HTTP chunked 流式响应写入器（T212）：Begin(响应头) → Write(分块)* → End()。
// 各方法经连接 loop 线程投递发送（FIFO 保持顺序）；可在 handler 内同步写，也可跨线程写。
// 生命周期约定同 ConnectionHandle：写入线程须在 NetServer::GracefulShutdown 前结束。
class HttpStreamWriter {
 public:
  HttpStreamWriter() = default;

  // 发送响应头（自动附加 Transfer-Encoding: chunked 与 Connection 头；忽略 head.body）。
  bool Begin(const HttpResponse& head);
  // 发送一个数据块（空块忽略，仍返回 true）。
  bool Write(std::string_view data);
  // 结束流（写 0\r\n\r\n）；keep_alive=false 时随后优雅关闭连接。幂等。
  bool End();

  bool valid() const noexcept { return conn_.valid() && !ended_; }

 private:
  friend class RequestContext;
  HttpStreamWriter(ConnectionHandle conn, bool keep_alive)
      : conn_(std::move(conn)), keep_alive_(keep_alive) {}

  ConnectionHandle conn_;
  bool keep_alive_ = true;
  bool started_ = false;
  bool ended_ = false;
};

// 协议无关的请求/消息上下文。生命周期：仅在一次 AppHandler 调用期间有效（值语义栈对象）；
// Reply/Close 须在回调内调用。需要回调返回后延迟回复时：把上下文按值拷贝到工作线程，
// 调用 ctx.ReplyAsync(...)（或先保存 ctx.connection_handle()）；UDP 数据报上下文不支持异步回复。
class RequestContext {
 public:
  // 面向连接协议（TCP/TLS/HTTP/WebSocket/RPC）的连接句柄；UDP 数据报为 nullptr。
  Connection* connection() const noexcept { return conn_; }
  // UDP 数据报专用：对端地址（has_peer()==false 时无意义）。
  bool has_peer() const noexcept { return has_peer_; }
  const sockaddr_in& peer() const noexcept { return peer_; }
  // 协议名："length_field"/"http"/"websocket"/"udp"/自定义 codec 名。
  std::string_view protocol() const noexcept { return protocol_; }
  // HTTP 语义：当前请求是否允许保持连接（非 HTTP 恒 true）。
  bool keep_alive() const noexcept { return keep_alive_; }

  // 协议感知回复（均经所属协议编码器发送）：
  //  - 连接类：ByteMessage / HttpResponseMessage / WsMessage 经连接 Pipeline 编码；
  //    HTTP：响应 keep_alive 自动对齐请求语义，请求要求关闭时在回复写出后自动 GracefulClose；
  //  - UDP：msg 必须为 ByteMessage，其载荷发回 peer()。
  Error Reply(MessagePtr msg);
  // 异步回复（T210）：可在任意线程 / 回调返回后调用；内部投递到连接 loop 线程完成编码与发送，
  // 语义与 Reply 一致（HTTP keep-alive/关闭收尾）。返回 false = 无法投递（UDP 上下文、无连接、
  // 连接已关闭、loop 投递失败）。
  bool ReplyAsync(MessagePtr msg) const;
  // 关闭当前连接（HTTP 为排空写队列后关闭，等价 GracefulClose）；UDP 无连接语义，no-op。
  void Close();
  // 可长期保存的安全句柄（线程安全推送/关闭）；UDP 上下文返回无效句柄。
  ConnectionHandle connection_handle() const;
  // 构造 HTTP chunked 流式响应写入器（继承当前请求的 keep-alive 语义）。
  HttpStreamWriter MakeHttpStream() const;

  // 内部工厂：由统一适配层（NetServer::Builder::On / NetClient::SetHandler / UdpServer）构造。
  static RequestContext MakeForConnection(Connection* conn, std::string_view protocol,
                                          bool keep_alive = true);
  static RequestContext MakeForDatagram(UdpEndpoint* udp, const sockaddr_in& peer,
                                        std::string_view protocol = "udp");

 private:
  RequestContext() = default;

  Connection* conn_ = nullptr;
  std::shared_ptr<Connection> conn_keep_;  // 支持 ReplyAsync/connection_handle 的连接保活
  UdpEndpoint* udp_ = nullptr;
  sockaddr_in peer_{};
  bool has_peer_ = false;
  std::string_view protocol_;
  bool keep_alive_ = true;
};

// 统一应用处理器签名（跨全部协议）。
using AppHandler = std::function<Error(RequestContext&, MessagePtr)>;

// ---- 内置协议适配便捷糖 ----

// HTTP：把业务函数 Result<HttpResponse>(const HttpRequest&) 适配为 AppHandler。
// 业务返回错误时自动回 500；keep-alive/Connection 由 RequestContext::Reply 自动收尾。
// metrics 非空时接线 netio_http_requests_total{method,status} 与
// netio_http_request_duration_seconds。
using HttpHandlerFunc = std::function<Result<HttpResponse>(const HttpRequest&)>;
AppHandler MakeHttpHandler(HttpHandlerFunc fn, MetricsRegistry* metrics = nullptr);

// WebSocket：自动处理控制帧（kPing → kPong；kPong 忽略；kClose → 回 kClose 并 Close），
// 仅把数据帧（kText/kBinary）交给业务函数。握手 101 由统一层自动应答。
// metrics 非空时接线 netio_ws_messages_total{type}（text/binary/ping/pong/close）。
class WsMessage;
using WsHandlerFunc = std::function<Error(RequestContext&, const WsMessage&)>;
AppHandler MakeWebSocketHandler(WsHandlerFunc fn, MetricsRegistry* metrics = nullptr);

}  // namespace netio

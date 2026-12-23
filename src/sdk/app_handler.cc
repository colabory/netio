#include "netio/sdk/app_handler.h"

#include <chrono>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "netio/core/event_loop.h"
#include "netio/net/connection.h"
#include "netio/net/udp_endpoint.h"
#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/http_codec.h"
#include "netio/protocol/websocket_codec.h"
#include "netio/sdk/net_server.h"

namespace netio {

namespace {

// HTTP 方法标签基数保护：仅允许短大写字母方法名，其余归入 "<other>"。
std::string SanitizeMethod(std::string_view method) {
  if (method.empty() || method.size() > 8) {
    return "<other>";
  }
  for (char c : method) {
    if (c < 'A' || c > 'Z') {
      return "<other>";
    }
  }
  return std::string(method);
}

// HTTP 指标缓存（Method+Status → Counter），首次出现时注册，后续仅查表。
struct HttpMetrics {
  MetricsRegistry* registry = nullptr;
  Histogram* duration = nullptr;
  std::mutex mu;
  std::unordered_map<std::string, Counter*> counters;

  Counter* Get(const std::string& method, int status) {
    if (registry == nullptr) {
      return nullptr;
    }
    std::string key = method;
    key.push_back(':');
    key += std::to_string(status);
    std::lock_guard<std::mutex> lock(mu);
    const auto it = counters.find(key);
    if (it != counters.end()) {
      return it->second;
    }
    Counter* const c = registry->RegisterCounter(
        metrics::kHttpRequestsTotal, {{"method", method}, {"status", std::to_string(status)}});
    counters.emplace(std::move(key), c);
    return c;
  }
};

struct WsMetrics {
  Counter* text = nullptr;
  Counter* binary = nullptr;
  Counter* ping = nullptr;
  Counter* pong = nullptr;
  Counter* close = nullptr;

  void Count(WsOpcode op) const {
    Counter* c = nullptr;
    switch (op) {
      case WsOpcode::kText:
        c = text;
        break;
      case WsOpcode::kBinary:
        c = binary;
        break;
      case WsOpcode::kPing:
        c = ping;
        break;
      case WsOpcode::kPong:
        c = pong;
        break;
      case WsOpcode::kClose:
        c = close;
        break;
      case WsOpcode::kContinuation:
        break;
    }
    if (c != nullptr) {
      c->Inc();
    }
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// RequestContext / HttpStreamWriter
// ---------------------------------------------------------------------------

RequestContext RequestContext::MakeForConnection(Connection* conn, std::string_view protocol,
                                                 bool keep_alive) {
  RequestContext ctx;
  ctx.conn_ = conn;
  if (conn != nullptr) {
    ctx.conn_keep_ = conn->shared_from_this();
  }
  ctx.protocol_ = protocol;
  ctx.keep_alive_ = keep_alive;
  return ctx;
}

RequestContext RequestContext::MakeForDatagram(UdpEndpoint* udp, const sockaddr_in& peer,
                                               std::string_view protocol) {
  RequestContext ctx;
  ctx.udp_ = udp;
  ctx.peer_ = peer;
  ctx.has_peer_ = true;
  ctx.protocol_ = protocol;
  ctx.keep_alive_ = true;
  return ctx;
}

Error RequestContext::Reply(MessagePtr msg) {
  if (msg == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "RequestContext::Reply null message"};
  }
  if (udp_ != nullptr) {
    if (auto* b = dynamic_cast<ByteMessage*>(msg.get())) {
      const auto r = udp_->SendTo(peer_, BufferView(b->payload.data(), b->payload.size()));
      return r.ok() ? Error{} : r.error();
    }
    if (auto* bm = dynamic_cast<BufferMessage*>(msg.get())) {
      const auto r = udp_->SendTo(peer_, bm->payload());
      return r.ok() ? Error{} : r.error();
    }
    return Error{ErrorCode::kInvalidArgument, 0, "UDP Reply requires ByteMessage or BufferMessage"};
  }
  if (conn_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "RequestContext::Reply: no target"};
  }
  if (auto* resp = dynamic_cast<HttpResponseMessage*>(msg.get())) {
    resp->response.keep_alive = keep_alive_;
    const Error e = SendMessage(conn_, std::move(msg));
    if (!e.ok()) {
      return e;
    }
    if (!keep_alive_) {
      conn_->GracefulClose();  // 写队列排空后关闭
    }
    return Error{};
  }
  return SendMessage(conn_, std::move(msg));
}

bool RequestContext::ReplyAsync(MessagePtr msg) const {
  if (msg == nullptr || conn_keep_ == nullptr) {
    return false;  // UDP 上下文 / 无连接不支持异步回复
  }
  const bool keep_alive = keep_alive_;
  auto conn = conn_keep_;
  // EventLoop::Post 要求可拷贝任务：消息所有权经 shared_ptr 转移。
  auto msg_holder = std::make_shared<MessagePtr>(std::move(msg));
  const auto posted = conn->loop()->Post([conn, msg_holder, keep_alive] {
    if (conn->state() == ConnectionState::kClosed) {
      return;
    }
    MessagePtr message = std::move(*msg_holder);
    if (auto* resp = dynamic_cast<HttpResponseMessage*>(message.get())) {
      resp->response.keep_alive = keep_alive;
      const Error e = SendMessage(conn.get(), std::move(message));
      if (e.ok() && !keep_alive) {
        conn->GracefulClose();
      }
      return;
    }
    const Error e = SendMessage(conn.get(), std::move(message));
    (void)e;
  });
  return posted.ok();
}

void RequestContext::Close() {
  if (conn_ != nullptr) {
    conn_->GracefulClose();
  }
  // UDP 无连接：no-op。
}

ConnectionHandle RequestContext::connection_handle() const {
  return conn_keep_ != nullptr ? ConnectionHandle(conn_keep_) : ConnectionHandle();
}

HttpStreamWriter RequestContext::MakeHttpStream() const {
  return HttpStreamWriter(connection_handle(), keep_alive_);
}

bool HttpStreamWriter::Begin(const HttpResponse& head) {
  if (!conn_.valid() || started_ || ended_) {
    return false;
  }
  HttpResponse h = head;
  h.keep_alive = keep_alive_;
  h.body.clear();
  started_ = true;
  return conn_.Send(std::make_unique<HttpStreamStart>(std::move(h)));
}

bool HttpStreamWriter::Write(std::string_view data) {
  if (!started_ || ended_) {
    return false;
  }
  if (data.empty()) {
    return true;
  }
  return conn_.Send(std::make_unique<HttpStreamChunk>(std::string(data)));
}

bool HttpStreamWriter::End() {
  if (ended_ || !started_) {
    return false;
  }
  ended_ = true;
  const auto conn = conn_;
  const bool keep_alive = keep_alive_;
  return conn.Post([keep_alive](Connection& c) {
    const Error e = SendMessage(&c, std::make_unique<HttpStreamEnd>());
    if (e.ok() && !keep_alive) {
      c.GracefulClose();
    }
  });
}

// ---------------------------------------------------------------------------
// 内置协议适配
// ---------------------------------------------------------------------------

AppHandler MakeHttpHandler(HttpHandlerFunc fn, MetricsRegistry* metrics) {
  auto m = std::make_shared<HttpMetrics>();
  if (metrics != nullptr) {
    m->registry = metrics;
    m->duration = metrics->RegisterHistogram(metrics::kHttpRequestDurationSeconds);
  }
  return [fn = std::move(fn), m = std::move(m)](RequestContext& ctx, MessagePtr msg) -> Error {
    auto* req = dynamic_cast<HttpRequestMessage*>(msg.get());
    if (req == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "MakeHttpHandler: expected HttpRequestMessage"};
    }
    const auto begin = std::chrono::steady_clock::now();
    Result<HttpResponse> r = fn(req->request);
    HttpResponse resp = r.ok() ? std::move(r.value()) : HttpResponse::Status(500, "internal error");
    if (m->registry != nullptr) {
      if (m->duration != nullptr) {
        m->duration->Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
      }
      if (Counter* const c = m->Get(SanitizeMethod(req->request.method), resp.status)) {
        c->Inc();
      }
    }
    return ctx.Reply(std::make_unique<HttpResponseMessage>(std::move(resp)));
  };
}

AppHandler MakeWebSocketHandler(WsHandlerFunc fn, MetricsRegistry* metrics) {
  auto m = std::make_shared<WsMetrics>();
  if (metrics != nullptr) {
    m->text = metrics->RegisterCounter(metrics::kWsMessagesTotal, {{"type", "text"}});
    m->binary = metrics->RegisterCounter(metrics::kWsMessagesTotal, {{"type", "binary"}});
    m->ping = metrics->RegisterCounter(metrics::kWsMessagesTotal, {{"type", "ping"}});
    m->pong = metrics->RegisterCounter(metrics::kWsMessagesTotal, {{"type", "pong"}});
    m->close = metrics->RegisterCounter(metrics::kWsMessagesTotal, {{"type", "close"}});
  }
  return [fn = std::move(fn), m = std::move(m)](RequestContext& ctx, MessagePtr msg) -> Error {
    auto* ws = dynamic_cast<WsMessage*>(msg.get());
    if (ws == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "MakeWebSocketHandler: expected WsMessage"};
    }
    m->Count(ws->opcode);
    switch (ws->opcode) {
      case WsOpcode::kPing:
        return ctx.Reply(std::make_unique<WsMessage>(WsOpcode::kPong, ws->payload));
      case WsOpcode::kPong:
        return Error{};
      case WsOpcode::kClose: {
        const Error e = ctx.Reply(std::make_unique<WsMessage>(WsOpcode::kClose, ws->payload));
        ctx.Close();
        return e;
      }
      case WsOpcode::kText:
      case WsOpcode::kBinary:
        return fn ? fn(ctx, *ws) : Error{};
      case WsOpcode::kContinuation:
        return Error{};
    }
    return Error{};
  };
}

}  // namespace netio

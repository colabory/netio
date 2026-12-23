#include "netio/sdk/net_client.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <thread>
#include <unordered_set>
#include <utility>

#include "netio/core/event_loop.h"
#include "netio/net/connector.h"
#include "netio/net/tcp_transport.h"
#include "netio/protocol/http_codec.h"
#include "netio/protocol/protocol_registry.h"
#include "netio/protocol/session.h"

namespace netio {

struct NetClient::Impl {
  Options opt;
  std::shared_ptr<EventLoop> loop;
  std::thread thread;
  std::unique_ptr<Connector> connector;
  std::shared_ptr<Connection> conn;
  std::shared_ptr<Pipeline> pipeline;
  std::unique_ptr<Session> session;

  std::atomic<bool> connected{false};
  std::atomic<bool> stopping{false};
  std::atomic<std::uint64_t> next_request_id{1};
  int attempts = 0;
  TimerId reconnect_timer = kInvalidTimerId;
  bool permanent_failure_reported = false;

  ConnectedCallback on_connected;
  DisconnectedCallback on_disconnected;
  MessageCallback on_message;
  AppHandler on_handler;

  // T214：超时请求的 id 记忆（有界），晚到的响应静默丢弃而不是落入 on_message/on_handler。
  static constexpr std::size_t kMaxExpiredIds = 4096;
  std::deque<std::uint64_t> expired_ids;
  std::unordered_set<std::uint64_t> expired_set;

  void RememberExpired(std::uint64_t id) {
    expired_ids.push_back(id);
    expired_set.insert(id);
    while (expired_ids.size() > kMaxExpiredIds) {
      expired_set.erase(expired_ids.front());
      expired_ids.pop_front();
    }
  }
  bool ConsumeExpired(std::uint64_t id) {
    const auto it = expired_set.find(id);
    if (it == expired_set.end()) {
      return false;
    }
    expired_set.erase(it);
    return true;
  }
  void ClearExpired() {
    expired_ids.clear();
    expired_set.clear();
  }

  void DoConnect() {
    if (stopping.load(std::memory_order_acquire)) {
      return;
    }
    connector = std::make_unique<Connector>(loop.get(), opt.addr);
    connector->Start([this](Result<Socket> r) { OnConnectResult(std::move(r)); },
                     opt.connect_timeout);
  }

  // 请求发送器（T079）：8 字节大端 request_id 前缀 + 载荷 → 经 Pipeline 编码发出。
  Error SendRequest(std::uint64_t id, const Message& msg) {
    if (conn == nullptr || pipeline == nullptr) {
      return Error{ErrorCode::kConnectionClosed, 0, "NetClient: not connected"};
    }
    const auto* byte_msg = dynamic_cast<const ByteMessage*>(&msg);
    if (byte_msg == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "NetClient request: not ByteMessage"};
    }
    std::string payload(8, '\0');
    for (int i = 0; i < 8; ++i) {
      payload[static_cast<std::size_t>(i)] = static_cast<char>((id >> (8 * (7 - i))) & 0xFFu);
    }
    payload += byte_msg->payload;
    std::string out;
    const Error e =
        pipeline->Encode(conn.get(), std::make_unique<ByteMessage>(std::move(payload)), &out);
    if (!e.ok()) {
      return e;
    }
    const auto sr = conn->Send(BufferView(out.data(), out.size()));
    if (!sr.ok()) {
      return sr.error();
    }
    if (sr.value().status == SendResult::Status::kRejected) {
      return sr.value().error.ok() ? Error{ErrorCode::kQueueFull, 0, "NetClient request rejected"}
                                   : sr.value().error;
    }
    return Error{};
  }

  void OnConnectResult(Result<Socket> r) {
    if (stopping.load(std::memory_order_acquire)) {
      return;
    }
    if (!r.ok()) {
      ScheduleReconnect();
      return;
    }
    std::unique_ptr<Codec> codec;
    if (opt.codec_factory) {
      codec = opt.codec_factory();
      if (codec == nullptr) {
        ScheduleReconnect();
        return;
      }
    } else {
      auto created = ProtocolRegistry::Instance().Create(opt.protocol);
      if (!created.ok()) {
        ScheduleReconnect();
        return;
      }
      codec = std::move(created.value());
    }
    attempts = 0;
    permanent_failure_reported = false;

    std::unique_ptr<Transport> transport;
    if (opt.transport_factory) {
      transport = opt.transport_factory(loop.get(), std::move(r.value()));
    } else {
      transport = std::make_unique<TcpTransport>(loop.get(), std::move(r.value()));
    }
    if (transport == nullptr) {
      ScheduleReconnect();
      return;
    }
    conn = Connection::Create(loop.get(), std::move(transport));
    if (conn == nullptr) {
      ScheduleReconnect();
      return;
    }
    pipeline = std::make_shared<Pipeline>();
    pipeline->SetCodec(std::move(codec));

    session = std::make_unique<Session>(
        loop.get(),
        [this](std::uint64_t id, const Message& msg) -> Error { return SendRequest(id, msg); });

    pipeline->SetHandler([this](Connection*, MessagePtr msg) -> Error {
      // 响应匹配（T079）：载荷前缀 8 字节大端 id 命中 pending → 剥离前缀交给 Session。
      auto* b = dynamic_cast<ByteMessage*>(msg.get());
      if (b != nullptr && session != nullptr && b->payload.size() >= 8) {
        std::uint64_t id = 0;
        for (int i = 0; i < 8; ++i) {
          id = (id << 8) | static_cast<unsigned char>(b->payload[static_cast<std::size_t>(i)]);
        }
        if (session->IsPending(id)) {
          std::string rest = b->payload.substr(8);
          const auto hr =
              session->HandleResponseOrChunk(id, std::make_unique<ByteMessage>(std::move(rest)));
          (void)hr;
          return Error{};
        }
        // T214：已超时请求的晚到响应：静默丢弃，避免污染推送回调。
        if (ConsumeExpired(id)) {
          return Error{};
        }
      }
      if (on_handler) {
        bool keep_alive = true;
        if (auto* req = dynamic_cast<HttpRequestMessage*>(msg.get())) {
          keep_alive = req->request.keep_alive;
        }
        RequestContext ctx = RequestContext::MakeForConnection(
            conn.get(), pipeline != nullptr ? pipeline->codec_name() : std::string_view(),
            keep_alive);
        return on_handler(ctx, std::move(msg));
      }
      if (on_message) {
        on_message(std::move(msg));
      }
      return Error{};
    });
    conn->SetContext(pipeline);
    conn->SetReadCallback([](Connection* c, BufferView data) {
      auto ctx = c->GetContext<Pipeline>();
      if (ctx == nullptr) {
        return;
      }
      const Error e = ctx->Feed(c, data);
      (void)e;
    });
    conn->SetCloseCallback([this](Connection*, CloseReason reason) { HandleClose(reason); });

    // 心跳（T078）：周期发送空载荷帧（长度 0），对端可忽略。
    if (opt.heartbeat_interval > std::chrono::milliseconds::zero()) {
      session->SetHeartbeatInterval(opt.heartbeat_interval, [this] {
        if (conn == nullptr || pipeline == nullptr) {
          return;
        }
        std::string out;
        const Error e = pipeline->Encode(conn.get(), std::make_unique<ByteMessage>(), &out);
        if (!e.ok()) {
          return;
        }
        const auto sr = conn->Send(BufferView(out.data(), out.size()));
        (void)sr;
      });
    }

    connected.store(true, std::memory_order_release);
    if (on_connected) {
      on_connected();
    }
  }

  void HandleClose(CloseReason reason) {
    connected.store(false, std::memory_order_release);
    ClearExpired();
    if (session != nullptr) {
      session->FailAll(ErrorCode::kConnectionClosed);
      session.reset();
    }
    if (pipeline != nullptr) {
      pipeline->OnClose();
    }
    if (stopping.load(std::memory_order_acquire)) {
      return;
    }
    if (on_disconnected) {
      on_disconnected(reason);
    }
    ScheduleReconnect();
  }

  void ScheduleReconnect() {
    connected.store(false, std::memory_order_release);
    if (stopping.load(std::memory_order_acquire)) {
      return;
    }
    if (opt.max_reconnect_attempts >= 0 && attempts >= opt.max_reconnect_attempts) {
      if (!permanent_failure_reported) {
        permanent_failure_reported = true;
        if (on_disconnected) {
          on_disconnected(CloseReason::kError);
        }
      }
      return;
    }
    ++attempts;
    // 指数退避：min_backoff * 2^(attempts-1)，上限 max_backoff
    std::chrono::milliseconds delay = opt.reconnect_min_backoff;
    for (int i = 1; i < attempts && delay < opt.reconnect_max_backoff; ++i) {
      delay *= 2;
    }
    if (delay > opt.reconnect_max_backoff) {
      delay = opt.reconnect_max_backoff;
    }
    const auto t = loop->ScheduleTimer(std::chrono::duration_cast<Duration>(delay), [this] {
      reconnect_timer = kInvalidTimerId;
      DoConnect();
    });
    if (t.ok()) {
      reconnect_timer = t.value();
    }
  }

  void CleanupOnLoop() {
    ClearExpired();
    if (reconnect_timer != kInvalidTimerId && loop != nullptr) {
      loop->CancelTimer(reconnect_timer);
      reconnect_timer = kInvalidTimerId;
    }
    if (session != nullptr) {
      session->FailAll(ErrorCode::kConnectionClosed);
      session.reset();
    }
    if (conn != nullptr) {
      conn->Close();
      conn.reset();
    }
    pipeline.reset();
    connector.reset();
    if (loop != nullptr) {
      loop->Stop();
    }
  }
};

NetClient::NetClient() : NetClient(Options{}) {}

NetClient::NetClient(Options opt) : impl_(std::make_unique<Impl>()) {
  impl_->opt = std::move(opt);
}

NetClient::~NetClient() {
  Disconnect();
}

Result<void> NetClient::Connect() {
  Impl& im = *impl_;
  if (im.loop != nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "NetClient already connected/connecting"};
  }
  if (im.opt.addr.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "NetClient: empty addr"};
  }
  im.stopping.store(false, std::memory_order_release);
  im.attempts = 0;
  im.permanent_failure_reported = false;
  auto loop = std::make_shared<EventLoop>();
  im.loop = loop;
  Impl* const imp = &im;
  const auto posted = loop->Post([imp] { imp->DoConnect(); });
  if (!posted.ok()) {
    im.loop.reset();
    return posted.error();
  }
  im.thread = std::thread([loop] { loop->Run(); });
  return Result<void>();
}

void NetClient::Disconnect() {
  Impl& im = *impl_;
  if (im.loop == nullptr) {
    return;
  }
  im.stopping.store(true, std::memory_order_release);
  Impl* const imp = &im;
  const auto posted = im.loop->Post([imp] { imp->CleanupOnLoop(); });
  (void)posted;

  const bool on_loop_thread = im.loop->InLoopThread();
  if (on_loop_thread) {
    // 从客户端回调内调用：无法 join 自身；线程持有 loop 的 shared_ptr，Run 返回后自行释放。
    if (im.thread.joinable()) {
      im.thread.detach();
    }
  } else if (im.thread.joinable()) {
    im.thread.join();
  }
  im.loop.reset();
  im.conn.reset();
  im.pipeline.reset();
  im.connected.store(false, std::memory_order_release);
}

Result<SendResult> NetClient::Send(ByteMessage msg) {
  Impl& im = *impl_;
  if (im.loop == nullptr || !im.connected.load(std::memory_order_acquire)) {
    return Result<SendResult>(
        SendResult{SendResult::Status::kRejected,
                   Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"}});
  }
  Impl* const imp = &im;
  auto payload = std::make_shared<std::string>(std::move(msg.payload));
  const auto posted = im.loop->Post([imp, payload] {
    if (imp->conn == nullptr || imp->pipeline == nullptr) {
      return;
    }
    std::string out;
    const Error e =
        imp->pipeline->Encode(imp->conn.get(), std::make_unique<ByteMessage>(*payload), &out);
    if (!e.ok()) {
      return;
    }
    const auto r = imp->conn->Send(BufferView(out.data(), out.size()));
    (void)r;
  });
  if (!posted.ok()) {
    return Result<SendResult>(SendResult{SendResult::Status::kRejected, posted.error()});
  }
  return Result<SendResult>(SendResult{SendResult::Status::kBuffered, Error{}});
}

Result<SendResult> NetClient::SendMessage(MessagePtr msg) {
  Impl& im = *impl_;
  if (msg == nullptr) {
    return Result<SendResult>(
        SendResult{SendResult::Status::kRejected,
                   Error{ErrorCode::kInvalidArgument, 0, "NetClient::SendMessage null message"}});
  }
  if (im.loop == nullptr || !im.connected.load(std::memory_order_acquire)) {
    return Result<SendResult>(
        SendResult{SendResult::Status::kRejected,
                   Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"}});
  }
  Impl* const imp = &im;
  auto holder = std::make_shared<MessagePtr>(std::move(msg));
  const auto posted = im.loop->Post([imp, holder] {
    if (imp->conn == nullptr || imp->pipeline == nullptr) {
      return;
    }
    std::string out;
    const Error e = imp->pipeline->Encode(imp->conn.get(), std::move(*holder), &out);
    if (!e.ok()) {
      return;
    }
    const auto r = imp->conn->Send(BufferView(out.data(), out.size()));
    (void)r;
  });
  if (!posted.ok()) {
    return Result<SendResult>(SendResult{SendResult::Status::kRejected, posted.error()});
  }
  return Result<SendResult>(SendResult{SendResult::Status::kBuffered, Error{}});
}

Error NetClient::Request(ByteMessage msg, ResponseCallback cb, std::chrono::milliseconds timeout) {
  Impl& im = *impl_;
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "NetClient::Request null callback"};
  }
  if (im.loop == nullptr || !im.connected.load(std::memory_order_acquire)) {
    return Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"};
  }
  Impl* const imp = &im;
  const std::uint64_t id = im.next_request_id.fetch_add(1, std::memory_order_relaxed);
  auto payload = std::make_shared<std::string>(std::move(msg.payload));
  auto cb_holder = std::make_shared<ResponseCallback>(std::move(cb));
  const auto posted = im.loop->Post([imp, id, payload, cb_holder, timeout] {
    if (imp->session == nullptr) {
      (*cb_holder)(
          Result<MessagePtr>(Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"}));
      return;
    }
    const Error e = imp->session->Request(id, std::make_unique<ByteMessage>(*payload), timeout,
                                          [imp, id, cb_holder](Result<MessagePtr> r) {
                                            // T214：超时后记住 id，晚到响应在 pipeline
                                            // 层被静默丢弃。
                                            if (!r.ok() && r.error().code == ErrorCode::kTimeout) {
                                              imp->RememberExpired(id);
                                            }
                                            (*cb_holder)(std::move(r));
                                          });
    if (!e.ok()) {
      // Session::Request 同步失败不会调用回调：这里补一次回调，保证恰好一次语义。
      (*cb_holder)(Result<MessagePtr>(e));
    }
  });
  if (!posted.ok()) {
    return posted.error();
  }
  return Error{};
}

Error NetClient::RequestStream(ByteMessage msg, FinalPredicate is_final, ResponseCallback cb,
                               std::chrono::milliseconds timeout) {
  Impl& im = *impl_;
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "NetClient::RequestStream null callback"};
  }
  if (!is_final) {
    return Error{ErrorCode::kInvalidArgument, 0, "NetClient::RequestStream null is_final"};
  }
  if (im.loop == nullptr || !im.connected.load(std::memory_order_acquire)) {
    return Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"};
  }
  Impl* const imp = &im;
  const std::uint64_t id = im.next_request_id.fetch_add(1, std::memory_order_relaxed);
  auto payload = std::make_shared<std::string>(std::move(msg.payload));
  auto cb_holder = std::make_shared<ResponseCallback>(std::move(cb));
  auto final_holder = std::make_shared<FinalPredicate>(std::move(is_final));
  const auto posted = im.loop->Post([imp, id, payload, cb_holder, final_holder, timeout] {
    if (imp->session == nullptr) {
      (*cb_holder)(
          Result<MessagePtr>(Error{ErrorCode::kConnectionClosed, 0, "NetClient not connected"}));
      return;
    }
    const Error e =
        imp->session->RequestStream(id, std::make_unique<ByteMessage>(*payload), timeout,
                                    *final_holder, [imp, id, cb_holder](Result<MessagePtr> r) {
                                      if (!r.ok() && r.error().code == ErrorCode::kTimeout) {
                                        imp->RememberExpired(id);
                                      }
                                      (*cb_holder)(std::move(r));
                                    });
    if (!e.ok()) {
      (*cb_holder)(Result<MessagePtr>(e));
    }
  });
  if (!posted.ok()) {
    return posted.error();
  }
  return Error{};
}

bool NetClient::connected() const noexcept {
  return impl_ != nullptr && impl_->connected.load(std::memory_order_acquire);
}

void NetClient::SetOnConnected(ConnectedCallback cb) {
  impl_->on_connected = std::move(cb);
}
void NetClient::SetOnDisconnected(DisconnectedCallback cb) {
  impl_->on_disconnected = std::move(cb);
}
void NetClient::SetOnMessage(MessageCallback cb) {
  impl_->on_message = std::move(cb);
}
void NetClient::SetHandler(AppHandler handler) {
  impl_->on_handler = std::move(handler);
}

}  // namespace netio

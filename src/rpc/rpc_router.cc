#include "netio/rpc/rpc_router.h"

#include <thread>
#include <utility>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/pipeline.h"
#include "netio/sdk/net_server.h"

namespace netio {

namespace {

constexpr std::size_t kRequestIdSize = 8;

void AppendU32(std::string* out, std::uint32_t v) {
  out->push_back(static_cast<char>((v >> 24) & 0xFFu));
  out->push_back(static_cast<char>((v >> 16) & 0xFFu));
  out->push_back(static_cast<char>((v >> 8) & 0xFFu));
  out->push_back(static_cast<char>(v & 0xFFu));
}

std::uint32_t ReadU32(const char* p) {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(p[3]));
}

std::string_view DetailView(const char* detail) {
  return detail != nullptr ? std::string_view(detail) : std::string_view();
}

// 按注册顺序由外到内执行拦截器链，最内层调用 last（处理器本体）。
Result<std::string> RunInterceptor(const std::vector<RpcRouter::Interceptor>& chain,
                                   std::size_t idx, std::string_view method, std::string_view body,
                                   const RpcRouter::Next& last) {
  if (idx >= chain.size()) {
    return last();
  }
  const RpcRouter::Interceptor& ic = chain[idx];
  const RpcRouter::Next next = [&chain, idx, method, body, &last]() -> Result<std::string> {
    return RunInterceptor(chain, idx + 1, method, body, last);
  };
  return ic(method, body, next);
}

}  // namespace

std::string EncodeRpcRequest(const RpcRequest& req) {
  std::string out;
  out.reserve(8 + req.method.size() + req.body.size());
  AppendU32(&out, static_cast<std::uint32_t>(req.method.size()));
  out += req.method;
  AppendU32(&out, static_cast<std::uint32_t>(req.body.size()));
  out += req.body;
  return out;
}

Result<RpcRequest> DecodeRpcRequest(std::string_view payload) {
  if (payload.size() < 4) {
    return Error{ErrorCode::kProtocolError, 0, "RpcRouter: request too short"};
  }
  const std::size_t method_len = ReadU32(payload.data());
  if (method_len > payload.size() - 4 || payload.size() - 4 - method_len < 4) {
    return Error{ErrorCode::kProtocolError, 0, "RpcRouter: bad method length"};
  }
  const std::size_t body_len_off = 4 + method_len;
  const std::size_t body_len = ReadU32(payload.data() + body_len_off);
  if (body_len != payload.size() - body_len_off - 4) {
    return Error{ErrorCode::kProtocolError, 0, "RpcRouter: bad body length"};
  }
  RpcRequest req;
  req.method.assign(payload.data() + 4, method_len);
  req.body.assign(payload.data() + body_len_off + 4, body_len);
  return req;
}

std::string EncodeRpcResponse(std::uint8_t status, std::string_view body) {
  std::string out;
  out.reserve(5 + body.size());
  out.push_back(static_cast<char>(status));
  AppendU32(&out, static_cast<std::uint32_t>(body.size()));
  out += body;
  return out;
}

Result<RpcResponse> DecodeRpcResponse(std::string_view payload) {
  if (payload.size() < 5) {
    return Error{ErrorCode::kProtocolError, 0, "RpcClient: response too short"};
  }
  const std::size_t body_len = ReadU32(payload.data() + 1);
  if (body_len != payload.size() - 5) {
    return Error{ErrorCode::kProtocolError, 0, "RpcClient: bad response body length"};
  }
  RpcResponse resp;
  resp.status = static_cast<std::uint8_t>(payload[0]);
  resp.body.assign(payload.data() + 5, body_len);
  return resp;
}

std::string EncodeRpcErrorBody(ErrorCode code, std::string_view detail) {
  std::string out;
  out.reserve(4 + detail.size());
  AppendU32(&out, static_cast<std::uint32_t>(code));
  out += detail;
  return out;
}

Result<ErrorCode> DecodeRpcErrorCode(std::string_view error_body) {
  if (error_body.size() < 4) {
    return Error{ErrorCode::kProtocolError, 0, "RpcClient: error body too short"};
  }
  return static_cast<ErrorCode>(ReadU32(error_body.data()));
}

// ---- RpcStreamWriter（T2xx 流式 RPC） ----

struct RpcStreamWriter::State {
  ConnectionHandle conn;
  std::string id;  // 8 字节 request_id 原文
  std::atomic<bool> finished{false};
  std::function<void(bool ok, ErrorCode code)> on_finish;

  ~State() {
    if (!finished.load(std::memory_order_acquire)) {
      // handler 返回/丢弃 writer 但未 Finish：补一个错误终态，避免客户端永久悬挂。
      Complete(false, ErrorCode::kInvalidState, "rpc stream abandoned");
    }
  }

  void Complete(bool ok, ErrorCode code, std::string_view detail) {
    if (finished.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    std::string out = id;
    if (ok) {
      out += EncodeRpcResponse(kRpcStatusOk, std::string_view());
    } else {
      out += EncodeRpcResponse(kRpcStatusError, EncodeRpcErrorBody(code, detail));
    }
    (void)conn.Send(std::make_unique<ByteMessage>(std::move(out)));
    if (on_finish) {
      on_finish(ok, code);
    }
  }

  bool SendChunk(std::string_view chunk) {
    if (finished.load(std::memory_order_acquire)) {
      return false;
    }
    std::string out = id;
    out += EncodeRpcResponse(kRpcStatusStreamChunk, chunk);
    return conn.Send(std::make_unique<ByteMessage>(std::move(out)));
  }
};

bool RpcStreamWriter::valid() const noexcept {
  return state_ != nullptr && !state_->finished.load(std::memory_order_acquire);
}

bool RpcStreamWriter::Send(std::string_view chunk) {
  if (state_ == nullptr || state_->finished.load(std::memory_order_acquire)) {
    return false;
  }
  if (chunk.empty()) {
    return true;
  }
  return state_->SendChunk(chunk);
}

bool RpcStreamWriter::Finish() {
  if (state_ == nullptr || state_->finished.load(std::memory_order_acquire)) {
    return false;
  }
  state_->Complete(true, ErrorCode::kOk, {});
  return true;
}

bool RpcStreamWriter::Fail(ErrorCode code, std::string_view detail) {
  if (state_ == nullptr || state_->finished.load(std::memory_order_acquire)) {
    return false;
  }
  state_->Complete(false, code, detail);
  return true;
}

RpcRouter::RpcRouter() = default;

RpcRouter::RpcRouter(RpcRouterOptions opt, MetricsRegistry* metrics)
    : opt_(opt), metrics_(metrics) {
  if (metrics_ != nullptr) {
    latency_ = metrics_->RegisterHistogram(metrics::kRpcLatencySeconds);
    unknown_method_ = metrics_->RegisterCounter(metrics::kRpcCallsTotal,
                                                {{"method", "<unknown>"}, {"status", "error"}});
    invalid_request_ = metrics_->RegisterCounter(metrics::kRpcCallsTotal,
                                                 {{"method", "<invalid>"}, {"status", "error"}});
  }
}

Result<void> RpcRouter::RegisterEntry(std::string method, Entry entry) {
  entry.inflight = std::make_shared<std::atomic<std::size_t>>(0);
  if (metrics_ != nullptr) {
    entry.ok =
        metrics_->RegisterCounter(metrics::kRpcCallsTotal, {{"method", method}, {"status", "ok"}});
    entry.error = metrics_->RegisterCounter(metrics::kRpcCallsTotal,
                                            {{"method", method}, {"status", "error"}});
    entry.overload = metrics_->RegisterCounter(metrics::kRpcCallsTotal,
                                               {{"method", method}, {"status", "overload"}});
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (handlers_.find(method) != handlers_.end()) {
    return Error{ErrorCode::kInvalidState, 0, "RpcRouter: method already registered"};
  }
  handlers_.emplace(std::move(method), std::move(entry));
  return Result<void>();
}

Result<void> RpcRouter::Register(std::string method, Handler handler) {
  if (method.empty() || !handler) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter::Register invalid argument"};
  }
  Entry entry;
  entry.handler = std::move(handler);
  return RegisterEntry(std::move(method), std::move(entry));
}

Result<void> RpcRouter::RegisterAsync(std::string method, AsyncHandler handler) {
  if (method.empty() || !handler) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter::RegisterAsync invalid argument"};
  }
  Entry entry;
  entry.async_handler = std::move(handler);
  return RegisterEntry(std::move(method), std::move(entry));
}

Result<void> RpcRouter::RegisterStream(std::string method, StreamHandler handler) {
  if (method.empty() || !handler) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter::RegisterStream invalid argument"};
  }
  Entry entry;
  entry.stream_handler = std::move(handler);
  return RegisterEntry(std::move(method), std::move(entry));
}

Result<void> RpcRouter::AddInterceptor(Interceptor interceptor) {
  if (!interceptor) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter::AddInterceptor null interceptor"};
  }
  std::lock_guard<std::mutex> lock(mu_);
  interceptors_.push_back(std::move(interceptor));
  return Result<void>();
}

bool RpcRouter::Unregister(std::string_view method) {
  std::lock_guard<std::mutex> lock(mu_);
  return handlers_.erase(std::string(method)) > 0;
}

bool RpcRouter::Has(std::string_view method) const {
  std::lock_guard<std::mutex> lock(mu_);
  return handlers_.find(std::string(method)) != handlers_.end();
}

std::size_t RpcRouter::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return handlers_.size();
}

Error RpcRouter::Handle(std::string_view request_payload, std::string* out_response) const {
  if (out_response == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter::Handle null out"};
  }
  if (request_payload.size() < kRequestIdSize) {
    return Error{ErrorCode::kProtocolError, 0, "RpcRouter: request too short"};
  }
  const auto begin = std::chrono::steady_clock::now();
  const std::string_view id = request_payload.substr(0, kRequestIdSize);
  const auto decoded = DecodeRpcRequest(request_payload.substr(kRequestIdSize));
  if (!decoded.ok()) {
    return decoded.error();
  }
  const RpcRequest& req = decoded.value();

  const auto observe = [this, begin] {
    if (latency_ != nullptr) {
      latency_->Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
    }
  };
  const auto respond_error = [&](ErrorCode code, std::string_view detail, Counter* counter) {
    if (counter != nullptr) {
      counter->Inc();
    }
    observe();
    std::string out(id);
    out += EncodeRpcResponse(1, EncodeRpcErrorBody(code, detail));
    *out_response = std::move(out);
  };

  if (req.method.size() > opt_.max_method_bytes) {
    respond_error(ErrorCode::kInvalidArgument, "method too long", invalid_request_);
    return Error{};
  }
  if (req.body.size() > opt_.max_body_bytes) {
    respond_error(ErrorCode::kFrameTooLarge, "request body too large", invalid_request_);
    return Error{};
  }

  Entry entry;
  std::vector<Interceptor> chain;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = handlers_.find(req.method);
    if (it != handlers_.end()) {
      entry = it->second;
      chain = interceptors_;
      found = true;
    }
  }
  if (!found) {
    respond_error(ErrorCode::kInvalidArgument, "method not found", unknown_method_);
    return Error{};
  }
  if (!entry.handler) {
    // 仅异步/流式注册的方法无法在同步 Handle 中完成
    respond_error(ErrorCode::kUnsupported, "async/stream method requires AsAppHandler",
                  entry.error);
    return Error{};
  }

  const bool limited = opt_.max_inflight > 0;
  if (limited && inflight_.fetch_add(1, std::memory_order_relaxed) >= opt_.max_inflight) {
    inflight_.fetch_sub(1, std::memory_order_relaxed);
    respond_error(ErrorCode::kResourceExhausted, "rpc overloaded", entry.overload);
    return Error{};
  }
  const bool per_limited = opt_.max_inflight_per_method > 0;
  if (per_limited &&
      entry.inflight->fetch_add(1, std::memory_order_relaxed) >= opt_.max_inflight_per_method) {
    entry.inflight->fetch_sub(1, std::memory_order_relaxed);
    if (limited) {
      inflight_.fetch_sub(1, std::memory_order_relaxed);
    }
    respond_error(ErrorCode::kResourceExhausted, "rpc method overloaded", entry.overload);
    return Error{};
  }

  const Next last = [&entry, &req]() -> Result<std::string> { return entry.handler(req.body); };
  const Result<std::string> r = RunInterceptor(chain, 0, req.method, req.body, last);
  if (limited) {
    inflight_.fetch_sub(1, std::memory_order_relaxed);
  }
  if (per_limited) {
    entry.inflight->fetch_sub(1, std::memory_order_relaxed);
  }
  observe();
  std::string out(id);
  if (r.ok()) {
    if (entry.ok != nullptr) {
      entry.ok->Inc();
    }
    out += EncodeRpcResponse(0, r.value());
  } else {
    if (entry.error != nullptr) {
      entry.error->Inc();
    }
    out += EncodeRpcResponse(1, EncodeRpcErrorBody(r.error().code, DetailView(r.error().detail)));
  }
  *out_response = std::move(out);
  return Error{};
}

Error RpcRouter::Dispatch(RequestContext& ctx, std::string_view request_payload) const {
  if (request_payload.size() < kRequestIdSize) {
    return Error{ErrorCode::kProtocolError, 0, "RpcRouter: request too short"};
  }
  const auto begin = std::chrono::steady_clock::now();
  const std::string id(request_payload.substr(0, kRequestIdSize));
  const auto decoded = DecodeRpcRequest(request_payload.substr(kRequestIdSize));
  if (!decoded.ok()) {
    return decoded.error();
  }
  const RpcRequest& req = decoded.value();

  const auto observe = [this, begin] {
    if (latency_ != nullptr) {
      latency_->Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
    }
  };
  // 同步错误响应（调用线程内联回复）
  const auto respond_error = [&](ErrorCode code, std::string_view detail, Counter* counter) {
    if (counter != nullptr) {
      counter->Inc();
    }
    observe();
    std::string out(id);
    out += EncodeRpcResponse(1, EncodeRpcErrorBody(code, detail));
    const Error e = ctx.Reply(std::make_unique<ByteMessage>(std::move(out)));
    (void)e;
  };

  if (req.method.size() > opt_.max_method_bytes) {
    respond_error(ErrorCode::kInvalidArgument, "method too long", invalid_request_);
    return Error{};
  }
  if (req.body.size() > opt_.max_body_bytes) {
    respond_error(ErrorCode::kFrameTooLarge, "request body too large", invalid_request_);
    return Error{};
  }

  Entry entry;
  std::vector<Interceptor> chain;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = handlers_.find(req.method);
    if (it != handlers_.end()) {
      entry = it->second;
      chain = interceptors_;
      found = true;
    }
  }
  if (!found) {
    respond_error(ErrorCode::kInvalidArgument, "method not found", unknown_method_);
    return Error{};
  }

  const bool limited = opt_.max_inflight > 0;
  if (limited && inflight_.fetch_add(1, std::memory_order_relaxed) >= opt_.max_inflight) {
    inflight_.fetch_sub(1, std::memory_order_relaxed);
    respond_error(ErrorCode::kResourceExhausted, "rpc overloaded", entry.overload);
    return Error{};
  }
  const bool per_limited = opt_.max_inflight_per_method > 0;
  if (per_limited &&
      entry.inflight->fetch_add(1, std::memory_order_relaxed) >= opt_.max_inflight_per_method) {
    entry.inflight->fetch_sub(1, std::memory_order_relaxed);
    if (limited) {
      inflight_.fetch_sub(1, std::memory_order_relaxed);
    }
    respond_error(ErrorCode::kResourceExhausted, "rpc method overloaded", entry.overload);
    return Error{};
  }

  // 完成收尾（释放并发槽 + 指标 + 构造响应字节），以值捕获以便跨线程调用。
  auto inflight_ptr = entry.inflight;
  const auto release = [this, inflight_ptr, limited, per_limited] {
    if (limited) {
      inflight_.fetch_sub(1, std::memory_order_relaxed);
    }
    if (per_limited) {
      inflight_ptr->fetch_sub(1, std::memory_order_relaxed);
    }
  };
  const auto build_response = [id, entry, release, observe](Result<std::string> r) {
    release();
    observe();
    std::string out(id);
    if (r.ok()) {
      if (entry.ok != nullptr) {
        entry.ok->Inc();
      }
      out += EncodeRpcResponse(0, r.value());
    } else {
      if (entry.error != nullptr) {
        entry.error->Inc();
      }
      out += EncodeRpcResponse(1, EncodeRpcErrorBody(r.error().code, DetailView(r.error().detail)));
    }
    return out;
  };

  // 流式注册（T2xx）：构造 writer（分块 status=2 + 终态 status=0/1）；并发槽与指标在
  // writer 终态（Finish/Fail 或最后一个副本析构）时释放。
  if (entry.stream_handler) {
    auto state = std::make_shared<RpcStreamWriter::State>();
    state->conn = ctx.connection_handle();
    state->id = id;
    state->on_finish = [release, observe, entry](bool ok, ErrorCode /*code*/) {
      release();
      observe();
      if (ok) {
        if (entry.ok != nullptr) {
          entry.ok->Inc();
        }
      } else if (entry.error != nullptr) {
        entry.error->Inc();
      }
    };
    RpcStreamWriter writer(std::move(state));
    entry.stream_handler(req.body, std::move(writer));
    return Error{};
  }

  // 异步注册：在调用线程发起；完成后可跨线程回复（不经过拦截器）。
  if (entry.async_handler) {
    auto reply = [ctx, build_response](Result<std::string> r) {
      std::string out = build_response(std::move(r));
      const bool ok = ctx.ReplyAsync(std::make_unique<ByteMessage>(std::move(out)));
      (void)ok;
    };
    entry.async_handler(req.body, std::move(reply));
    return Error{};
  }

  if (!entry.handler) {
    const std::string out = build_response(
        Result<std::string>(Error{ErrorCode::kUnsupported, 0, "RpcRouter: empty handler"}));
    const Error e = ctx.Reply(std::make_unique<ByteMessage>(std::string(out)));
    (void)e;
    return Error{};
  }

  // 执行器：同步 handler 在 worker 线程执行，完成后回 loop 线程回复（T213）。
  if (opt_.executor != nullptr) {
    auto body_holder = std::make_shared<std::string>(req.body);
    const std::string method(req.method);
    auto reply = [ctx, build_response](Result<std::string> r) {
      std::string out = build_response(std::move(r));
      const bool ok = ctx.ReplyAsync(std::make_unique<ByteMessage>(std::move(out)));
      (void)ok;
    };
    auto reply_task = reply;
    const Handler handler = entry.handler;
    const auto submitted = opt_.executor->Submit(
        [chain, method, body_holder, handler, reply_task = std::move(reply_task)]() mutable {
          const Next last = [&handler, &body_holder]() -> Result<std::string> {
            return handler(*body_holder);
          };
          Result<std::string> r = RunInterceptor(chain, 0, method, *body_holder, last);
          reply_task(std::move(r));
        });
    if (!submitted.ok()) {
      reply(Result<std::string>(Error{ErrorCode::kResourceExhausted, 0, "rpc executor rejected"}));
    }
    return Error{};
  }

  // 同步内联：直接经 ctx.Reply 回复（最低延迟）。
  const Next last = [&entry, &req]() -> Result<std::string> { return entry.handler(req.body); };
  Result<std::string> r = RunInterceptor(chain, 0, req.method, req.body, last);
  std::string out = build_response(std::move(r));
  const Error e = ctx.Reply(std::make_unique<ByteMessage>(std::move(out)));
  (void)e;
  return Error{};
}

AppHandler RpcRouter::AsAppHandler() const {
  return [this](RequestContext& ctx, MessagePtr msg) -> Error {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter: expected ByteMessage"};
    }
    return Dispatch(ctx, b->payload);
  };
}

std::function<Error(Connection*, MessagePtr)> RpcRouter::AsFrameHandler() const {
  return [this](Connection* conn, MessagePtr msg) -> Error {
    auto* b = dynamic_cast<ByteMessage*>(msg.get());
    if (b == nullptr || conn == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "RpcRouter: expected ByteMessage"};
    }
    std::string_view protocol = "rpc";
    if (auto* pipe = conn->GetContext<Pipeline>(); pipe != nullptr && !pipe->codec_name().empty()) {
      protocol = pipe->codec_name();
    }
    RequestContext ctx = RequestContext::MakeForConnection(conn, protocol, true);
    return Dispatch(ctx, b->payload);
  };
}

RpcClient::RpcClient(NetClient& client) : client_(client) {}

RpcClientPool::RpcClientPool(Options opt) : opt_(std::move(opt)) {}

RpcClientPool::~RpcClientPool() {
  Stop();
}

Result<void> RpcClientPool::Start() {
  if (started_) {
    return Error{ErrorCode::kInvalidState, 0, "RpcClientPool already started"};
  }
  if (opt_.addr.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcClientPool: empty addr"};
  }
  const std::size_t n = opt_.connections == 0 ? 1 : opt_.connections;
  clients_.reserve(n);
  rpcs_.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    NetClient::Options copt;
    copt.addr = opt_.addr;
    copt.protocol = opt_.protocol;
    copt.transport_factory = opt_.transport_factory;
    copt.codec_factory = opt_.codec_factory;
    auto client = std::make_unique<NetClient>(copt);
    auto created = client->Connect();
    if (!created.ok()) {
      return created.error();
    }
    rpcs_.push_back(std::make_unique<RpcClient>(*client));
    clients_.push_back(std::move(client));
  }
  started_ = true;
  // 等待连接就绪（上限 connect_wait）；未就绪连接在后台继续重连。
  const auto deadline = std::chrono::steady_clock::now() + opt_.connect_wait;
  while (std::chrono::steady_clock::now() < deadline && connected_count() < clients_.size()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return Result<void>();
}

void RpcClientPool::Stop() {
  for (auto& c : clients_) {
    c->Disconnect();
  }
  rpcs_.clear();
  clients_.clear();
  started_ = false;
}

std::size_t RpcClientPool::connected_count() const noexcept {
  std::size_t n = 0;
  for (const auto& c : clients_) {
    if (c->connected()) {
      ++n;
    }
  }
  return n;
}

Error RpcClientPool::Call(const std::string& method, const std::string& body,
                          RpcClient::Callback cb, std::chrono::milliseconds timeout) {
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcClientPool::Call null callback"};
  }
  const std::size_t n = clients_.size();
  if (n == 0) {
    return Error{ErrorCode::kConnectionClosed, 0, "RpcClientPool: not started"};
  }
  const std::size_t start = next_.fetch_add(1, std::memory_order_relaxed) % n;
  for (std::size_t i = 0; i < n; ++i) {
    const std::size_t idx = (start + i) % n;
    if (clients_[idx]->connected()) {
      return rpcs_[idx]->Call(method, body, std::move(cb), timeout);
    }
  }
  return Error{ErrorCode::kConnectionClosed, 0, "RpcClientPool: no connected client"};
}

Error RpcClient::Call(const std::string& method, const std::string& body, Callback cb,
                      std::chrono::milliseconds timeout) {
  if (!cb) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcClient::Call null callback"};
  }
  auto holder = std::make_shared<Callback>(std::move(cb));
  RpcRequest req;
  req.method = method;
  req.body = body;
  const std::string payload = EncodeRpcRequest(req);
  return client_.Request(
      ByteMessage(payload),
      [holder](Result<MessagePtr> r) {
        if (!r.ok()) {
          (*holder)(Result<std::string>(r.error()));
          return;
        }
        const auto* b = dynamic_cast<ByteMessage*>(r.value().get());
        if (b == nullptr) {
          (*holder)(Result<std::string>(
              Error{ErrorCode::kProtocolError, 0, "RpcClient: non-byte response"}));
          return;
        }
        const auto decoded = DecodeRpcResponse(b->payload);
        if (!decoded.ok()) {
          (*holder)(Result<std::string>(decoded.error()));
          return;
        }
        if (decoded.value().status != 0) {
          // 还原服务端 ErrorCode；旧服务端（body 非 [code][detail] 布局）回退 kProtocolError。
          const auto code = DecodeRpcErrorCode(decoded.value().body);
          (*holder)(Result<std::string>(
              Error{code.ok() ? code.value() : ErrorCode::kProtocolError, 0, "rpc remote error"}));
          return;
        }
        (*holder)(Result<std::string>(decoded.value().body));
      },
      timeout);
}

Error RpcClient::CallStream(const std::string& method, const std::string& body,
                            ChunkCallback on_chunk, DoneCallback on_done,
                            std::chrono::milliseconds timeout) {
  if (!on_chunk || !on_done) {
    return Error{ErrorCode::kInvalidArgument, 0, "RpcClient::CallStream null callback"};
  }
  auto chunk_holder = std::make_shared<ChunkCallback>(std::move(on_chunk));
  auto done_holder = std::make_shared<DoneCallback>(std::move(on_done));
  RpcRequest req;
  req.method = method;
  req.body = body;
  const std::string payload = EncodeRpcRequest(req);
  // 终态判定：响应载荷不足 5 字节（畸形）或首字节 status != 2 → 终态。
  const NetClient::FinalPredicate is_final = [](const Message& msg) {
    const auto* b = dynamic_cast<const ByteMessage*>(&msg);
    if (b == nullptr || b->payload.size() < 5) {
      return true;
    }
    return static_cast<std::uint8_t>(b->payload[0]) != kRpcStatusStreamChunk;
  };
  return client_.RequestStream(
      ByteMessage(payload), is_final,
      [chunk_holder, done_holder](Result<MessagePtr> r) {
        if (!r.ok()) {
          (*done_holder)(r.error());
          return;
        }
        const auto* b = dynamic_cast<ByteMessage*>(r.value().get());
        if (b == nullptr) {
          (*done_holder)(Error{ErrorCode::kProtocolError, 0, "RpcClient: non-byte response"});
          return;
        }
        const auto decoded = DecodeRpcResponse(b->payload);
        if (!decoded.ok()) {
          (*done_holder)(decoded.error());
          return;
        }
        const RpcResponse& resp = decoded.value();
        if (resp.status == kRpcStatusStreamChunk) {
          (*chunk_holder)(resp.body);
          return;
        }
        if (resp.status == kRpcStatusOk) {
          (*done_holder)(Error{});
          return;
        }
        // status=1（错误）：还原服务端 ErrorCode；旧服务端布局回退 kProtocolError。
        // Error::detail 为静态字符串，这里与 Call 一致使用固定文本。
        const auto code = DecodeRpcErrorCode(resp.body);
        (*done_holder)(
            Error{code.ok() ? code.value() : ErrorCode::kProtocolError, 0, "rpc remote error"});
      },
      timeout);
}

}  // namespace netio

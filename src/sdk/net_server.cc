#include "netio/sdk/net_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "netio/core/event_loop_group.h"
#include "netio/net/acceptor.h"
#include "netio/net/tcp_transport.h"
#include "netio/obs/metric_names.h"
#include "netio/plugin/plugin_registry.h"
#include "netio/protocol/http_codec.h"
#include "netio/protocol/protocol_registry.h"
#include "netio/protocol/websocket_codec.h"

#ifndef _WIN32
#include <pthread.h>
#include <csignal>
#endif

namespace netio {

namespace {

std::size_t DefaultIoThreads() {
  const unsigned hw = std::thread::hardware_concurrency();
  const std::size_t cores = hw == 0 ? 1u : static_cast<std::size_t>(hw);
  return std::min<std::size_t>(4, std::max<std::size_t>(1, cores / 2));
}

// 把统一 AppHandler 包装为底层 FrameHandler：构造 RequestContext，并自动处理协议控制消息。
NetServer::FrameHandler WrapAppHandler(AppHandler handler) {
  return [handler = std::move(handler)](Connection* conn, MessagePtr msg) -> Error {
    if (conn == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "AppHandler: null connection"};
    }
    Pipeline* const pipeline = conn->GetContext<Pipeline>();
    // WebSocket 升级握手：框架自动应答 101，业务只看到后续数据帧。
    if (auto* up = dynamic_cast<WsUpgradeMessage*>(msg.get())) {
      return SendMessage(
          conn, std::make_unique<WsAcceptResponse>(up->accept, up->subprotocol, up->extension));
    }
    std::string_view protocol;
    bool keep_alive = true;
    if (pipeline != nullptr) {
      protocol = pipeline->codec_name();
    }
    if (auto* req = dynamic_cast<HttpRequestMessage*>(msg.get())) {
      keep_alive = req->request.keep_alive;
    }
    RequestContext ctx = RequestContext::MakeForConnection(conn, protocol, keep_alive);
    return handler(ctx, std::move(msg));
  };
}

// 半条消息超时状态：TimerId + 连接弱引用（连接关闭时取消；定时器触发时若连接已销毁则无害）。
struct IncompleteTimerState {
  TimerId id = kInvalidTimerId;
  std::weak_ptr<Connection> conn;
};

}  // namespace

Error SendMessage(Connection* conn, MessagePtr msg) {
  if (conn == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "SendMessage null connection"};
  }
  if (msg == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "SendMessage null message"};
  }
  Pipeline* const pipeline = conn->GetContext<Pipeline>();
  if (pipeline == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "SendMessage: connection has no pipeline"};
  }
  std::string out;
  const Error enc = pipeline->Encode(conn, std::move(msg), &out);
  if (!enc.ok()) {
    return enc;
  }
  const auto r = conn->Send(BufferView(out.data(), out.size()));
  if (!r.ok()) {
    return r.error();
  }
  if (r.value().status == SendResult::Status::kRejected) {
    return r.value().error.ok() ? Error{ErrorCode::kQueueFull, 0, "SendMessage rejected"}
                                : r.value().error;
  }
  return Error{};
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct NetServer::Impl {
  ServerOptions opt;
  FrameHandler handler;
  Connection::CloseCallback on_close;
  ConnectCallback on_connect;
  std::vector<std::shared_ptr<Middleware>> middlewares;
  CodecFactory codec_factory;

  std::unique_ptr<EventLoopGroup> io;
  std::vector<std::unique_ptr<Acceptor>> acceptors;
  MetricsRegistry registry;  // 启用时传给连接与 loop
  bool use_metrics = false;
  std::string bound_addr;

  mutable std::mutex mu;
  std::condition_variable cv;
  std::unordered_map<Connection*, std::shared_ptr<Connection>> connections;
  std::atomic<bool> running{false};
  bool shutdown_done = true;

#ifndef _WIN32
  pthread_t signal_tid{};
  std::atomic<bool> signal_thread_active{false};
#endif

  std::unique_ptr<Codec> MakeCodec() const {
    if (codec_factory) {
      return codec_factory();
    }
    auto r = ProtocolRegistry::Instance().Create(opt.protocol);
    return r.ok() ? std::move(r.value()) : nullptr;
  }

  void OnAccept(EventLoop* loop, Socket sock) {
    if (!running.load(std::memory_order_acquire)) {
      sock.Close();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      if (connections.size() >= opt.max_connections) {
        sock.Close();
        return;
      }
    }
    Connection::Options copts;
    copts.write_queue.high_watermark = opt.write_high_watermark;
    copts.write_queue.low_watermark = opt.write_low_watermark;
    copts.write_queue.policy = opt.bp_policy;
    copts.idle_timeout = opt.idle_timeout;
    copts.metrics = use_metrics ? &registry : nullptr;

    std::unique_ptr<Transport> transport;
    if (opt.transport_factory) {
      transport = opt.transport_factory(loop, std::move(sock));
    } else {
      transport = std::make_unique<TcpTransport>(loop, std::move(sock));
    }
    if (transport == nullptr) {
      return;  // 工厂拒绝：socket 已被消费/关闭
    }
    auto conn = Connection::Create(loop, std::move(transport), copts);
    if (conn == nullptr) {
      return;
    }
    std::unique_ptr<Codec> codec = MakeCodec();
    if (codec == nullptr) {
      conn->Close();
      return;
    }
    auto pipeline = std::make_shared<Pipeline>(use_metrics ? &registry : nullptr);
    pipeline->SetCodec(std::move(codec));
    for (auto& mw : middlewares) {
      const auto r = pipeline->AddInbound(mw);
      (void)r;
    }
    FrameHandler h = handler;
    pipeline->SetHandler([h](Connection* c, MessagePtr msg) -> Error {
      if (h) {
        return h(c, std::move(msg));
      }
      return Error{};
    });

    conn->SetContext(pipeline);
    auto timer_state = std::make_shared<IncompleteTimerState>();
    timer_state->conn = conn;
    const std::chrono::milliseconds msg_timeout = opt.message_timeout;
    conn->SetReadCallback([timer_state, msg_timeout](Connection* c, BufferView data) {
      auto ctx = c->GetContext<Pipeline>();
      if (ctx == nullptr) {
        return;
      }
      const Error e = ctx->Feed(c, data);
      if (!e.ok()) {
        // 协议感知错误响应（HTTP 400/413/501、WebSocket 400/426/Close 帧）：写出后优雅关闭；
        // 无该能力的协议（LengthField 等）保持直接断开。
        const std::string resp = ctx->ErrorResponse(e);
        if (resp.empty()) {
          c->Close();
          return;
        }
        const auto sr = c->Send(BufferView(resp.data(), resp.size()));
        (void)sr;
        c->GracefulClose();
        return;
      }
      // 半条消息超时（T206）：解码器仍有未成帧字节时计时，收齐即取消。
      if (msg_timeout > std::chrono::milliseconds::zero()) {
        if (ctx->buffered_bytes() > 0) {
          if (timer_state->id == kInvalidTimerId) {
            const auto r = c->loop()->ScheduleTimer(
                std::chrono::duration_cast<Duration>(msg_timeout), [timer_state] {
                  timer_state->id = kInvalidTimerId;
                  if (auto conn_ptr = timer_state->conn.lock()) {
                    conn_ptr->CloseWithReason(CloseReason::kIdleTimeout);
                  }
                });
            if (r.ok()) {
              timer_state->id = r.value();
            }
          }
        } else if (timer_state->id != kInvalidTimerId) {
          c->loop()->CancelTimer(timer_state->id);
          timer_state->id = kInvalidTimerId;
        }
      }
    });
    Connection::CloseCallback user_close = on_close;
    conn->SetCloseCallback([this, user_close, timer_state](Connection* c, CloseReason reason) {
      if (timer_state->id != kInvalidTimerId) {
        c->loop()->CancelTimer(timer_state->id);
        timer_state->id = kInvalidTimerId;
      }
      auto ctx = c->GetContext<Pipeline>();
      if (ctx != nullptr) {
        ctx->OnClose();
      }
      {
        std::lock_guard<std::mutex> lock(mu);
        connections.erase(c);
      }
      if (user_close) {
        user_close(c, reason);
      }
      cv.notify_all();
    });

    {
      std::lock_guard<std::mutex> lock(mu);
      connections.emplace(conn.get(), conn);
    }
    // T211：新连接就绪回调（loop 线程）；异常不捕获（热路径无异常约定）。
    if (on_connect) {
      on_connect(*conn);
    }
  }

  void Shutdown() {
    if (!running.exchange(false, std::memory_order_acq_rel)) {
      return;  // 已停止 / 从未启动
    }
    const auto shutdown_begin = std::chrono::steady_clock::now();
    cv.notify_all();  // 唤醒 Wait()

    // 1) 停止 acceptors（各自 loop 线程上执行）
    for (std::size_t i = 0; i < acceptors.size() && i < io->size(); ++i) {
      EventLoop* const loop = io->LoopAt(i);
      Acceptor* const acc = acceptors[i].get();
      std::promise<void> done;
      const auto posted = loop->Post([acc, &done] {
        acc->Stop();
        done.set_value();
      });
      if (posted.ok()) {
        done.get_future().wait();
      }
    }

    // 2) 所有连接优雅关闭
    std::vector<std::shared_ptr<Connection>> snapshot;
    {
      std::lock_guard<std::mutex> lock(mu);
      snapshot.reserve(connections.size());
      for (auto& kv : connections) {
        snapshot.push_back(kv.second);
      }
    }
    for (auto& c : snapshot) {
      // 协议关闭通知（WebSocket Close 1001 帧等）在各自 loop 线程写出后再关闭：
      //  - WaitsForPeerClose（T223，WebSocket）：等待对端 Close/EOF，超时 close_handshake_timeout
      //  后强制关闭；
      //  - 其它协议：写出后立即 GracefulClose。
      EventLoop* const loop = c->loop();
      const auto posted = loop->Post([conn = c, handshake_timeout = opt.close_handshake_timeout] {
        auto* pipe = conn->GetContext<Pipeline>();
        if (pipe == nullptr) {
          conn->GracefulClose();
          return;
        }
        const std::string notify = pipe->CloseNotifyMessage();
        if (!notify.empty()) {
          const auto sr = conn->Send(BufferView(notify.data(), notify.size()));
          (void)sr;
        }
        if (pipe->WaitsForPeerClose() && handshake_timeout > std::chrono::milliseconds::zero()) {
          std::weak_ptr<Connection> weak = conn;
          const auto timer = conn->loop()->ScheduleTimer(
              std::chrono::duration_cast<Duration>(handshake_timeout), [weak] {
                if (auto held = weak.lock()) {
                  if (held->state() != ConnectionState::kClosed) {
                    held->CloseWithReason(CloseReason::kShutdown);
                  }
                }
              });
          (void)timer;
          return;  // 等待对端关闭握手（Close 回复/EOF）；超时由定时器强制关闭
        }
        conn->GracefulClose();
      });
      if (!posted.ok()) {
        c->GracefulClose();
      }
    }

    // 3) 等待排空；超时强关剩余连接
    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait_for(lock, opt.drain_timeout, [&] { return connections.empty(); });
      if (!connections.empty()) {
        snapshot.clear();
        for (auto& kv : connections) {
          snapshot.push_back(kv.second);
        }
      } else {
        snapshot.clear();
      }
    }
    for (auto& c : snapshot) {
      c->Close();
    }
    if (!snapshot.empty()) {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return connections.empty(); });
    }

    // 4) 停止 loop 线程
    acceptors.clear();
    io.reset();

#ifndef _WIN32
    if (signal_thread_active.load()) {
      if (pthread_equal(pthread_self(), signal_tid) != 0) {
        pthread_detach(signal_tid);  // 当前即信号线程：退出后由系统自动回收
      } else {
        // 唤醒 sigwait：信号在线程内被阻塞并由 sigwait 消费（非终止线程）。
        pthread_kill(signal_tid, SIGTERM);  // NOLINT(bugprone-bad-signal-to-kill-thread)
        pthread_join(signal_tid, nullptr);  // 等信号线程退出后再允许 Wait() 返回/析构
      }
      signal_thread_active.store(false);
    }
#endif

    if (use_metrics) {
      Histogram* const hist = registry.RegisterHistogram(metrics::kShutdownDurationSeconds);
      const double seconds = std::chrono::duration_cast<std::chrono::duration<double>>(
                                 std::chrono::steady_clock::now() - shutdown_begin)
                                 .count();
      hist->Observe(seconds);
    }
    // 修复关闭竞态：必须最后才置位 shutdown_done 并唤醒 Wait()——此前主线程可能在
    // 本函数仍访问 Impl/registry 时析构 NetServer。唤醒在锁内完成（Wait 重新取得 mu 后
    // 才返回，保证 notify 不会与随后析构的 cv 并发）。
    {
      std::lock_guard<std::mutex> lock(mu);
      shutdown_done = true;
      cv.notify_all();
    }
  }
};

NetServer::NetServer(ServerOptions opt, FrameHandler handler, Connection::CloseCallback on_close,
                     ConnectCallback on_connect,
                     std::vector<std::shared_ptr<Middleware>> middlewares,
                     CodecFactory codec_factory)
    : impl_(std::make_unique<Impl>()) {
  impl_->opt = std::move(opt);
  impl_->handler = std::move(handler);
  impl_->on_close = std::move(on_close);
  impl_->on_connect = std::move(on_connect);
  impl_->middlewares = std::move(middlewares);
  impl_->codec_factory = std::move(codec_factory);
}

NetServer::~NetServer() {
  if (impl_ != nullptr && impl_->running.load(std::memory_order_acquire)) {
    // 析构兜底：未显式 Shutdown 时走完整关闭流程（停 acceptor → 关连接 → 停 loop），
    // 必须先于 EventLoop 销毁清理 Channel/Acceptor，避免悬垂 loop 指针。
    impl_->Shutdown();
  }
}

void NetServer::BlockSignalMaskInCurrentThread() {
#ifndef _WIN32
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
}

Result<void> NetServer::Start() {
  Impl& im = *impl_;
  if (im.running.load(std::memory_order_acquire)) {
    return Error{ErrorCode::kInvalidState, 0, "NetServer already running"};
  }
  if (im.opt.io_threads == 0) {
    im.opt.io_threads = DefaultIoThreads();
  }
  im.use_metrics = im.opt.enable_metrics;

  // 校验协议工厂可用（避免每个连接才发现配置错误）
  {
    std::unique_ptr<Codec> probe = im.MakeCodec();
    if (probe == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "NetServer: unknown protocol"};
    }
  }

#ifndef _WIN32
  if (im.opt.install_signal_handlers) {
    BlockSignalMaskInCurrentThread();  // 子线程继承阻塞，由信号线程 sigwait
  }
#endif

  MetricsRegistry* const reg = im.use_metrics ? &im.registry : nullptr;
  im.io = std::make_unique<EventLoopGroup>(im.opt.io_threads, reg);
  im.io->Start();

  im.running.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(im.mu);
    im.shutdown_done = false;
  }

  // 在 loop i 上启动 Acceptor
  auto start_acceptor_on = [&im](EventLoop* loop, const std::string& addr, bool reuse_port,
                                 std::promise<Result<void>>* out,
                                 std::promise<std::string>* bound_out) {
    auto acc = std::make_unique<Acceptor>(loop, addr);
    acc->SetReusePort(reuse_port);
    Acceptor* const raw = acc.get();
    im.acceptors.push_back(std::move(acc));
    const auto posted = loop->Post([&im, raw, loop, out, bound_out, addr] {
      const Result<void> r = raw->Start(
          [&im, loop](Socket s, const std::string&) { im.OnAccept(loop, std::move(s)); });
      if (bound_out != nullptr) {
        bound_out->set_value(raw->listen_addr());
      }
      out->set_value(r);
    });
    if (!posted.ok()) {
      out->set_value(posted.error());
      if (bound_out != nullptr) {
        bound_out->set_value(addr);
      }
    }
  };

  // 第一个 acceptor：绑定配置地址（端口 0 → 取实际地址）
  {
    EventLoop* const loop0 = im.io->LoopAt(0);
    const bool reuse_port = im.opt.io_threads > 1;
    std::promise<Result<void>> result_p;
    std::promise<std::string> bound_p;
    start_acceptor_on(loop0, im.opt.listen_addr, reuse_port, &result_p, &bound_p);
    im.bound_addr = bound_p.get_future().get();
    const Result<void> r = result_p.get_future().get();
    if (!r.ok()) {
      im.running.store(false);
      im.io->Stop();
      im.io->Join();
      im.io.reset();
      im.acceptors.clear();
      return r.error();
    }
  }

  // 其余 loop：复用实际绑定地址 + SO_REUSEPORT
  for (std::size_t i = 1; i < im.io->size(); ++i) {
    EventLoop* const loop = im.io->LoopAt(i);
    std::promise<Result<void>> result_p;
    start_acceptor_on(loop, im.bound_addr, true, &result_p, nullptr);
    const Result<void> r = result_p.get_future().get();
    if (!r.ok()) {
      im.Shutdown();
      return r.error();
    }
  }

#ifndef _WIN32
  if (im.opt.install_signal_handlers) {
    im.signal_thread_active.store(true);
    void* (*sig_thread)(void*) = [](void* arg) -> void* {
      auto* self = static_cast<Impl*>(arg);
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGINT);
      sigaddset(&set, SIGTERM);
      int sig = 0;
      // 两种唤醒：真实信号（running=true → 由本线程执行 Shutdown），或主线程 Shutdown
      // 结束时 pthread_kill 唤醒（running=false → 直接退出）。
      // 返回后不得再访问 self：主线程可能在 Wait() 返回后析构 NetServer。
      if (sigwait(&set, &sig) == 0 && self->running.load(std::memory_order_acquire)) {
        self->Shutdown();
      }
      return nullptr;
    };
    if (pthread_create(&im.signal_tid, nullptr, sig_thread, &im) != 0) {
      im.signal_thread_active.store(false);
    }
  }
#endif

  return Result<void>();
}

void NetServer::Wait() {
  Impl& im = *impl_;
  std::unique_lock<std::mutex> lock(im.mu);
  im.cv.wait(lock, [&] { return im.shutdown_done; });
}

Result<void> NetServer::GracefulShutdown() {
  if (impl_ == nullptr) {
    return Result<void>();
  }
  impl_->Shutdown();
  return Result<void>();
}

bool NetServer::running() const noexcept {
  return impl_ != nullptr && impl_->running.load(std::memory_order_acquire);
}

std::string NetServer::listen_addr() const {
  return impl_ != nullptr ? impl_->bound_addr : "";
}

std::size_t NetServer::connection_count() const noexcept {
  if (impl_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->connections.size();
}

MetricsRegistry* NetServer::metrics() noexcept {
  if (impl_ == nullptr || !impl_->use_metrics) {
    return nullptr;
  }
  return &impl_->registry;
}

std::string NetServer::RenderMetrics() const {
  if (impl_ == nullptr) {
    return std::string();
  }
  std::string out;
  if (impl_->use_metrics) {
    out += impl_->registry.ExportPrometheus();
  }
  out += PluginRegistry::Instance().CollectExports();
  return out;
}

// ---------------------------------------------------------------------------
// Builder
// ---------------------------------------------------------------------------

NetServer::Builder::Builder(ServerOptions opt) : opt_(std::move(opt)) {}

NetServer::Builder& NetServer::Builder::ApplyConfig(const Config& cfg) {
  if (const auto v = cfg.GetString("server.listen"); v.ok()) {
    opt_.listen_addr = v.value();
  }
  if (const auto v = cfg.GetInt("server.io_threads"); v.ok() && v.value() >= 0) {
    opt_.io_threads = static_cast<std::size_t>(v.value());
  }
  if (const auto v = cfg.GetInt("server.max_connections"); v.ok() && v.value() > 0) {
    opt_.max_connections = static_cast<std::size_t>(v.value());
  }
  if (const auto v = cfg.GetString("server.protocol"); v.ok()) {
    opt_.protocol = v.value();
  }
  if (const auto v = cfg.GetBool("server.install_signal_handlers"); v.ok()) {
    opt_.install_signal_handlers = v.value();
  }
  if (const auto v = cfg.GetInt("connection.write_high_watermark"); v.ok() && v.value() > 0) {
    opt_.write_high_watermark = static_cast<std::size_t>(v.value());
  }
  if (const auto v = cfg.GetInt("connection.write_low_watermark"); v.ok() && v.value() >= 0) {
    opt_.write_low_watermark = static_cast<std::size_t>(v.value());
  }
  if (const auto v = cfg.GetString("connection.backpressure_policy"); v.ok()) {
    const std::string& p = v.value();
    if (p == "reject") {
      opt_.bp_policy = BackpressurePolicy::kReject;
    } else if (p == "drop_oldest") {
      opt_.bp_policy = BackpressurePolicy::kDropOldest;
    } else if (p == "throttle") {
      opt_.bp_policy = BackpressurePolicy::kThrottle;
    } else if (p == "close_slow") {
      opt_.bp_policy = BackpressurePolicy::kCloseSlow;
    }
  }
  if (const auto v = cfg.GetInt("connection.idle_timeout_ms"); v.ok() && v.value() >= 0) {
    opt_.idle_timeout = std::chrono::milliseconds(v.value());
  }
  if (const auto v = cfg.GetInt("shutdown.drain_timeout_ms"); v.ok() && v.value() >= 0) {
    opt_.drain_timeout = std::chrono::milliseconds(v.value());
  }
  if (const auto v = cfg.GetBool("obs.metrics_enabled"); v.ok()) {
    opt_.enable_metrics = v.value();
  }
  return *this;
}

NetServer::Builder& NetServer::Builder::Listen(std::string addr) {
  opt_.listen_addr = std::move(addr);
  return *this;
}
NetServer::Builder& NetServer::Builder::IoThreads(std::size_t n) {
  opt_.io_threads = n;
  return *this;
}
NetServer::Builder& NetServer::Builder::MaxConnections(std::size_t n) {
  opt_.max_connections = n;
  return *this;
}
NetServer::Builder& NetServer::Builder::Protocol(std::string name) {
  opt_.protocol = std::move(name);
  return *this;
}
NetServer::Builder& NetServer::Builder::SetCodecFactory(CodecFactory factory) {
  codec_factory_ = std::move(factory);
  return *this;
}
NetServer::Builder& NetServer::Builder::Backpressure(BackpressurePolicy policy,
                                                     std::size_t high_watermark,
                                                     std::size_t low_watermark) {
  opt_.bp_policy = policy;
  opt_.write_high_watermark = high_watermark;
  opt_.write_low_watermark = low_watermark;
  return *this;
}
NetServer::Builder& NetServer::Builder::IdleTimeout(std::chrono::milliseconds t) {
  opt_.idle_timeout = t;
  return *this;
}
NetServer::Builder& NetServer::Builder::MessageTimeout(std::chrono::milliseconds t) {
  opt_.message_timeout = t;
  return *this;
}
NetServer::Builder& NetServer::Builder::CloseHandshakeTimeout(std::chrono::milliseconds t) {
  opt_.close_handshake_timeout = t;
  return *this;
}
NetServer::Builder& NetServer::Builder::DrainTimeout(std::chrono::milliseconds t) {
  opt_.drain_timeout = t;
  return *this;
}
NetServer::Builder& NetServer::Builder::Metrics(bool enabled) {
  opt_.enable_metrics = enabled;
  return *this;
}
NetServer::Builder& NetServer::Builder::SignalHandlers(bool enabled) {
  opt_.install_signal_handlers = enabled;
  return *this;
}
NetServer::Builder& NetServer::Builder::AddMiddleware(std::shared_ptr<Middleware> mw) {
  middlewares_.push_back(std::move(mw));
  return *this;
}
NetServer::Builder& NetServer::Builder::OnMessage(FrameHandler handler) {
  handler_ = std::move(handler);
  app_handler_ = nullptr;
  return *this;
}
NetServer::Builder& NetServer::Builder::On(AppHandler handler) {
  app_handler_ = std::move(handler);
  handler_ = nullptr;
  return *this;
}
NetServer::Builder& NetServer::Builder::TransportFactory(TransportFactoryFn factory) {
  opt_.transport_factory = std::move(factory);
  return *this;
}
NetServer::Builder& NetServer::Builder::OnClose(Connection::CloseCallback cb) {
  on_close_ = std::move(cb);
  return *this;
}
NetServer::Builder& NetServer::Builder::OnConnect(ConnectCallback cb) {
  on_connect_ = std::move(cb);
  return *this;
}

std::unique_ptr<NetServer> NetServer::Builder::Build() {
  if (app_handler_) {
    handler_ = WrapAppHandler(std::move(app_handler_));
  }
  return std::unique_ptr<NetServer>(new NetServer(opt_, std::move(handler_), std::move(on_close_),
                                                  std::move(on_connect_), std::move(middlewares_),
                                                  std::move(codec_factory_)));
}

}  // namespace netio

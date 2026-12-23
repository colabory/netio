#include "netio/sdk/metrics_endpoint.h"

#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"

namespace netio {

struct MetricsEndpoint::Impl {
  std::string listen_addr_cfg;
  BodyProvider provider;

  std::shared_ptr<EventLoop> loop;
  std::thread thread;
  std::unique_ptr<Acceptor> acceptor;
  std::vector<std::shared_ptr<Connection>> conns;
  std::atomic<bool> running{false};
  std::string bound_addr;

  void OnAccept(EventLoop* loop_raw, Socket sock) {
    auto transport = std::make_unique<TcpTransport>(loop_raw, std::move(sock));
    auto conn = Connection::Create(loop_raw, std::move(transport));
    if (conn == nullptr) {
      return;
    }
    auto req_buf = std::make_shared<std::string>();
    auto responded = std::make_shared<bool>(false);
    conn->SetReadCallback([this, req_buf, responded](Connection* c, BufferView data) {
      if (*responded) {
        return;
      }
      req_buf->append(data.data(), data.size());
      const std::size_t header_end = req_buf->find("\r\n\r\n");
      if (header_end == std::string::npos) {
        if (req_buf->size() > 8192) {
          *responded = true;
          c->GracefulClose();
        }
        return;
      }
      *responded = true;

      // 解析请求行：METHOD SP PATH SP HTTP/1.x
      const std::string& req = *req_buf;
      std::string path = "/";
      const std::size_t sp1 = req.find(' ');
      if (sp1 != std::string::npos) {
        const std::size_t sp2 = req.find(' ', sp1 + 1);
        if (sp2 != std::string::npos) {
          path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        }
      }
      const std::size_t query_pos = path.find('?');
      if (query_pos != std::string::npos) {
        path.resize(query_pos);
      }

      int status = 200;
      std::string body;
      if (path == "/health") {
        body = "OK\n";
      } else {
        body = provider ? provider(path) : std::string();
        if (body.empty()) {
          status = 404;
          body = "not found\n";
        }
      }
      const char* reason = status == 200 ? "OK" : "Not Found";
      std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
      resp += "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n";
      resp += "Content-Length: " + std::to_string(body.size()) + "\r\n";
      resp += "Connection: close\r\n\r\n";
      resp += body;

      const auto r = c->Send(BufferView(resp.data(), resp.size()));
      (void)r;
      c->GracefulClose();  // 排空响应后关闭
    });
    conn->SetCloseCallback([this, conn_raw = conn.get()](Connection*, CloseReason) {
      conns.erase(std::remove_if(conns.begin(), conns.end(),
                                 [conn_raw](const std::shared_ptr<Connection>& p) {
                                   return p.get() == conn_raw;
                                 }),
                  conns.end());
    });
    conns.push_back(std::move(conn));
  }
};

MetricsEndpoint::MetricsEndpoint(std::string listen_addr, BodyProvider provider)
    : impl_(std::make_unique<Impl>()) {
  impl_->listen_addr_cfg = std::move(listen_addr);
  impl_->provider = std::move(provider);
}

MetricsEndpoint::~MetricsEndpoint() {
  Stop();
}

Result<void> MetricsEndpoint::Start() {
  Impl& im = *impl_;
  if (im.loop != nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "MetricsEndpoint already started"};
  }
  im.loop = std::make_shared<EventLoop>();
  im.thread = std::thread([loop = im.loop] { loop->Run(); });

  std::promise<Result<void>> started;
  Impl* const imp = &im;
  EventLoop* const loop_raw = im.loop.get();
  const auto posted = im.loop->Post([imp, loop_raw, &started] {
    imp->acceptor = std::make_unique<Acceptor>(loop_raw, imp->listen_addr_cfg);
    const Result<void> r = imp->acceptor->Start(
        [imp, loop_raw](Socket s, const std::string&) { imp->OnAccept(loop_raw, std::move(s)); });
    if (r.ok()) {
      imp->bound_addr = imp->acceptor->listen_addr();
    }
    started.set_value(r);
  });
  if (!posted.ok()) {
    im.loop->Stop();
    im.thread.join();
    im.loop.reset();
    return posted.error();
  }
  const Result<void> r = started.get_future().get();
  if (!r.ok()) {
    im.loop->Stop();
    im.thread.join();
    im.loop.reset();
    return r.error();
  }
  im.running.store(true, std::memory_order_release);
  return Result<void>();
}

void MetricsEndpoint::Stop() {
  Impl& im = *impl_;
  if (im.loop == nullptr) {
    return;
  }
  Impl* const imp = &im;
  const auto posted = im.loop->Post([imp] {
    if (imp->acceptor != nullptr) {
      imp->acceptor->Stop();
      imp->acceptor.reset();
    }
    for (auto& c : imp->conns) {
      c->Close();
    }
    imp->conns.clear();
    imp->loop->Stop();
  });
  (void)posted;
  if (im.thread.joinable()) {
    im.thread.join();
  }
  im.loop.reset();
  im.running.store(false, std::memory_order_release);
}

std::string MetricsEndpoint::listen_addr() const {
  if (impl_ != nullptr && !impl_->bound_addr.empty()) {
    return impl_->bound_addr;
  }
  return impl_ != nullptr ? impl_->listen_addr_cfg : std::string();
}

bool MetricsEndpoint::running() const noexcept {
  return impl_ != nullptr && impl_->running.load(std::memory_order_acquire);
}

}  // namespace netio

#include "netio/tls/tls_context.h"

#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace netio {

namespace {

SSL_CTX* MakeCtx(const SSL_METHOD* method) {
  SSL_CTX* const ctx = SSL_CTX_new(method);
  if (ctx != nullptr) {
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
  }
  return ctx;
}

// ALPN 线格式：[len][proto]...
bool BuildAlpnWire(const std::vector<std::string>& protocols, std::vector<unsigned char>* out) {
  out->clear();
  for (const auto& p : protocols) {
    if (p.empty() || p.size() > 255) {
      return false;
    }
    out->push_back(static_cast<unsigned char>(p.size()));
    out->insert(out->end(), p.begin(), p.end());
  }
  return !out->empty();
}

int AlpnSelectCallback(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen,
                       const unsigned char* in, unsigned int inlen, void* arg) {
  const auto* server_wire = static_cast<const std::vector<unsigned char>*>(arg);
  if (server_wire == nullptr || server_wire->empty()) {
    return SSL_TLSEXT_ERR_NOACK;
  }
  if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, server_wire->data(),
                            static_cast<unsigned int>(server_wire->size()), in,
                            inlen) == OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_OK;
  }
  return SSL_TLSEXT_ERR_NOACK;  // 无交集：不协商 ALPN，握手继续
}

}  // namespace

namespace {

// 每代 SSL_CTX 独立持有 ALPN 线格式存储（回调 arg 指向稳定地址）。
struct CtxState {
  SSL_CTX* ctx = nullptr;
  std::vector<unsigned char> alpn_wire;
  ~CtxState() {
    if (ctx != nullptr) {
      SSL_CTX_free(ctx);
    }
  }
};

}  // namespace

struct TlsContext::Impl {
  mutable std::mutex mu;
  std::shared_ptr<CtxState> current;
  std::vector<std::shared_ptr<CtxState>> retired;  // 旧 SSL_CTX 保留至析构（并发 SSL_new 安全）
  Options base_opt;
  bool is_server = false;
  bool enable_session_reuse = true;
  std::string server_name;
  std::unordered_map<std::string, SSL_SESSION*> sessions;  // 客户端：server_name → 会话

  ~Impl() {
    for (auto& kv : sessions) {
      if (kv.second != nullptr) {
        SSL_SESSION_free(kv.second);
      }
    }
    sessions.clear();
  }

  // 接管调用方转移的会话引用（替换旧缓存时释放旧引用）。
  void StoreSession(SSL_SESSION* sess) {
    if (sess == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu);
    const std::string key = server_name;
    const auto it = sessions.find(key);
    if (it != sessions.end()) {
      SSL_SESSION_free(it->second);
      it->second = sess;
    } else {
      sessions.emplace(key, sess);
    }
  }
};

namespace {

// 客户端新会话回调（TLS1.2 会话/票据与 TLS1.3 NewSessionTicket 均由此进入）：
// 为应用缓存增加一份自有引用，OpenSSL 内部照常处理（返回 0）。
int ClientNewSessionCallback(SSL* ssl, SSL_SESSION* sess) {
  SSL_CTX* const ctx = SSL_get_SSL_CTX(ssl);
  auto* const impl = static_cast<TlsContext::Impl*>(SSL_CTX_get_app_data(ctx));
  if (impl == nullptr || !impl->enable_session_reuse || sess == nullptr) {
    return 0;
  }
  impl->StoreSession(sess);
  return 1;  // 接管该引用（OpenSSL 不再加入内部缓存/释放它）
}

Result<std::shared_ptr<CtxState>> BuildServerState(const TlsContext::Options& opt,
                                                   bool enable_session_reuse) {
  if (opt.cert_file.empty() || opt.key_file.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS server: cert_file/key_file required"};
  }
  auto state = std::make_shared<CtxState>();
  state->ctx = MakeCtx(TLS_server_method());
  if (state->ctx == nullptr) {
    return Error{ErrorCode::kSystemError, 0, "TLS: SSL_CTX_new failed"};
  }
  if (SSL_CTX_use_certificate_chain_file(state->ctx, opt.cert_file.c_str()) != 1) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS: cannot load certificate chain"};
  }
  if (SSL_CTX_use_PrivateKey_file(state->ctx, opt.key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS: cannot load private key"};
  }
  if (SSL_CTX_check_private_key(state->ctx) != 1) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS: private key does not match certificate"};
  }
  // T219：mTLS——要求并验证客户端证书（无证书/验证失败则握手失败）。
  if (opt.require_client_cert) {
    if (!opt.ca_file.empty()) {
      if (SSL_CTX_load_verify_locations(state->ctx, opt.ca_file.c_str(), nullptr) != 1) {
        return Error{ErrorCode::kInvalidArgument, 0, "TLS server: cannot load CA file"};
      }
    } else if (SSL_CTX_set_default_verify_paths(state->ctx) != 1) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS server: cannot load default CA paths"};
    }
    SSL_CTX_set_verify(state->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  }
  // T219：ALPN 服务端选择回调（按服务端偏好顺序选首个交集）。
  if (!opt.alpn_protocols.empty()) {
    if (!BuildAlpnWire(opt.alpn_protocols, &state->alpn_wire)) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS server: invalid ALPN protocol list"};
    }
    SSL_CTX_set_alpn_select_cb(state->ctx, AlpnSelectCallback, &state->alpn_wire);
  }
  // T2xx：会话复用（服务端会话缓存 + 会话票据；TLS1.2 会使用 session id context）。
  if (enable_session_reuse) {
    static constexpr unsigned char kSidCtx[] = "netio-tls";
    SSL_CTX_set_session_cache_mode(state->ctx, SSL_SESS_CACHE_SERVER);
    (void)SSL_CTX_set_session_id_context(state->ctx, kSidCtx, sizeof(kSidCtx) - 1);
  } else {
    SSL_CTX_set_options(state->ctx, SSL_OP_NO_TICKET);
    SSL_CTX_set_session_cache_mode(state->ctx, SSL_SESS_CACHE_OFF);
    (void)SSL_CTX_set_num_tickets(state->ctx, 0);  // TLS1.3 下 NO_TICKET 不阻止发票据，需显式置 0
  }
  return Result<std::shared_ptr<CtxState>>(std::move(state));
}

Result<std::shared_ptr<CtxState>> BuildClientState(const TlsContext::Options& opt,
                                                   TlsContext::Impl* impl) {
  auto state = std::make_shared<CtxState>();
  state->ctx = MakeCtx(TLS_client_method());
  if (state->ctx == nullptr) {
    return Error{ErrorCode::kSystemError, 0, "TLS: SSL_CTX_new failed"};
  }
  if (!opt.cert_file.empty() && !opt.key_file.empty()) {
    if (SSL_CTX_use_certificate_chain_file(state->ctx, opt.cert_file.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(state->ctx, opt.key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS client: cannot load client certificate"};
    }
  }
  if (opt.verify_peer) {
    SSL_CTX_set_verify(state->ctx, SSL_VERIFY_PEER, nullptr);
    if (!opt.ca_file.empty()) {
      if (SSL_CTX_load_verify_locations(state->ctx, opt.ca_file.c_str(), nullptr) != 1) {
        return Error{ErrorCode::kInvalidArgument, 0, "TLS client: cannot load CA file"};
      }
    } else if (SSL_CTX_set_default_verify_paths(state->ctx) != 1) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS client: cannot load default CA paths"};
    }
  } else {
    SSL_CTX_set_verify(state->ctx, SSL_VERIFY_NONE, nullptr);
  }
  // T219：ALPN 客户端提议（按偏好顺序）。
  if (!opt.alpn_protocols.empty()) {
    if (!BuildAlpnWire(opt.alpn_protocols, &state->alpn_wire)) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS client: invalid ALPN protocol list"};
    }
    if (SSL_CTX_set_alpn_protos(state->ctx, state->alpn_wire.data(),
                                static_cast<unsigned int>(state->alpn_wire.size())) != 0) {
      return Error{ErrorCode::kInvalidArgument, 0, "TLS client: SSL_CTX_set_alpn_protos failed"};
    }
  }
  // T2xx：客户端会话缓存（应用自管，关闭 OpenSSL 内部客户端缓存；新会话经回调进入）。
  if (opt.enable_session_reuse) {
    SSL_CTX_set_session_cache_mode(state->ctx,
                                   SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
    SSL_CTX_set_app_data(state->ctx, impl);
    SSL_CTX_sess_set_new_cb(state->ctx, ClientNewSessionCallback);
  } else {
    SSL_CTX_set_session_cache_mode(state->ctx, SSL_SESS_CACHE_OFF);
  }
  return Result<std::shared_ptr<CtxState>>(std::move(state));
}

}  // namespace

TlsContext::TlsContext(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

TlsContext::~TlsContext() = default;

void* TlsContext::native_handle() const noexcept {
  if (impl_ == nullptr) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->current != nullptr ? impl_->current->ctx : nullptr;
}

void TlsContext::ApplyToSsl(void* ssl) const {
  if (impl_ == nullptr || ssl == nullptr) {
    return;
  }
  auto* const s = static_cast<SSL*>(ssl);
  if (SSL_is_server(s) != 0) {
    return;
  }
  const std::string server_name = impl_->server_name;
  if (!server_name.empty()) {
    // 等价于 SSL_set_tlsext_host_name 宏（直接调 SSL_ctrl 避免宏内 C 风格强转触发
    // -Wold-style-cast）。
    SSL_ctrl(s, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name,
             const_cast<char*>(server_name.c_str()));  // SNI（失败不致命）
    X509_VERIFY_PARAM* const param = SSL_get0_param(s);
    if (param != nullptr) {
      X509_VERIFY_PARAM_set1_host(param, server_name.c_str(), server_name.size());
    }
  }
  if (impl_->enable_session_reuse) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = impl_->sessions.find(server_name);
    if (it != impl_->sessions.end() && it->second != nullptr) {
      (void)SSL_set_session(s, it->second);  // 会话不可复用/过期时 OpenSSL 自动回退全新握手
    }
  }
}

void TlsContext::OnHandshakeComplete(void* ssl) const {
  if (impl_ == nullptr || ssl == nullptr || impl_->is_server || !impl_->enable_session_reuse) {
    return;
  }
  auto* const s = static_cast<SSL*>(ssl);
  if (SSL_is_server(s) != 0) {
    return;
  }
  // TLS1.3：握手完成时尚未收到 NewSessionTicket，占位会话不可复用；会话一律由 new session
  // 回调（票据到达时）进入缓存。TLS1.2 在此直接获取握手建立的会话。
  if (SSL_version(s) >= TLS1_3_VERSION) {
    return;
  }
  SSL_SESSION* const sess = SSL_get1_session(s);
  if (sess == nullptr) {
    return;
  }
  if (SSL_SESSION_is_resumable(sess) == 1) {
    impl_->StoreSession(sess);
  }
  SSL_SESSION_free(sess);
}

std::size_t TlsContext::cached_session_count() const noexcept {
  if (impl_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->sessions.size();
}

std::string TlsContext::SelectedAlpn(const void* ssl) {
  if (ssl == nullptr) {
    return std::string();
  }
  const unsigned char* data = nullptr;
  unsigned int len = 0;
  SSL_get0_alpn_selected(static_cast<const SSL*>(ssl), &data, &len);
  if (data == nullptr || len == 0) {
    return std::string();
  }
  return std::string(reinterpret_cast<const char*>(data), len);
}

Result<std::shared_ptr<TlsContext>> TlsContext::CreateServer(const Options& opt) {
  if (opt.cert_file.empty() || opt.key_file.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS server: cert_file/key_file required"};
  }
  auto impl = std::make_unique<Impl>();
  impl->is_server = true;
  impl->enable_session_reuse = opt.enable_session_reuse;
  impl->base_opt = opt;
  auto built = BuildServerState(opt, opt.enable_session_reuse);
  if (!built.ok()) {
    return built.error();
  }
  impl->current = built.value();
  return Result<std::shared_ptr<TlsContext>>(
      std::shared_ptr<TlsContext>(new TlsContext(std::move(impl))));
}

Result<std::shared_ptr<TlsContext>> TlsContext::CreateClient(const Options& opt) {
  auto impl = std::make_unique<Impl>();
  impl->is_server = false;
  impl->enable_session_reuse = opt.enable_session_reuse;
  impl->server_name = opt.server_name;
  impl->base_opt = opt;
  auto built = BuildClientState(opt, impl.get());
  if (!built.ok()) {
    return built.error();
  }
  impl->current = built.value();
  return Result<std::shared_ptr<TlsContext>>(
      std::shared_ptr<TlsContext>(new TlsContext(std::move(impl))));
}

Result<void> TlsContext::ReloadCertificates(const std::string& cert_file,
                                            const std::string& key_file) {
  if (impl_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "TlsContext: null impl"};
  }
  if (cert_file.empty() || key_file.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "TLS reload: cert_file/key_file required"};
  }
  Options opt;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    opt = impl_->base_opt;
  }
  opt.cert_file = cert_file;
  opt.key_file = key_file;

  Result<std::shared_ptr<CtxState>> built = Error{ErrorCode::kInvalidState, 0, "TLS reload"};
  if (impl_->is_server) {
    built = BuildServerState(opt, impl_->enable_session_reuse);
  } else {
    built = BuildClientState(opt, impl_.get());
  }
  if (!built.ok()) {
    return built.error();  // 校验/加载失败：旧配置保持不变
  }
  std::shared_ptr<CtxState> next = built.value();
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->base_opt.cert_file = cert_file;
  impl_->base_opt.key_file = key_file;
  if (impl_->current != nullptr) {
    impl_->retired.push_back(impl_->current);  // 保留旧 SSL_CTX：进行中的握手/连接继续使用
  }
  impl_->current = std::move(next);
  return Result<void>();
}

}  // namespace netio

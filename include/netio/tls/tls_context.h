// NetIO optional module: netio/tls/tls_context.h (T104/T219)
// TLS 上下文（证书/验证配置；封装 OpenSSL SSL_CTX）。可选模块：仅在 -DNETIO_WITH_TLS=ON 时构建。
// T219：SNI（server_name + 主机名校验）、ALPN（alpn_protocols 协商）、mTLS（require_client_cert）。
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "netio/base/error.h"

namespace netio {

class TlsContext {
 public:
  struct Options {
    std::string cert_file;  // 服务端：PEM 证书链；客户端双向认证时为客户端证书
    std::string key_file;   // 对应 PEM 私钥
    bool verify_peer = false;  // 客户端：是否验证服务端证书
    std::string ca_file;       // verify_peer=true 或 require_client_cert=true 时受信
                               // CA（PEM）；空则使用系统默认 CA
    // T219：客户端 SNI 主机名；verify_peer=true 时同时作为证书主机名校验目标。
    std::string server_name;
    // T219：ALPN 协议列表。客户端按偏好顺序提议；服务端按本列表顺序选择首个交集。
    std::vector<std::string> alpn_protocols;
    // T219：服务端要求并验证客户端证书（mTLS；客户端须在 cert_file/key_file 提供证书）。
    bool require_client_cert = false;
    // T2xx：会话复用。服务端启用会话票据/缓存；客户端按 server_name 缓存并复用上次会话
    // （进程内、按 TlsContext 实例范围）。设为 false 可强制每次全新握手。
    bool enable_session_reuse = true;
  };

  // 服务端上下文：必须提供 cert_file + key_file；require_client_cert=true 时验证客户端证书（CA 来自
  // ca_file/默认路径）。
  static Result<std::shared_ptr<TlsContext>> CreateServer(const Options& opt);
  // 客户端上下文：verify_peer=false（测试/内网）或 verify_peer=true + ca_file（+ 可选 server_name
  // 主机名校验）。
  static Result<std::shared_ptr<TlsContext>> CreateClient(const Options& opt);

  ~TlsContext();
  TlsContext(const TlsContext&) = delete;
  TlsContext& operator=(const TlsContext&) = delete;

  // 内部句柄：SSL_CTX*（供 TlsTransport 使用，外部勿转换）。
  void* native_handle() const noexcept;

  // 对新建 SSL* 应用连接级配置（客户端 SNI / 主机名校验参数；TlsTransport 内部调用）。
  void ApplyToSsl(void* ssl) const;

  // 握手完成后查询协商到的 ALPN 协议（未协商返回空串；TlsTransport 内部调用）。
  static std::string SelectedAlpn(const void* ssl);

  // T2xx 证书/密钥热加载：以新证书/密钥重建 SSL_CTX 并原子切换（新连接使用新证书；
  // 旧上下文保留至本对象析构，已建立/进行中的连接不受影响）；沿用创建时的其他选项
  // （mTLS/ALPN/会话复用等）。文件加载或私钥校验失败返回错误且旧配置保持不变。
  Result<void> ReloadCertificates(const std::string& cert_file, const std::string& key_file);

  // T2xx 握手完成通知（TlsTransport 内部调用；客户端借此缓存可复用会话，服务端为 no-op）。
  void OnHandshakeComplete(void* ssl) const;

  // T2xx 已缓存的可复用会话数量（按 server_name 去重；测试/观测用）。
  std::size_t cached_session_count() const noexcept;

  // 内部实现（pimpl；实现文件与 OpenSSL 回调使用，外部勿依赖其布局）。
  struct Impl;

 private:
  explicit TlsContext(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace netio

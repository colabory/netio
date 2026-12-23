// NetIO public API: netio/protocol/websocket_codec.h (T204/T207/T217)
// RFC6455 WebSocket 编解码器（自实现 SHA1 + Base64，零外部依赖）：
//  服务端：Upgrade 请求 → WsUpgradeMessage(accept[, subprotocol])；WsAcceptResponse → 101 响应；
//         客户端掩码帧 → WsMessage（分片合并、控制帧、UTF-8/关闭校验）；WsMessage →
//         服务端不掩码帧。
//  客户端（T217）：WsClientHandshakeRequest → GET 升级请求（自动生成随机 Sec-WebSocket-Key）；
//         101 响应校验（Accept key / 子协议）后静默进入数据阶段；WsMessage → 客户端掩码帧；
//         服务端帧 → WsMessage（服务器不得掩码）。
//  子协议协商：服务端 Options::subprotocol 非空且客户端列表包含它时回显 Sec-WebSocket-Protocol。
// 边界：不支持 permessage-deflate 压缩扩展（保持零外部依赖）；不校验 Sec-WebSocket-Extensions。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "netio/protocol/codec.h"

namespace netio {

// RFC6455 accept key：Base64(SHA1(client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))。
std::string WebSocketAcceptKey(std::string_view client_key);

// 对端发来的 WebSocket 升级请求（握手完成，附应返回的 Sec-WebSocket-Accept）。
class WsUpgradeMessage final : public Message {
 public:
  explicit WsUpgradeMessage(std::string accept_key) : accept(std::move(accept_key)) {}
  WsUpgradeMessage(std::string accept_key, std::string selected_subprotocol)
      : accept(std::move(accept_key)), subprotocol(std::move(selected_subprotocol)) {}
  WsUpgradeMessage(std::string accept_key, std::string selected_subprotocol, std::string ext)
      : accept(std::move(accept_key)),
        subprotocol(std::move(selected_subprotocol)),
        extension(std::move(ext)) {}
  std::string accept;
  std::string subprotocol;  // 服务端选中并回显的子协议（空 = 未协商）
  std::string extension;  // 协商的扩展响应值（如 permessage-deflate…；空 = 未协商）
};

// 服务端 101 Switching Protocols 响应（由统一 Handler 层自动回复）。
class WsAcceptResponse final : public Message {
 public:
  explicit WsAcceptResponse(std::string accept_key) : accept(std::move(accept_key)) {}
  WsAcceptResponse(std::string accept_key, std::string selected_subprotocol)
      : accept(std::move(accept_key)), subprotocol(std::move(selected_subprotocol)) {}
  WsAcceptResponse(std::string accept_key, std::string selected_subprotocol, std::string ext)
      : accept(std::move(accept_key)),
        subprotocol(std::move(selected_subprotocol)),
        extension(std::move(ext)) {}
  std::string accept;
  std::string subprotocol;  // 非空时输出 Sec-WebSocket-Protocol 头
  std::string extension;    // 非空时输出 Sec-WebSocket-Extensions 头
};

// 客户端握手请求（T217）：编码为 GET 升级请求；Sec-WebSocket-Key 取自客户端 codec。
class WsClientHandshakeRequest final : public Message {
 public:
  WsClientHandshakeRequest(std::string host_name, std::string request_target = "/")
      : host(std::move(host_name)), target(std::move(request_target)) {}
  WsClientHandshakeRequest(std::string host_name, std::string request_target,
                           std::vector<std::string> offered_subprotocols)
      : host(std::move(host_name)),
        target(std::move(request_target)),
        subprotocols(std::move(offered_subprotocols)) {}
  std::string host;
  std::string target;
  std::vector<std::string> subprotocols;  // 非空时输出 Sec-WebSocket-Protocol 提议列表
};

enum class WsOpcode : std::uint8_t {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xA,
};

class WsMessage final : public Message {
 public:
  WsMessage() = default;
  WsMessage(WsOpcode op, std::string data) : opcode(op), payload(std::move(data)) {}
  WsOpcode opcode = WsOpcode::kText;
  std::string payload;
};

class WebSocketServerCodec final : public Codec {
 public:
  struct Options {
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_frame_bytes = std::size_t{4} * 1024 * 1024;
    // T217：服务端支持的子协议（空 = 不协商）。客户端提供列表包含它时在 101 响应回显该头。
    std::string subprotocol;
    // T222：permessage-deflate 压缩扩展（仅当编译开启 NETIO_WITH_ZLIB 时生效；
    // 采用无上下文接管模式：双方每条消息前重置压缩状态）。客户端未提议则不启用。
    bool enable_permessage_deflate = false;
  };

  // 内部共享状态（协商结果 / 关闭握手状态；跨同实例 Decoder 与 Encoder 共享）。
  struct Shared;

  WebSocketServerCodec();
  explicit WebSocketServerCodec(Options opt);

  std::string_view name() const noexcept override { return "websocket"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;
  const Options& options() const noexcept { return opt_; }
  // 服务端优雅关闭通知：Close 帧 code=1001（going away），并标记关闭握手已发起
  // （随后收到对端 Close 时解码器静默消费、等待对端关闭 TCP）。
  std::string CloseNotifyMessage() const override;
  // T223：写出 Close(1001) 后等待对端 Close/EOF（超时由 NetServer close_handshake_timeout
  // 强制关闭）。
  bool WaitsForPeerClose() const override { return true; }

 private:
  Options opt_;
  std::shared_ptr<Shared> shared_;
};

// WebSocket 客户端 codec（T217）：每连接实例；内部随机生成 Sec-WebSocket-Key（可用 Options
// 指定以便测试）。
class WebSocketClientCodec final : public Codec {
 public:
  struct Options {
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_frame_bytes = std::size_t{4} * 1024 * 1024;
    std::string client_key;  // 空 = 构造时随机生成（16 字节随机数的 Base64）
    std::vector<std::string> subprotocols;  // 期望的子协议（服务端回显值必须属于本列表）
    // T222：在握手请求中提议 permessage-deflate（仅当编译开启 NETIO_WITH_ZLIB 时生效）。
    bool enable_permessage_deflate = false;
  };

  // 内部共享状态（key / 子协议 / 掩码种子；跨同实例的 Decoder 与 Encoder 共享）。
  struct Shared;

  WebSocketClientCodec();
  explicit WebSocketClientCodec(Options opt);

  std::string_view name() const noexcept override { return "websocket_client"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;

  const std::string& client_key() const noexcept;
  // 握手成功后协商到的子协议（空 = 未协商）；须在 101 响应处理后读取。
  std::string selected_subprotocol() const;

  // 客户端优雅关闭通知：掩码 Close 帧 code=1000（normal closure）。
  std::string CloseNotifyMessage() const override;

 private:
  std::shared_ptr<Shared> shared_;
  Options opt_;
};

}  // namespace netio

// NetIO public API: netio/protocol/codec.h (T042)
// 编解码抽象：字节流 ↔ 帧 ↔ 应用消息。Codec 是扩展点（窄虚接口）；
// 每个连接从 Codec 创建自己的 Decoder/Encoder 实例。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "netio/base/error.h"
#include "netio/memory/buffer.h"
#include "netio/memory/buffer_view.h"

namespace netio {

class Message {
 public:
  virtual ~Message() = default;
};
using MessagePtr = std::unique_ptr<Message>;

// 通用字节载荷消息（参考 Codec 使用；业务可派生自定义消息类型）。
class ByteMessage final : public Message {
 public:
  ByteMessage() = default;
  explicit ByteMessage(std::string data) : payload(std::move(data)) {}
  std::string payload;
};

// 缓冲池承载载荷的字节消息（T2xx BufferPool 接入 UDP 载荷）：
// 载荷存放在 Buffer 中——<= 256B 走内联区（零堆分配），更大载荷经 BufferPool 分尺寸等级取块。
// UDP 统一层（UdpServer/UdpServerGroup）把每个数据报包装为本类型交给 AppHandler；
// RequestContext::Reply 同时接受 ByteMessage 与 BufferMessage（两者可混用）。
class BufferMessage final : public Message {
 public:
  BufferMessage() = default;
  explicit BufferMessage(Buffer buf) : buffer(std::move(buf)) {}
  BufferView payload() const noexcept { return buffer.ReadableView(); }
  Buffer buffer;
};

// 解码器（每连接一个，非线程安全，仅在所属 EventLoop 线程使用）。
class Decoder {
 public:
  enum class Status : std::uint8_t {
    kNeedMore,  // 数据不足（已内部缓存），等待更多字节
    kFrame,  // 解出一帧：message 非空；调用方应继续 Feed(BufferView{}) 直到 kNeedMore
    kError,  // 可恢复协议错误（如长度非法）
    kFatal,  // 致命错误：必须断开连接（帧超长 / 配置非法）
  };

  struct Result {
    Status status = Status::kNeedMore;
    MessagePtr message;
    Error error{};
  };

  virtual ~Decoder() = default;

  // 追加 input（拷贝到内部缓冲）并尝试解析至多一帧；空视图用于排空已缓存数据。
  virtual Result Feed(BufferView input) = 0;

  // 清空内部缓冲（连接重置/流损坏后）。
  virtual void Reset() = 0;

  virtual std::size_t buffered_bytes() const noexcept = 0;

  // 协议感知错误响应（可选，T206）：Feed 返回 kError/kFatal 时由服务端写出这些原始字节后优雅关闭；
  // 默认空 = 直接断开（如 LengthField/Line）。HTTP 返回 400/413/501；WebSocket 握手期返回
  // 400/426、握手后返回 Close 帧（1002/1007/1009）。
  virtual std::string ErrorResponse(const Error& err) {
    (void)err;
    return std::string();
  }
};

// 编码器（每连接一个）。
class Encoder {
 public:
  virtual ~Encoder() = default;

  // 将 msg 编码为帧字节并追加到 out。失败返回错误且不修改 out。
  virtual Error Encode(const Message& msg, std::string* out) = 0;
};

// 编解码器工厂：按名字注册到 ProtocolRegistry（T045）。
class Codec {
 public:
  virtual ~Codec() = default;

  virtual std::string_view name() const noexcept = 0;
  virtual std::unique_ptr<Decoder> NewDecoder() const = 0;
  virtual std::unique_ptr<Encoder> NewEncoder() const = 0;
  virtual const char* content_type() const noexcept { return "application/octet-stream"; }

  // 服务端优雅关闭时发送的协议通知字节（可选，T207）：默认空；WebSocket 返回 Close(1001) 帧。
  virtual std::string CloseNotifyMessage() const { return std::string(); }

  // 优雅关闭时写出 CloseNotifyMessage() 后是否等待对端协议层关闭确认（T223，如 WebSocket
  // Close 握手：等待对端 Close 回复/EOF，超时由 NetServer::close_handshake_timeout 强制关闭）。
  // false（默认）= 写出后立即 GracefulClose（半关闭发送 FIN 并关闭）。
  virtual bool WaitsForPeerClose() const { return false; }
};

}  // namespace netio

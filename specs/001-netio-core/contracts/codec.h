// NetIO public contract: codec.h / pipeline.h / protocol_registry.h
// 实现时落地到 include/netio/protocol/
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "buffer.h"
#include "connection.h"
#include "error.h"

namespace netio {

class Connection;

// ---- 消息基类 ----
class Message {
 public:
  virtual ~Message() = default;
};
using MessagePtr = std::unique_ptr<Message>;

// ---- Codec：编解码抽象（每连接一个实例，或 Codec::Clone() 派生每连接实例） ----
class Decoder {
 public:
  enum class Status : std::uint8_t { kNeedMore, kFrame, kError, kFatal };

  struct Result {
    Status status = Status::kNeedMore;
    MessagePtr message;           // kFrame 时非空
    Error error{};                // kError/kFatal 时有效
  };

  virtual ~Decoder() = default;
  // 输入一段新到达字节；实现负责半包缓存与出帧循环。
  // 返回 kFrame 时 message 非空；调用方应继续调用直到非 kFrame / 输入耗尽。
  virtual Result Feed(BufferView input) = 0;
  // 当 input 仍剩字节时可循环 Feed；实现提供 HasBuffered() 以便检测残留。
  virtual bool HasBuffered() const noexcept = 0;
};

class Encoder {
 public:
  virtual ~Encoder() = default;
  // 将消息编码进 out（追加写）；不得分配除 out 扩容外的内存（热路径约定）。
  virtual Error Encode(const Message& msg, Buffer* out) = 0;
};

class Codec {
 public:
  virtual ~Codec() = default;
  virtual std::string_view name() const noexcept = 0;
  virtual std::unique_ptr<Decoder> NewDecoder() const = 0;  // 每连接一个
  virtual std::unique_ptr<Encoder> NewEncoder() const = 0;
  virtual const char* content_type() const noexcept { return "application/octet-stream"; }
};

// ---- 参考实现：LengthFieldCodec ----
struct LengthFieldConfig {
  std::uint32_t length_offset = 0;      // 长度字段起始偏移
  std::uint32_t length_size = 4;        // 1 / 2 / 4 / 8
  bool big_endian = true;
  std::int32_t length_adjustment = 0;   // 帧总长 = 长度字段值 + adjustment
  std::uint32_t max_frame_size = 16u * 1024 * 1024;
  std::uint32_t length_field_end() const noexcept {
    return length_offset + length_size;
  }
};

class LengthFieldCodec final : public Codec {
 public:
  explicit LengthFieldCodec(LengthFieldConfig cfg = {});
  std::string_view name() const noexcept override { return "length_field"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;
};

// 行分隔码（'\n'）示例实现
class LineCodec final : public Codec {
 public:
  explicit LineCodec(std::uint32_t max_line_size = 64 * 1024);
  std::string_view name() const noexcept override { return "line"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;
};

// ---- Pipeline / Middleware ----
class Middleware {
 public:
  virtual ~Middleware() = default;
  // 返回 Error：短路并触发错误处理；返回 kOk 继续下一个。
  virtual Error OnRead(Connection* conn, MessagePtr msg, MessagePtr* out) {
    *out = std::move(msg);
    return {};
  }
  virtual Error OnWrite(Connection* conn, MessagePtr msg, MessagePtr* out) {
    *out = std::move(msg);
    return {};
  }
  virtual void OnClose(Connection* conn, CloseReason reason) {}
};

class Pipeline {
 public:
  static constexpr std::size_t kMaxStages = 32;

  // 添加中间件（按注册顺序入站执行；出站逆序）。shared=true 时跨连接共享实例。
  Result<void> AddInbound(std::shared_ptr<Middleware> mw, bool shared = true);
  Result<void> AddOutbound(std::shared_ptr<Middleware> mw, bool shared = true);
  // 设置编解码器（必须是每连接实例；由 Pipeline 持有）。
  void SetCodec(std::unique_ptr<Codec> codec);

  // 最终处理器：解码后的消息交给 handler。
  using Handler = std::function<Error(Connection*, MessagePtr)>;
  void SetHandler(Handler handler);

  // 由 Connection 在 loop 线程调用。
  void FireRead(BufferView bytes);
  Error FireWrite(MessagePtr msg);
  void FireClose(CloseReason reason);

 private:
  friend class Connection;
  struct Stage;
  std::vector<Stage> inbound_;
  std::vector<Stage> outbound_;
  std::unique_ptr<Decoder> decoder_;
  std::unique_ptr<Encoder> encoder_;
  Handler handler_;
};

// ---- Session：应用层会话（请求-响应、心跳、空闲） ----
class Session {
 public:
  using ResponseCallback = std::function<void(MessagePtr)>;

  virtual ~Session() = default;
  virtual void OnOpen(Connection* conn) {}
  virtual void OnMessage(Connection* conn, MessagePtr msg) {}
  virtual void OnClose(Connection* conn, CloseReason reason) {}
  virtual void OnIdleTimeout(Connection* conn) {}

  // 请求-响应：msg 含 request_id；超时后调用 cb 并给出 kTimeout 错误。
  virtual Error Request(MessagePtr msg, ResponseCallback cb,
                        std::chrono::milliseconds timeout) = 0;

  void SetIdleTimeout(std::chrono::milliseconds timeout);
  void SetHeartbeatInterval(std::chrono::milliseconds interval);
};

// ---- ProtocolRegistry：按名称注册 Codec 工厂 ----
class ProtocolRegistry {
 public:
  using Factory = std::function<std::unique_ptr<Codec>(const void* config)>;

  static ProtocolRegistry& Instance();
  Result<void> Register(std::string name, Factory factory);
  Result<std::unique_ptr<Codec>> Create(std::string_view name,
                                        const void* config) const;
  bool Contains(std::string_view name) const;
};

}  // namespace netio

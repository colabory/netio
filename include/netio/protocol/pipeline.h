// NetIO public API: netio/protocol/pipeline.h (T046)
// 连接管线：字节流 → Decoder → 入站中间件链 → Handler；
// 发送消息 → 出站中间件链（逆序）→ Encoder → 字节串。
// 一个 Pipeline 实例属于一个连接（持有该连接的 Decoder/Encoder），非线程安全。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "netio/base/error.h"
#include "netio/memory/buffer_view.h"
#include "netio/protocol/codec.h"

namespace netio {

class Connection;
class MetricsRegistry;

// 中间件（策略扩展点）：可修改消息、短路返回错误；shared 实例可跨连接共享（须无状态或自带同步）。
class Middleware {
 public:
  virtual ~Middleware() = default;
  // 入站：msg 所有权移交，结果写入 *out。
  virtual Error OnRead(MessagePtr msg, MessagePtr* out) {
    *out = std::move(msg);
    return Error{};
  }
  // 出站：同上（按注册逆序执行）。
  virtual Error OnWrite(MessagePtr msg, MessagePtr* out) {
    *out = std::move(msg);
    return Error{};
  }
  virtual void OnClose() {}
};

// 便捷适配：用函数构造中间件。
class FunctionMiddleware final : public Middleware {
 public:
  using ReadFn = std::function<Error(MessagePtr, MessagePtr*)>;
  using WriteFn = std::function<Error(MessagePtr, MessagePtr*)>;

  explicit FunctionMiddleware(ReadFn on_read, WriteFn on_write = nullptr)
      : on_read_(std::move(on_read)), on_write_(std::move(on_write)) {}

  Error OnRead(MessagePtr msg, MessagePtr* out) override {
    if (!on_read_) {
      *out = std::move(msg);
      return Error{};
    }
    return on_read_(std::move(msg), out);
  }
  Error OnWrite(MessagePtr msg, MessagePtr* out) override {
    if (!on_write_) {
      *out = std::move(msg);
      return Error{};
    }
    return on_write_(std::move(msg), out);
  }

 private:
  ReadFn on_read_;
  WriteFn on_write_;
};

class Pipeline {
 public:
  static constexpr std::size_t kMaxStages = 32;

  // 帧处理器：返回错误会终止本次 Feed 并向外传播（由连接层决定是否关闭）。
  using Handler = std::function<Error(Connection*, MessagePtr)>;

  Pipeline();
  // metrics 非空时接线 netio_decode_errors_total{reason}（T060）。
  explicit Pipeline(MetricsRegistry* metrics);
  ~Pipeline();

  Pipeline(const Pipeline&) = delete;
  Pipeline& operator=(const Pipeline&) = delete;

  // 设置编解码器（接管所有权，分别创建本连接的 Decoder/Encoder）。必须在 Feed/Encode 前调用。
  void SetCodec(std::unique_ptr<Codec> codec);

  // 注册中间件（入站按注册顺序执行；出站逆序执行）。超过 kMaxStages 或空指针返回错误。
  Result<void> AddInbound(std::shared_ptr<Middleware> mw);
  Result<void> AddOutbound(std::shared_ptr<Middleware> mw);

  void SetHandler(Handler handler);

  // 喂入字节：解码 → 入站中间件链 → handler；循环出帧直到解码器返回 kNeedMore。
  // 返回 kOk，或首个错误（解码错误 / 中间件错误 / handler 错误）。出错后剩余缓冲保留，可 Reset。
  Error Feed(Connection* conn, BufferView bytes);

  // 发送消息：出站中间件链（逆序）→ 编码；结果帧字节追加到 out。
  // 失败返回错误且不修改 out。
  Error Encode(Connection* conn, MessagePtr msg, std::string* out);

  // 连接关闭：通知所有中间件（入站顺序，其次出站顺序）。
  void OnClose();

  // 协议感知错误响应（T206）：解码器返回 kError/kFatal 后应写出的原始字节（空 = 直接断开）。
  std::string ErrorResponse(const Error& err) const;
  // 服务端优雅关闭时的协议通知字节（T207，如 WebSocket Close 1001 帧；默认空）。
  std::string CloseNotifyMessage() const;
  // 写出关闭通知后是否等待对端协议层关闭确认（T223）。
  bool WaitsForPeerClose() const;

  // 清空解码器缓冲（流损坏后重建同步点；不重置中间件）。
  void Reset();

  bool has_codec() const noexcept { return decoder_ != nullptr; }
  // 绑定编解码器名（"length_field"/"http"/"websocket"/自定义 codec 名；未设置时为空）。
  std::string_view codec_name() const noexcept { return codec_name_; }
  std::size_t inbound_count() const noexcept { return inbound_.size(); }
  std::size_t outbound_count() const noexcept { return outbound_.size(); }
  std::size_t buffered_bytes() const noexcept;

 private:
  void CountDecodeError(const char* reason);

  std::unique_ptr<Codec> codec_;  // 保留以提供协议级能力（CloseNotifyMessage）
  std::unique_ptr<Decoder> decoder_;
  std::unique_ptr<Encoder> encoder_;
  std::vector<std::shared_ptr<Middleware>> inbound_;
  std::vector<std::shared_ptr<Middleware>> outbound_;
  Handler handler_;
  MetricsRegistry* metrics_ = nullptr;
  std::string codec_name_;
};

}  // namespace netio

#include "netio/protocol/protocol_registry.h"

#include <cstdint>

#include "netio/protocol/http_codec.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/line_codec.h"
#include "netio/protocol/websocket_codec.h"

namespace netio {

ProtocolRegistry& ProtocolRegistry::Instance() {
  static ProtocolRegistry instance;
  return instance;
}

ProtocolRegistry::ProtocolRegistry() {
  RegisterBuiltins();
}

void ProtocolRegistry::RegisterBuiltins() {
  const auto len_field_factory = [](const void* config) -> std::unique_ptr<Codec> {
    if (config != nullptr) {
      return std::make_unique<LengthFieldCodec>(*static_cast<const LengthFieldConfig*>(config));
    }
    return std::make_unique<LengthFieldCodec>();
  };
  const auto line_factory = [](const void* config) -> std::unique_ptr<Codec> {
    if (config != nullptr) {
      return std::make_unique<LineCodec>(*static_cast<const std::uint32_t*>(config));
    }
    return std::make_unique<LineCodec>();
  };
  // T212：HTTP/1.1 与 WebSocket 服务端 codec 注册为内置协议（支持
  // Builder::Protocol("http"/"websocket") 与配置驱动）。
  const auto http_factory = [](const void*) -> std::unique_ptr<Codec> {
    return std::make_unique<HttpServerCodec>();
  };
  const auto websocket_factory = [](const void*) -> std::unique_ptr<Codec> {
    return std::make_unique<WebSocketServerCodec>();
  };
  // T216：HTTP 客户端 codec（出站请求 / 入站响应）
  const auto http_client_factory = [](const void*) -> std::unique_ptr<Codec> {
    return std::make_unique<HttpClientCodec>();
  };
  // T217：WebSocket 客户端 codec（握手 / 掩码帧 / 服务端帧解码）
  const auto websocket_client_factory = [](const void*) -> std::unique_ptr<Codec> {
    return std::make_unique<WebSocketClientCodec>();
  };
  factories_.emplace("length_field", len_field_factory);
  factories_.emplace("line", line_factory);
  factories_.emplace("http", http_factory);
  factories_.emplace("websocket", websocket_factory);
  factories_.emplace("http_client", http_client_factory);
  factories_.emplace("websocket_client", websocket_client_factory);
}

Result<void> ProtocolRegistry::Register(std::string name, Factory factory) {
  if (name.empty() || !factory) {
    return Error{ErrorCode::kInvalidArgument, 0, "ProtocolRegistry::Register invalid args"};
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (factories_.count(name) != 0) {
    return Error{ErrorCode::kInvalidState, 0, "ProtocolRegistry: duplicate name"};
  }
  factories_.emplace(std::move(name), std::move(factory));
  return Result<void>();
}

Result<void> ProtocolRegistry::Unregister(std::string_view name) {
  std::lock_guard<std::mutex> lock(mu_);
  if (factories_.erase(std::string(name)) == 0) {
    return Error{ErrorCode::kInvalidArgument, 0, "ProtocolRegistry: unknown protocol"};
  }
  return Result<void>();
}

Result<std::unique_ptr<Codec>> ProtocolRegistry::Create(std::string_view name,
                                                        const void* config) const {
  Factory factory;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = factories_.find(std::string(name));
    if (it == factories_.end()) {
      return Error{ErrorCode::kInvalidArgument, 0, "ProtocolRegistry: unknown protocol"};
    }
    factory = it->second;
  }
  std::unique_ptr<Codec> codec = factory(config);
  if (codec == nullptr) {
    return Error{ErrorCode::kPluginError, 0, "ProtocolRegistry: factory returned null"};
  }
  return Result<std::unique_ptr<Codec>>(std::move(codec));
}

bool ProtocolRegistry::Contains(std::string_view name) const {
  std::lock_guard<std::mutex> lock(mu_);
  return factories_.count(std::string(name)) != 0;
}

std::size_t ProtocolRegistry::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return factories_.size();
}

}  // namespace netio

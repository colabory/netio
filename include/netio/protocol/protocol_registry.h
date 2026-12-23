// NetIO public API: netio/protocol/protocol_registry.h (T045)
// 协议注册表：按名字注册/创建 Codec；内置协议（length_field / line）在构造时自动注册。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "netio/base/error.h"
#include "netio/protocol/codec.h"

namespace netio {

class ProtocolRegistry {
 public:
  // config 解释权归具体协议工厂（如 LengthFieldConfig* 或 uint32_t*）；
  // 传 nullptr 使用协议默认配置。
  using Factory = std::function<std::unique_ptr<Codec>(const void* config)>;

  // 进程级单例。
  static ProtocolRegistry& Instance();

  // 构造时自动注册内置协议（length_field / line）。
  ProtocolRegistry();

  ProtocolRegistry(const ProtocolRegistry&) = delete;
  ProtocolRegistry& operator=(const ProtocolRegistry&) = delete;

  // 注册工厂；重名返回 kInvalidState；空名/空工厂返回 kInvalidArgument。
  Result<void> Register(std::string name, Factory factory);
  // 注销（插件卸载等场景）；未知名字返回 kInvalidArgument。
  Result<void> Unregister(std::string_view name);

  // 按名创建 Codec；未知协议返回 kInvalidArgument。
  Result<std::unique_ptr<Codec>> Create(std::string_view name, const void* config = nullptr) const;

  bool Contains(std::string_view name) const;
  std::size_t size() const;

 private:
  void RegisterBuiltins();

  mutable std::mutex mu_;
  std::unordered_map<std::string, Factory> factories_;
};

}  // namespace netio

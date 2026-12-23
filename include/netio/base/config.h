// NetIO public API: netio/base/config.h (T007)
// 分层配置：默认值/文件（key = value 文本，支持 [section] 与注释）< 环境变量 < 显式 Set。
// 键使用点分小写：如 "server.workers"。环境变量：NETIO_<SECTION>_<KEY>（大写，点→下划线）。
// 支持热更新：Update(key, value) 触发 Watch 注册的回调。
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "netio/base/error.h"

namespace netio {

class Config {
 public:
  Config() = default;

  // 从文本加载：按行解析；空行与 '#'/';' 开头为注释；"[section]" 设定前缀；
  // "key = value"（值可带成对引号）。后出现的同名键覆盖先前值。
  Result<void> LoadText(std::string_view text);
  // 从文件加载（失败返回 kSystemError，sys_errno 为 errno）。
  Result<void> LoadFile(const std::string& path);

  // 环境变量覆盖（默认关闭，避免测试/嵌入场景意外读取宿主环境）。
  // 查找键 "a.b.c" → 环境变量 NETIO_A_B_C。
  void EnableEnvOverrides(bool enable) { env_overrides_ = enable; }

  // 显式覆盖（最高优先级）。
  void Set(std::string key, std::string value);

  // 类型化读取（优先级：显式 Set > 环境变量 > 文件/文本）。缺失或格式非法返回错误。
  Result<std::string> GetString(std::string_view key) const;
  Result<std::int64_t> GetInt(std::string_view key) const;
  Result<double> GetDouble(std::string_view key) const;
  Result<bool> GetBool(std::string_view key) const;

  // 缺失或解析失败时返回默认值。
  template <typename T>
  T GetOr(std::string_view key, T default_value) const;

  bool Contains(std::string_view key) const;

  // 热更新：Update 写入显式覆盖并触发对应 key 的回调（回调在调用线程执行）。
  void Update(const std::string& key, const std::string& value);
  void Watch(std::string key, std::function<void(const std::string&)> cb);

  std::size_t size() const;

 private:
  Result<std::string> Lookup(std::string_view key) const;
  static std::string EnvNameOf(std::string_view key);

  mutable std::mutex mu_;
  std::map<std::string, std::string> file_values_;
  std::map<std::string, std::string> explicit_values_;
  std::unordered_map<std::string, std::vector<std::function<void(const std::string&)>>> watchers_;
  bool env_overrides_ = false;
};

template <>
inline std::string Config::GetOr<std::string>(
    std::string_view key,
    std::string default_value) const {  // NOLINT(performance-unnecessary-value-param)
  auto r = GetString(key);
  return r.ok() ? r.value() : default_value;
}

template <>
inline std::int64_t Config::GetOr<std::int64_t>(std::string_view key,
                                                std::int64_t default_value) const {
  auto r = GetInt(key);
  return r.ok() ? r.value() : default_value;
}

template <>
inline double Config::GetOr<double>(std::string_view key, double default_value) const {
  auto r = GetDouble(key);
  return r.ok() ? r.value() : default_value;
}

template <>
inline bool Config::GetOr<bool>(std::string_view key, bool default_value) const {
  auto r = GetBool(key);
  return r.ok() ? r.value() : default_value;
}

}  // namespace netio

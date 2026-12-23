// NetIO public contract: error.h
// 稳定 API 契约（源码级）。实现时落地到 include/netio/base/error.h
#pragma once

#include <cstdint>
#include <string_view>
#include <utility>

namespace netio {

enum class ErrorCode : std::int32_t {
  kOk = 0,

  // 系统
  kSystemError = 1,
  kInvalidArgument = 2,
  kResourceExhausted = 3,

  // 状态
  kNotRunning = 10,
  kConnectionClosed = 11,
  kShutdownInProgress = 12,
  kInvalidState = 13,

  // 流控
  kQueueFull = 20,
  kWouldBlock = 21,

  // 时间
  kTimeout = 30,

  // 协议
  kDecodeError = 40,
  kEncodeError = 41,
  kFrameTooLarge = 42,
  kProtocolError = 43,

  // 扩展
  kUnsupported = 50,
  kPluginError = 51,
  kAbiMismatch = 52,
};

enum class ErrorCategory : std::uint8_t {
  kNone, kSystem, kArgument, kState, kFlowControl, kTimeout,
  kProtocol, kExtension,
};

inline constexpr bool IsOk(ErrorCode ec) noexcept { return ec == ErrorCode::kOk; }
inline constexpr ErrorCategory CategoryOf(ErrorCode ec) noexcept;
// 返回人类可读名称（不分配内存）。
std::string_view ToString(ErrorCode ec) noexcept;

struct Error {
  ErrorCode code = ErrorCode::kOk;
  int sys_errno = 0;          // kSystemError 时有效
  const char* detail = nullptr;  // 静态字符串，可为空

  bool ok() const noexcept { return code == ErrorCode::kOk; }
  explicit operator bool() const noexcept { return ok(); }
};

// Result<T>：值或错误的显式返回；不抛异常穿越公开 API。
// - [[nodiscard]] 强制调用方检查
// - Result<void> 特化
// - 小值优化（T 与 Error 不重叠）
template <typename T>
class [[nodiscard]] Result {
 public:
  Result(T value) : ok_(true), value_(std::move(value)) {}
  Result(Error err) : ok_(false), error_(err) {}

  bool ok() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }
  const Error& error() const noexcept { return error_; }

  T& value() & { return value_; }
  const T& value() const& { return value_; }
  T&& value() && { return std::move(value_); }

 private:
  bool ok_;
  T value_{};       // 契约：T 必须可默认构造（或改用内部 union 存储）
  Error error_{};
};

template <>
class [[nodiscard]] Result<void> {
 public:
  Result() : ok_(true) {}
  Result(Error err) : ok_(false), error_(err) {}  // NOLINT

  bool ok() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }
  const Error& error() const noexcept { return error_; }

 private:
  bool ok_;
  Error error_{};
};

// 错误传播宏（无异常）：
//   NETIO_TRY(auto r, expr);  // 若 expr 失败则返回其 Error
#define NETIO_TRY(result_expr)                                         \
  do {                                                                 \
    auto _netio_r = (result_expr);                                     \
    if (!_netio_r.ok()) return _netio_r.error();                       \
  } while (0)

}  // namespace netio

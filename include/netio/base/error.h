// NetIO public API: netio/base/error.h
// 错误码、Error、Result<T> 与非异常错误传播。契约见 specs/001-netio-core/contracts/error.h。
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
  kNone,
  kSystem,
  kArgument,
  kState,
  kFlowControl,
  kTimeout,
  kProtocol,
  kExtension,
};

constexpr bool IsOk(ErrorCode ec) noexcept {
  return ec == ErrorCode::kOk;
}

constexpr ErrorCategory CategoryOf(ErrorCode ec) noexcept {
  switch (ec) {
    case ErrorCode::kOk:
      return ErrorCategory::kNone;
    case ErrorCode::kSystemError:
    case ErrorCode::kResourceExhausted:
      return ErrorCategory::kSystem;
    case ErrorCode::kInvalidArgument:
      return ErrorCategory::kArgument;
    case ErrorCode::kNotRunning:
    case ErrorCode::kConnectionClosed:
    case ErrorCode::kShutdownInProgress:
    case ErrorCode::kInvalidState:
      return ErrorCategory::kState;
    case ErrorCode::kQueueFull:
    case ErrorCode::kWouldBlock:
      return ErrorCategory::kFlowControl;
    case ErrorCode::kTimeout:
      return ErrorCategory::kTimeout;
    case ErrorCode::kDecodeError:
    case ErrorCode::kEncodeError:
    case ErrorCode::kFrameTooLarge:
    case ErrorCode::kProtocolError:
      return ErrorCategory::kProtocol;
    case ErrorCode::kUnsupported:
    case ErrorCode::kPluginError:
    case ErrorCode::kAbiMismatch:
      return ErrorCategory::kExtension;
  }
  return ErrorCategory::kExtension;
}

// 返回人类可读名称（静态字符串，不分配内存）。
std::string_view ToString(ErrorCode ec) noexcept;

struct Error {
  ErrorCode code = ErrorCode::kOk;
  int sys_errno = 0;             // kSystemError 时有效
  const char* detail = nullptr;  // 静态字符串，可为空

  constexpr bool ok() const noexcept { return code == ErrorCode::kOk; }
  explicit constexpr operator bool() const noexcept { return ok(); }
};

inline Error MakeSystemError(int err_no, const char* detail = nullptr) noexcept {
  return Error{ErrorCode::kSystemError, err_no, detail};
}

// Result<T>：值或错误的显式返回；不抛异常穿越公开 API。
template <typename T>
class [[nodiscard]] Result {
 public:
  Result(T value) : ok_(true), value_(std::move(value)) {}  // NOLINT(google-explicit-constructor)
  Result(Error err) : ok_(false), error_(err) {}            // NOLINT(google-explicit-constructor)

  bool ok() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }
  const Error& error() const noexcept { return error_; }

  T& value() & { return value_; }
  const T& value() const& { return value_; }
  T&& value() && { return std::move(value_); }

 private:
  bool ok_;
  T value_{};
  Error error_{};
};

template <>
class [[nodiscard]] Result<void> {
 public:
  Result() noexcept : ok_(true) {}
  Result(Error err) noexcept : ok_(false), error_(err) {}  // NOLINT(google-explicit-constructor)

  bool ok() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }
  const Error& error() const noexcept { return error_; }

 private:
  bool ok_;
  Error error_{};
};

// 错误传播宏（无异常）：expr 失败时以其 Error 立即返回。
// 用法：NETIO_TRY(expr);  // 所在函数必须返回 Result<U> 或 Error
#define NETIO_TRY(result_expr)     \
  do {                             \
    auto _netio_r = (result_expr); \
    if (!_netio_r.ok())            \
      return _netio_r.error();     \
  } while (0)

}  // namespace netio

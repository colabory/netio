#include "netio/base/error.h"

namespace netio {

std::string_view ToString(ErrorCode ec) noexcept {
  switch (ec) {
    case ErrorCode::kOk:
      return "ok";
    case ErrorCode::kSystemError:
      return "system_error";
    case ErrorCode::kInvalidArgument:
      return "invalid_argument";
    case ErrorCode::kResourceExhausted:
      return "resource_exhausted";
    case ErrorCode::kNotRunning:
      return "not_running";
    case ErrorCode::kConnectionClosed:
      return "connection_closed";
    case ErrorCode::kShutdownInProgress:
      return "shutdown_in_progress";
    case ErrorCode::kInvalidState:
      return "invalid_state";
    case ErrorCode::kQueueFull:
      return "queue_full";
    case ErrorCode::kWouldBlock:
      return "would_block";
    case ErrorCode::kTimeout:
      return "timeout";
    case ErrorCode::kDecodeError:
      return "decode_error";
    case ErrorCode::kEncodeError:
      return "encode_error";
    case ErrorCode::kFrameTooLarge:
      return "frame_too_large";
    case ErrorCode::kProtocolError:
      return "protocol_error";
    case ErrorCode::kUnsupported:
      return "unsupported";
    case ErrorCode::kPluginError:
      return "plugin_error";
    case ErrorCode::kAbiMismatch:
      return "abi_mismatch";
  }
  return "unknown";
}

}  // namespace netio

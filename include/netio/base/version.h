// NetIO public API: netio/base/version.h (T013)
#pragma once

#include <string_view>

namespace netio {

inline constexpr int kVersionMajor = 1;
inline constexpr int kVersionMinor = 0;
inline constexpr int kVersionPatch = 0;
inline constexpr std::string_view kVersionString = "1.0.0";

}  // namespace netio

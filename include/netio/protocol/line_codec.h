// NetIO public API: netio/protocol/line_codec.h (T044)
// 行分隔码示例：以 '\n' 分帧；载荷不含分隔符；超长行返回 kFatal(kFrameTooLarge)。
#pragma once

#include <cstdint>
#include <memory>

#include "netio/protocol/codec.h"

namespace netio {

class LineCodec final : public Codec {
 public:
  static constexpr std::uint32_t kDefaultMaxLineSize = 64u * 1024;

  explicit LineCodec(std::uint32_t max_line_size = kDefaultMaxLineSize);

  std::string_view name() const noexcept override { return "line"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;

  std::uint32_t max_line_size() const noexcept { return max_line_size_; }

 private:
  std::uint32_t max_line_size_;
};

}  // namespace netio

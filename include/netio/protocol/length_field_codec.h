// NetIO public API: netio/protocol/length_field_codec.h (T043)
// 长度字段帧协议：帧头含定长长度字段（1/2/4/8 字节，大小端可选，可偏移），
// 帧总长 = 长度字段值 + length_adjustment；载荷为 [header_end, 帧总长)。
// 支持粘包/半包/多帧；超长帧返回 kFatal(kFrameTooLarge)。
#pragma once

#include <cstdint>
#include <memory>

#include "netio/protocol/codec.h"

namespace netio {

struct LengthFieldConfig {
  std::uint32_t length_offset = 0;  // 长度字段起始偏移
  std::uint32_t length_size = 4;    // 1 / 2 / 4 / 8
  bool big_endian = true;
  std::int32_t length_adjustment = 0;  // 帧总长 = 长度字段值 + adjustment
  std::uint32_t max_frame_size = 16u << 20;

  std::uint32_t header_size() const noexcept { return length_offset + length_size; }
  bool valid() const noexcept;
};

class LengthFieldCodec final : public Codec {
 public:
  LengthFieldCodec();
  explicit LengthFieldCodec(const LengthFieldConfig& cfg);

  std::string_view name() const noexcept override { return "length_field"; }
  std::unique_ptr<Decoder> NewDecoder() const override;
  std::unique_ptr<Encoder> NewEncoder() const override;

  const LengthFieldConfig& config() const noexcept { return config_; }

 private:
  LengthFieldConfig config_;
};

}  // namespace netio

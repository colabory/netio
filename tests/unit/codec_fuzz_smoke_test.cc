// Codec 随机输入冒烟（T043/T049 本地替代 libFuzzer）：
// 用伪随机字节驱动 LengthFieldCodec / LineCodec 的解码器，ASAN/UBSAN 下验证无崩溃，
// 并验证“解码成功 → 重编码 → 再解码”载荷一致的不变量。
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/line_codec.h"

namespace netio {
namespace {

void ExerciseLengthField(const std::uint8_t* data, std::size_t size) {
  LengthFieldConfig cfg;
  cfg.length_offset = data[0] % 8;
  const std::uint8_t size_sel = data[1] & 3u;
  cfg.length_size = size_sel == 0 ? 1 : size_sel == 1 ? 2 : size_sel == 2 ? 4 : 8;
  cfg.big_endian = (data[2] & 1u) != 0;
  cfg.length_adjustment = static_cast<std::int32_t>(data[3] % 17u) - 8;
  cfg.max_frame_size = 1 + (data[4] % 4096u);

  LengthFieldCodec codec(cfg);
  auto dec = codec.NewDecoder();
  const std::size_t payload_size = size > 5 ? size - 5 : 0;
  const BufferView input(reinterpret_cast<const char*>(data + 5), payload_size);

  if (!cfg.valid()) {
    const auto r = dec->Feed(input);
    ASSERT_NE(r.status, Decoder::Status::kFrame);  // 非法配置不应产出帧
    return;
  }

  // 第一轮喂入新数据，之后用空视图排空
  auto r = dec->Feed(input);
  while (r.status == Decoder::Status::kFrame) {
    auto* original = dynamic_cast<ByteMessage*>(r.message.get());
    ASSERT_NE(original, nullptr);

    // 重编码 → 分块再解码 → 载荷必须一致
    auto enc = codec.NewEncoder();
    std::string frame;
    if (enc->Encode(*r.message, &frame).ok()) {
      auto dec2 = codec.NewDecoder();
      const std::size_t chunk = 1 + (size % 11);
      bool got = false;
      for (std::size_t off = 0; off < frame.size(); off += chunk) {
        const std::size_t len = std::min(chunk, frame.size() - off);
        auto r2 = dec2->Feed(BufferView(frame.data() + off, len));
        if (r2.status == Decoder::Status::kFrame) {
          auto* again = dynamic_cast<ByteMessage*>(r2.message.get());
          ASSERT_NE(again, nullptr);
          ASSERT_EQ(again->payload, original->payload);
          got = true;
        } else {
          ASSERT_EQ(r2.status, Decoder::Status::kNeedMore);
        }
      }
      ASSERT_TRUE(got);
      ASSERT_EQ(dec2->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
    }
    r = dec->Feed(BufferView{});
  }
}

void ExerciseLine(const std::uint8_t* data, std::size_t size) {
  const std::uint32_t max_line = 1 + (size % 128);
  LineCodec codec(max_line);
  auto dec = codec.NewDecoder();

  auto r = dec->Feed(BufferView(reinterpret_cast<const char*>(data), size));
  while (r.status == Decoder::Status::kFrame) {
    auto* original = dynamic_cast<ByteMessage*>(r.message.get());
    ASSERT_NE(original, nullptr);
    ASSERT_LE(original->payload.size(), max_line);
    auto enc = codec.NewEncoder();
    std::string frame;
    ASSERT_TRUE(enc->Encode(*r.message, &frame).ok());
    auto dec2 = codec.NewDecoder();
    auto r2 = dec2->Feed(BufferView(frame.data(), frame.size()));
    ASSERT_EQ(r2.status, Decoder::Status::kFrame);
    auto* again = dynamic_cast<ByteMessage*>(r2.message.get());
    ASSERT_NE(again, nullptr);
    ASSERT_EQ(again->payload, original->payload);
    r = dec->Feed(BufferView{});
  }
}

TEST(CodecFuzzSmokeTest, LengthFieldRandomInputs) {
  std::mt19937 rng(20261221u);
  for (int iter = 0; iter < 400; ++iter) {
    const std::size_t len = rng() % 300;
    std::string buf(len, '\0');
    for (auto& c : buf) {
      c = static_cast<char>(rng() & 0xFFu);
    }
    std::vector<std::uint8_t> bytes(buf.begin(), buf.end());
    if (bytes.size() < 5) {
      bytes.resize(5, 0);
    }
    ExerciseLengthField(bytes.data(), bytes.size());
  }
}

TEST(CodecFuzzSmokeTest, LineRandomInputs) {
  std::mt19937 rng(7u);
  for (int iter = 0; iter < 200; ++iter) {
    const std::size_t len = rng() % 200;
    std::string buf(len, '\0');
    for (auto& c : buf) {
      c = static_cast<char>(rng() & 0xFFu);
    }
    ExerciseLine(reinterpret_cast<const std::uint8_t*>(buf.data()), buf.size());
  }
}

}  // namespace
}  // namespace netio

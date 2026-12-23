#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "contract/codec_contract.h"
#include "netio/protocol/length_field_codec.h"

namespace netio {
namespace {

TEST(LengthFieldCodecTest, SatisfiesCodecContractDefaultConfig) {
  LengthFieldCodec codec;
  contract::RunCodecRoundTripContract(codec, "");
  contract::RunCodecRoundTripContract(codec, "hello-length-field");
  contract::RunCodecRoundTripContract(codec, std::string(1000, 'x'));
}

TEST(LengthFieldCodecTest, EncodesBigEndianFrameLayout) {
  // 默认：offset 0, size 4, big endian, adjustment 4 → 帧总长 = 长度值 + 4
  LengthFieldConfig cfg;
  cfg.length_adjustment = 4;
  LengthFieldCodec codec(cfg);

  auto enc = codec.NewEncoder();
  ByteMessage msg("hi");
  std::string frame;
  ASSERT_TRUE(enc->Encode(msg, &frame).ok());
  ASSERT_EQ(frame.size(), 6u);
  // 帧总长 6 → 长度字段值 = 6 - 4 = 2 → 0x00000002
  const std::string expected("\x00\x00\x00\x02hi", 6);
  EXPECT_EQ(frame, expected);
}

TEST(LengthFieldCodecTest, EncodesLittleEndianFrameLayout) {
  LengthFieldConfig cfg;
  cfg.big_endian = false;
  cfg.length_adjustment = 4;  // 帧总长 = 长度值 + 4 → 帧总长 6 对应长度值 2
  LengthFieldCodec codec(cfg);

  auto enc = codec.NewEncoder();
  ByteMessage msg("hi");
  std::string frame;
  ASSERT_TRUE(enc->Encode(msg, &frame).ok());
  // 长度字段值 = 2，小端
  const std::string expected("\x02\x00\x00\x00hi", 6);
  EXPECT_EQ(frame, expected);

  auto dec = codec.NewDecoder();
  const auto r = dec->Feed(BufferView(frame.data(), frame.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  auto* out = dynamic_cast<ByteMessage*>(r.message.get());
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out->payload, "hi");
}

TEST(LengthFieldCodecTest, OffsetAndTwoByteLengthRoundTrip) {
  LengthFieldConfig cfg;
  cfg.length_offset = 2;
  cfg.length_size = 2;
  cfg.big_endian = true;
  cfg.length_adjustment = 0;  // 帧总长 = 长度字段值
  cfg.max_frame_size = 65535;
  ASSERT_TRUE(cfg.valid());
  LengthFieldCodec codec(cfg);
  contract::RunCodecRoundTripContract(codec, "payload");

  auto enc = codec.NewEncoder();
  ByteMessage msg("abc");
  std::string frame;
  ASSERT_TRUE(enc->Encode(msg, &frame).ok());
  // header = offset 2 + size 2 = 4；帧总长 7 → 长度字段(2 字节) = 7
  const std::string expected(
      "\x00\x00\x00\x07"
      "abc",
      7);
  EXPECT_EQ(frame, expected);
}

TEST(LengthFieldCodecTest, LengthTooSmallIsRecoverableError) {
  LengthFieldConfig cfg;  // adjustment 0，header 4
  LengthFieldCodec codec(cfg);
  auto dec = codec.NewDecoder();
  std::string bad("\x00\x00\x00\x01", 4);  // 帧总长 1 < header 4
  const auto r = dec->Feed(BufferView(bad.data(), bad.size()));
  ASSERT_EQ(r.status, Decoder::Status::kError);
  EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
}

TEST(LengthFieldCodecTest, FrameTooLargeIsFatal) {
  LengthFieldConfig cfg;
  cfg.max_frame_size = 64;
  LengthFieldCodec codec(cfg);
  auto dec = codec.NewDecoder();
  std::string bad("\x00\x00\x01\x00", 4);  // 长度 256 > 64
  const auto r = dec->Feed(BufferView(bad.data(), bad.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
}

TEST(LengthFieldCodecTest, InvalidConfigIsRejected) {
  LengthFieldConfig cfg;
  cfg.length_size = 3;  // 非法
  EXPECT_FALSE(cfg.valid());
  LengthFieldCodec codec(cfg);
  auto dec = codec.NewDecoder();
  std::string bytes("\x00\x00\x00\x00", 4);
  const auto r = dec->Feed(BufferView(bytes.data(), bytes.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kInvalidArgument);
}

TEST(LengthFieldCodecTest, EncodeRejectsOversizedPayloadAndKeepsOut) {
  LengthFieldConfig cfg;
  cfg.max_frame_size = 16;
  LengthFieldCodec codec(cfg);
  auto enc = codec.NewEncoder();
  ByteMessage msg(std::string(32, 'z'));
  std::string out = "prefix";
  const Error e = enc->Encode(msg, &out);
  ASSERT_FALSE(e.ok());
  EXPECT_EQ(e.code, ErrorCode::kFrameTooLarge);
  EXPECT_EQ(out, "prefix");  // 失败不修改 out
}

TEST(LengthFieldCodecTest, EncodeRejectsNonByteMessage) {
  struct OtherMessage : Message {};
  LengthFieldCodec codec;
  auto enc = codec.NewEncoder();
  OtherMessage other;
  std::string out;
  const Error e = enc->Encode(other, &out);
  ASSERT_FALSE(e.ok());
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
  EXPECT_TRUE(out.empty());
}

}  // namespace
}  // namespace netio

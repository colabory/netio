#include <gtest/gtest.h>

#include <string>

#include "contract/codec_contract.h"
#include "netio/protocol/line_codec.h"

namespace netio {
namespace {

TEST(LineCodecTest, SatisfiesCodecContract) {
  LineCodec codec;
  contract::RunCodecRoundTripContract(codec, "hello");
  contract::RunCodecRoundTripContract(codec, "");
  contract::RunCodecRoundTripContract(codec, "with spaces\tand symbols !@#");
}

TEST(LineCodecTest, EncodesWithTrailingNewline) {
  LineCodec codec;
  auto enc = codec.NewEncoder();
  ByteMessage msg("ab");
  std::string frame;
  ASSERT_TRUE(enc->Encode(msg, &frame).ok());
  EXPECT_EQ(frame, "ab\n");
}

TEST(LineCodecTest, SplitsMultipleLinesInOneFeed) {
  LineCodec codec;
  auto dec = codec.NewDecoder();
  std::string data = "first\nsecond\nthird\n";
  auto r = dec->Feed(BufferView(data.data(), data.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<ByteMessage*>(r.message.get())->payload, "first");

  r = dec->Feed(BufferView{});
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<ByteMessage*>(r.message.get())->payload, "second");

  r = dec->Feed(BufferView{});
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<ByteMessage*>(r.message.get())->payload, "third");

  EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
}

TEST(LineCodecTest, PartialLineReturnsNeedMoreUntilNewline) {
  LineCodec codec;
  auto dec = codec.NewDecoder();
  const std::string part1 = "hel";
  const std::string part2 = "lo\n";
  EXPECT_EQ(dec->Feed(BufferView(part1.data(), part1.size())).status, Decoder::Status::kNeedMore);
  const auto r = dec->Feed(BufferView(part2.data(), part2.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<ByteMessage*>(r.message.get())->payload, "hello");
}

TEST(LineCodecTest, TooLongLineIsFatal) {
  LineCodec codec(8);
  auto dec = codec.NewDecoder();
  std::string long_line(16, 'a');  // 无换行且超过上限
  const auto r = dec->Feed(BufferView(long_line.data(), long_line.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
}

TEST(LineCodecTest, EncodeRejectsTooLongPayload) {
  LineCodec codec(4);
  auto enc = codec.NewEncoder();
  ByteMessage msg("abcdef");
  std::string out;
  const Error e = enc->Encode(msg, &out);
  ASSERT_FALSE(e.ok());
  EXPECT_EQ(e.code, ErrorCode::kFrameTooLarge);
  EXPECT_TRUE(out.empty());
}

}  // namespace
}  // namespace netio

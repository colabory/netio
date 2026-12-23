#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>
#include <string>

#include "netio/protocol/length_field_codec.h"
#include "netio/sdk/typed_codec.h"

namespace netio {
namespace {

struct Point {
  int x = 0;
  int y = 0;
  bool operator==(const Point& o) const { return x == o.x && y == o.y; }
};

std::string SerializePoint(const Point& p) {
  return std::to_string(p.x) + "," + std::to_string(p.y);
}

bool DeserializePoint(const std::string& s, Point* out) {
  const std::size_t comma = s.find(',');
  if (comma == std::string::npos || comma == 0 || comma + 1 >= s.size()) {
    return false;
  }
  char* end1 = nullptr;
  char* end2 = nullptr;
  const long x = std::strtol(s.c_str(), &end1, 10);
  const long y = std::strtol(s.c_str() + comma + 1, &end2, 10);
  if (end1 != s.c_str() + comma) {
    return false;
  }
  if (end2 != s.c_str() + s.size()) {
    return false;
  }
  out->x = static_cast<int>(x);
  out->y = static_cast<int>(y);
  return true;
}

std::unique_ptr<Codec> MakePointCodec() {
  return std::make_unique<TypedCodec<Point>>(std::make_unique<LengthFieldCodec>(), &SerializePoint,
                                             &DeserializePoint);
}

TEST(TypedCodecTest, NameForwardsInnerCodec) {
  auto codec = MakePointCodec();
  EXPECT_EQ(codec->name(), "length_field");
}

TEST(TypedCodecTest, EncodeDecodeRoundTripWholeFrame) {
  auto codec = MakePointCodec();
  auto enc = codec->NewEncoder();
  auto dec = codec->NewDecoder();

  std::string frame;
  ASSERT_TRUE(enc->Encode(TypedMessage<Point>(Point{3, 4}), &frame).ok());
  ASSERT_FALSE(frame.empty());

  auto r = dec->Feed(BufferView(frame.data(), frame.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  ASSERT_NE(r.message, nullptr);
  const Point* value = GetTypedValue<Point>(*r.message);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(*value, (Point{3, 4}));
  EXPECT_EQ(GetTypedValue<int>(*r.message), nullptr);  // 类型不符
}

TEST(TypedCodecTest, ByteByByteAndStickyFrames) {
  auto codec = MakePointCodec();
  auto enc = codec->NewEncoder();
  std::string frame1;
  std::string frame2;
  ASSERT_TRUE(enc->Encode(TypedMessage<Point>(Point{1, 2}), &frame1).ok());
  ASSERT_TRUE(enc->Encode(TypedMessage<Point>(Point{-5, 6}), &frame2).ok());

  // 逐字节半包
  auto dec = codec->NewDecoder();
  bool got = false;
  Point decoded;
  for (std::size_t i = 0; i < frame1.size(); ++i) {
    auto r = dec->Feed(BufferView(frame1.data() + i, 1));
    if (r.status == Decoder::Status::kFrame) {
      const Point* v = GetTypedValue<Point>(*r.message);
      ASSERT_NE(v, nullptr);
      decoded = *v;
      got = true;
    }
  }
  EXPECT_TRUE(got);
  EXPECT_EQ(decoded, (Point{1, 2}));

  // 粘包两帧一次喂入
  auto dec2 = codec->NewDecoder();
  const std::string two = frame1 + frame2;
  auto r1 = dec2->Feed(BufferView(two.data(), two.size()));
  ASSERT_EQ(r1.status, Decoder::Status::kFrame);
  EXPECT_EQ(*GetTypedValue<Point>(*r1.message), (Point{1, 2}));
  auto r2 = dec2->Feed(BufferView{});
  ASSERT_EQ(r2.status, Decoder::Status::kFrame);
  EXPECT_EQ(*GetTypedValue<Point>(*r2.message), (Point{-5, 6}));
  EXPECT_EQ(dec2->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
}

TEST(TypedCodecTest, InvalidPayloadIsDecodeError) {
  LengthFieldCodec length_field;
  auto raw_enc = length_field.NewEncoder();
  std::string bad_frame;
  ASSERT_TRUE(raw_enc->Encode(ByteMessage("no-comma-here"), &bad_frame).ok());

  auto codec = MakePointCodec();
  auto dec = codec->NewDecoder();
  const auto r = dec->Feed(BufferView(bad_frame.data(), bad_frame.size()));
  ASSERT_EQ(r.status, Decoder::Status::kError);
  EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
}

TEST(TypedCodecTest, EncodingWrongMessageTypeIsError) {
  auto codec = MakePointCodec();
  auto enc = codec->NewEncoder();
  std::string out;
  const Error e = enc->Encode(ByteMessage("plain"), &out);
  ASSERT_FALSE(e.ok());
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
  EXPECT_TRUE(out.empty());
}

}  // namespace
}  // namespace netio

// Codec 契约测试（T017/T042）：所有 Codec 实现（length_field / line / 插件）必须通过。
// 只使用 Codec/Decoder/Encoder 的公开接口与 ByteMessage 载荷。
#pragma once

#include <gtest/gtest.h>

#include <string>

#include "netio/protocol/codec.h"

namespace netio {
namespace contract {

inline void RunCodecRoundTripContract(Codec& codec, const std::string& payload) {
  EXPECT_FALSE(codec.name().empty());
  auto enc = codec.NewEncoder();
  auto dec = codec.NewDecoder();
  ASSERT_NE(enc, nullptr);
  ASSERT_NE(dec, nullptr);

  ByteMessage msg(payload);
  std::string frame;
  ASSERT_TRUE(enc->Encode(msg, &frame).ok());
  ASSERT_FALSE(frame.empty());

  // 1) 整帧一次喂入
  auto r = dec->Feed(BufferView(frame.data(), frame.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  ASSERT_NE(r.message, nullptr);
  auto* out = dynamic_cast<ByteMessage*>(r.message.get());
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out->payload, payload);
  EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
  EXPECT_EQ(dec->buffered_bytes(), 0u);

  // 2) 逐字节喂入（半包路径）
  auto dec2 = codec.NewDecoder();
  bool got = false;
  std::string got_payload;
  for (std::size_t i = 0; i < frame.size(); ++i) {
    auto rr = dec2->Feed(BufferView(frame.data() + i, 1));
    if (rr.status == Decoder::Status::kFrame) {
      ASSERT_FALSE(got);
      auto* m = dynamic_cast<ByteMessage*>(rr.message.get());
      ASSERT_NE(m, nullptr);
      got_payload = m->payload;
      got = true;
    } else {
      ASSERT_EQ(rr.status, Decoder::Status::kNeedMore);
    }
  }
  EXPECT_TRUE(got);
  EXPECT_EQ(got_payload, payload);
  EXPECT_EQ(dec2->Feed(BufferView{}).status, Decoder::Status::kNeedMore);

  // 3) 粘包：两帧一次喂入
  auto dec3 = codec.NewDecoder();
  std::string two = frame + frame;
  auto r1 = dec3->Feed(BufferView(two.data(), two.size()));
  ASSERT_EQ(r1.status, Decoder::Status::kFrame);
  auto r2 = dec3->Feed(BufferView{});
  ASSERT_EQ(r2.status, Decoder::Status::kFrame);
  EXPECT_EQ(dec3->Feed(BufferView{}).status, Decoder::Status::kNeedMore);

  // 4) Reset 清空缓冲
  auto dec4 = codec.NewDecoder();
  (void)dec4->Feed(BufferView(frame.data(), 1));
  dec4->Reset();
  EXPECT_EQ(dec4->buffered_bytes(), 0u);
}

}  // namespace contract
}  // namespace netio

// T204 WebSocketServerCodec 单元测试：AcceptKey 向量/握手/掩码帧/分片/控制帧/错误边界。
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "netio/protocol/websocket_codec.h"

namespace netio {
namespace {

const std::string kUpgradeRequest =
    "GET /ws HTTP/1.1\r\n"
    "Host: example.com\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n"
    "\r\n";

// 客户端掩码帧（测试辅助）：固定掩码键 0x37 0xFA 0x21 0x3D。
std::string MakeClientFrame(std::uint8_t opcode, std::string_view payload, bool fin = true,
                            bool masked = true) {
  constexpr std::uint8_t kMask[4] = {0x37, 0xFA, 0x21, 0x3D};
  std::string out;
  out.push_back(static_cast<char>((fin ? 0x80u : 0x00u) | opcode));
  const std::size_t len = payload.size();
  const std::uint8_t mask_bit = masked ? 0x80u : 0x00u;
  if (len < 126) {
    out.push_back(static_cast<char>(mask_bit | len));
  } else if (len < 65536) {
    out.push_back(static_cast<char>(mask_bit | 126u));
    out.push_back(static_cast<char>((len >> 8) & 0xFFu));
    out.push_back(static_cast<char>(len & 0xFFu));
  } else {
    out.push_back(static_cast<char>(mask_bit | 127u));
    for (int i = 7; i >= 0; --i) {
      out.push_back(static_cast<char>((static_cast<std::uint64_t>(len) >> (i * 8)) & 0xFFu));
    }
  }
  if (masked) {
    out.append(reinterpret_cast<const char*>(kMask), 4);
    for (std::size_t i = 0; i < len; ++i) {
      out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ kMask[i % 4]));
    }
  } else {
    out.append(payload.data(), payload.size());
  }
  return out;
}

// 完成握手并断言产出 WsUpgradeMessage。
void DoHandshake(Decoder& dec, std::string* accept_out = nullptr) {
  const auto r = dec.Feed(BufferView(kUpgradeRequest));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  auto* up = dynamic_cast<WsUpgradeMessage*>(r.message.get());
  ASSERT_NE(up, nullptr);
  EXPECT_EQ(up->accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  if (accept_out != nullptr) {
    *accept_out = up->accept;
  }
}

TEST(WebSocketCodecTest, AcceptKeyRfc6455Vector) {
  EXPECT_EQ(WebSocketAcceptKey("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WebSocketCodecTest, HandshakeDecodeAnd101ResponseEncode) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  std::string accept;
  DoHandshake(*dec, &accept);

  auto enc = codec.NewEncoder();
  std::string out;
  ASSERT_TRUE(enc->Encode(WsAcceptResponse(accept), &out).ok());
  EXPECT_EQ(out,
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
            "\r\n");
}

TEST(WebSocketCodecTest, DecodeMaskedTextFrame) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "hello")));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  auto* ws = dynamic_cast<WsMessage*>(r.message.get());
  ASSERT_NE(ws, nullptr);
  EXPECT_EQ(ws->opcode, WsOpcode::kText);
  EXPECT_EQ(ws->payload, "hello");
}

TEST(WebSocketCodecTest, EncodeServerTextFrameBytes) {
  WebSocketServerCodec codec;
  auto enc = codec.NewEncoder();
  std::string out;
  ASSERT_TRUE(enc->Encode(WsMessage(WsOpcode::kText, "hello"), &out).ok());
  const std::string expected("\x81\x05hello", 7);
  EXPECT_EQ(out, expected);

  std::string mid;
  ASSERT_TRUE(enc->Encode(WsMessage(WsOpcode::kBinary, std::string(200, 'a')), &mid).ok());
  ASSERT_GE(mid.size(), 4u);
  EXPECT_EQ(static_cast<unsigned char>(mid[0]), 0x82u);
  EXPECT_EQ(static_cast<unsigned char>(mid[1]), 126u);
  EXPECT_EQ(static_cast<unsigned char>(mid[2]), 0u);
  EXPECT_EQ(static_cast<unsigned char>(mid[3]), 200u);

  std::string big;
  ASSERT_TRUE(enc->Encode(WsMessage(WsOpcode::kBinary, std::string(65536, 'b')), &big).ok());
  ASSERT_GE(big.size(), 10u);
  EXPECT_EQ(static_cast<unsigned char>(big[0]), 0x82u);
  EXPECT_EQ(static_cast<unsigned char>(big[1]), 127u);
  // 64 位长度 = 65536 = 0x0000000000010000
  EXPECT_EQ(static_cast<unsigned char>(big[7]), 0x01u);
  EXPECT_EQ(static_cast<unsigned char>(big[8]), 0x00u);
  EXPECT_EQ(static_cast<unsigned char>(big[9]), 0x00u);
}

TEST(WebSocketCodecTest, DecodeMediumAndLargeFrames) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  {
    const std::string payload(200, 'a');
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x2, payload)));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* ws = dynamic_cast<WsMessage*>(r.message.get());
    ASSERT_NE(ws, nullptr);
    EXPECT_EQ(ws->opcode, WsOpcode::kBinary);
    EXPECT_EQ(ws->payload, payload);
  }
  {
    const std::string payload(65536, 'b');
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x2, payload)));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* ws = dynamic_cast<WsMessage*>(r.message.get());
    ASSERT_NE(ws, nullptr);
    EXPECT_EQ(ws->payload.size(), 65536u);
    EXPECT_EQ(ws->payload, payload);
  }
}

TEST(WebSocketCodecTest, FragmentedTextMessageIsMerged) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "hel", false)));
  EXPECT_EQ(r.status, Decoder::Status::kNeedMore);
  r = dec->Feed(BufferView(MakeClientFrame(0x0, "lo", true)));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  auto* ws = dynamic_cast<WsMessage*>(r.message.get());
  ASSERT_NE(ws, nullptr);
  EXPECT_EQ(ws->opcode, WsOpcode::kText);
  EXPECT_EQ(ws->payload, "hello");
}

TEST(WebSocketCodecTest, ControlFramesDecodedAndEncodeLimits) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  {
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x9, "ping")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* ws = dynamic_cast<WsMessage*>(r.message.get());
    ASSERT_NE(ws, nullptr);
    EXPECT_EQ(ws->opcode, WsOpcode::kPing);
    EXPECT_EQ(ws->payload, "ping");
  }
  {
    const auto r = dec->Feed(BufferView(MakeClientFrame(0xA, "pong")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->opcode, WsOpcode::kPong);
  }
  {
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x8, "")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->opcode, WsOpcode::kClose);
  }
  auto enc = codec.NewEncoder();
  std::string out = "keep";
  const Error e = enc->Encode(WsMessage(WsOpcode::kPing, std::string(126, 'x')), &out);
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
  EXPECT_EQ(out, "keep");
}

TEST(WebSocketCodecTest, UnmaskedClientFrameIsFatal) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "hello", true, false)));
  EXPECT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
}

TEST(WebSocketCodecTest, OversizedFrameIsFatal) {
  WebSocketServerCodec::Options opt;
  opt.max_frame_bytes = 16;
  WebSocketServerCodec codec(opt);
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, std::string(32, 'x'))));
  EXPECT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
}

TEST(WebSocketCodecTest, HandshakeMissingKeyIsFatal) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw =
      "GET /ws HTTP/1.1\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n";
  const auto r = dec->Feed(BufferView(raw));
  EXPECT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
}

TEST(WebSocketCodecTest, UnsupportedVersionIs426) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw =
      "GET /ws HTTP/1.1\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Version: 8\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "\r\n";
  const auto r = dec->Feed(BufferView(raw));
  ASSERT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kUnsupported);
  const std::string resp = dec->ErrorResponse(r.error);
  EXPECT_EQ(resp.rfind("HTTP/1.1 426 Upgrade Required\r\n", 0), 0u);
  EXPECT_NE(resp.find("Sec-WebSocket-Version: 13\r\n"), std::string::npos);
}

TEST(WebSocketCodecTest, InvalidUtf8TextFrameIs1007) {
  WebSocketServerCodec codec;
  {
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, std::string("\xFF\xFE", 2))));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
    // ErrorResponse = Close 帧 code 1007 (0x03EF)
    EXPECT_EQ(dec->ErrorResponse(r.error), std::string("\x88\x02\x03\xEF", 4));
  }
  {
    // 分片文本在合并后校验
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "\xC3", false)));  // 截断的 2 字节序列
    EXPECT_EQ(r.status, Decoder::Status::kNeedMore);
    r = dec->Feed(BufferView(MakeClientFrame(0x0, ",", true)));  // 非法续字节
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
  }
  {
    // 合法多字节 UTF-8 文本通过
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const std::string text = "\xE4\xBD\xA0\xE5\xA5\xBD";  // "你好"
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, text)));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->payload, text);
  }
}

TEST(WebSocketCodecTest, CloseFrameValidation) {
  WebSocketServerCodec codec;
  {
    // 合法 close：code 1000 + UTF-8 原因
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const std::string body(
        "\x03\xE8"
        "bye",
        5);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x8, body)));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->payload, body);
  }
  {
    // 禁止的状态码 1005
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x8, std::string("\x03\xED", 2))));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
  }
  {
    // 1 字节载荷非法
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x8, "\x03")));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
  }
  {
    // 原因非法 UTF-8 → 1007
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x8, std::string("\x03\xE8\xFF", 3))));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
  }
}

TEST(WebSocketCodecTest, ErrorResponseCloseFramesAfterHandshake) {
  {
    // 协议错误（未掩码）→ Close 1002 (0x03EA)
    WebSocketServerCodec codec;
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "x", true, false)));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(dec->ErrorResponse(r.error), std::string("\x88\x02\x03\xEA", 4));
  }
  {
    // 帧超长 → Close 1009 (0x03F1)
    WebSocketServerCodec::Options opt;
    opt.max_frame_bytes = 8;
    WebSocketServerCodec codec(opt);
    auto dec = codec.NewDecoder();
    DoHandshake(*dec);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, std::string(16, 'x'))));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(dec->ErrorResponse(r.error), std::string("\x88\x02\x03\xF1", 4));
  }
  {
    // 握手期非法（缺 Key）→ 400
    WebSocketServerCodec codec;
    auto dec = codec.NewDecoder();
    const auto r = dec->Feed(
        BufferView(std::string("GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                               "Sec-WebSocket-Version: 13\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(dec->ErrorResponse(r.error).rfind("HTTP/1.1 400 Bad Request\r\n", 0), 0u);
  }
}

TEST(WebSocketCodecTest, CloseNotifyMessageIsGoingAway) {
  WebSocketServerCodec codec;
  EXPECT_EQ(codec.CloseNotifyMessage(), std::string("\x88\x02\x03\xE9", 4));
}

// ---------------- T217：WebSocket 客户端 codec 与子协议协商 ----------------

TEST(WebSocketCodecTest, ClientCodecHandshakeAndMaskedFrameRoundTrip) {
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  WebSocketClientCodec client_codec(copt);
  auto cenc = client_codec.NewEncoder();
  auto cdec = client_codec.NewDecoder();

  // 1) 客户端握手请求
  std::string handshake_wire;
  ASSERT_TRUE(cenc->Encode(WsClientHandshakeRequest("example.com", "/ws"), &handshake_wire).ok());
  EXPECT_EQ(handshake_wire.rfind("GET /ws HTTP/1.1\r\n", 0), 0u);
  EXPECT_NE(handshake_wire.find("Host: example.com\r\n"), std::string::npos);
  EXPECT_NE(handshake_wire.find("Upgrade: websocket\r\n"), std::string::npos);
  EXPECT_NE(handshake_wire.find("Connection: Upgrade\r\n"), std::string::npos);
  EXPECT_NE(handshake_wire.find("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"),
            std::string::npos);
  EXPECT_NE(handshake_wire.find("Sec-WebSocket-Version: 13\r\n"), std::string::npos);
  EXPECT_EQ(handshake_wire.substr(handshake_wire.size() - 4), "\r\n\r\n");

  // 2) 服务端解码握手请求 → 生成 101；客户端解码 101（静默进入数据阶段）
  WebSocketServerCodec server_codec;
  auto sdec = server_codec.NewDecoder();
  auto senc = server_codec.NewEncoder();
  auto up = sdec->Feed(BufferView(handshake_wire));
  ASSERT_EQ(up.status, Decoder::Status::kFrame);
  auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
  ASSERT_NE(up_msg, nullptr);
  EXPECT_EQ(up_msg->accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  std::string accept_wire;
  ASSERT_TRUE(senc->Encode(WsAcceptResponse(up_msg->accept), &accept_wire).ok());
  EXPECT_EQ(cdec->Feed(BufferView(accept_wire)).status, Decoder::Status::kNeedMore);

  // 3) 服务端帧 → 客户端解码（服务端不掩码）
  std::string server_frame;
  ASSERT_TRUE(senc->Encode(WsMessage(WsOpcode::kText, "from-server"), &server_frame).ok());
  const auto cr = cdec->Feed(BufferView(server_frame));
  ASSERT_EQ(cr.status, Decoder::Status::kFrame);
  auto* cmsg = dynamic_cast<WsMessage*>(cr.message.get());
  ASSERT_NE(cmsg, nullptr);
  EXPECT_EQ(cmsg->opcode, WsOpcode::kText);
  EXPECT_EQ(cmsg->payload, "from-server");

  // 4) 客户端帧（必须掩码）→ 服务端解码器还原
  std::string client_frame;
  ASSERT_TRUE(cenc->Encode(WsMessage(WsOpcode::kText, "ping"), &client_frame).ok());
  EXPECT_EQ(static_cast<unsigned char>(client_frame[0]), 0x81u);
  EXPECT_EQ(static_cast<unsigned char>(client_frame[1]), 0x84u);  // MASK|4
  const auto sr = sdec->Feed(BufferView(client_frame));
  ASSERT_EQ(sr.status, Decoder::Status::kFrame);
  auto* smsg = dynamic_cast<WsMessage*>(sr.message.get());
  ASSERT_NE(smsg, nullptr);
  EXPECT_EQ(smsg->payload, "ping");
}

TEST(WebSocketCodecTest, ClientRejectsBadAcceptAndMaskedServerFrame) {
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  // 错误 Accept → kFatal kProtocolError
  {
    WebSocketClientCodec codec(copt);
    auto dec = codec.NewDecoder();
    const std::string bad_101 =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: WRONG\r\n\r\n";
    const auto r = dec->Feed(BufferView(bad_101));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
  }
  // 非 101 响应 → kFatal
  {
    WebSocketClientCodec codec(copt);
    auto dec = codec.NewDecoder();
    const auto r =
        dec->Feed(BufferView(std::string("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n")));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
  }
  // 服务端帧被掩码 → kFatal；伴随错误响应为掩码 Close 帧（1002）
  {
    WebSocketClientCodec codec(copt);
    auto dec = codec.NewDecoder();
    const std::string good_101 =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
    EXPECT_EQ(dec->Feed(BufferView(good_101)).status, Decoder::Status::kNeedMore);
    const auto r = dec->Feed(BufferView(MakeClientFrame(0x1, "masked-by-server")));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
    const std::string resp = dec->ErrorResponse(r.error);
    ASSERT_EQ(resp.size(), 8u);  // 2 头 + 4 掩码 + 2 载荷
    EXPECT_EQ(static_cast<unsigned char>(resp[0]), 0x88u);
    EXPECT_EQ(static_cast<unsigned char>(resp[1]), 0x82u);  // MASK|2
    const auto b2 = static_cast<unsigned char>(resp[2]);
    const auto b3 = static_cast<unsigned char>(resp[3]);
    EXPECT_EQ(static_cast<unsigned char>(resp[6]) ^ b2, 0x03u);  // code 1002 = 0x03EA
    EXPECT_EQ(static_cast<unsigned char>(resp[7]) ^ b3, 0xEAu);
  }
  // 握手后非法 UTF-8 文本 → kDecodeError（1007）
  {
    WebSocketClientCodec codec(copt);
    auto dec = codec.NewDecoder();
    const std::string good_101 =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
    EXPECT_EQ(dec->Feed(BufferView(good_101)).status, Decoder::Status::kNeedMore);
    // 服务端帧（不掩码）：0x81 0x02 0xFF 0xFE
    const std::string bad = std::string("\x81\x02\xFF\xFE", 4);
    const auto r = dec->Feed(BufferView(bad));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kDecodeError);
  }
}

TEST(WebSocketCodecTest, SubprotocolNegotiation) {
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  copt.subprotocols = {"chat.v1", "other"};
  WebSocketClientCodec client_codec(copt);
  auto cenc = client_codec.NewEncoder();
  auto cdec = client_codec.NewDecoder();

  WebSocketServerCodec::Options sopt;
  sopt.subprotocol = "chat.v1";
  WebSocketServerCodec server_codec(sopt);
  auto sdec = server_codec.NewDecoder();
  auto senc = server_codec.NewEncoder();

  // 客户端在握手请求中提议子协议列表
  std::string wire;
  ASSERT_TRUE(
      cenc->Encode(WsClientHandshakeRequest("example.com", "/ws", {"chat.v1", "other"}), &wire)
          .ok());
  EXPECT_NE(wire.find("Sec-WebSocket-Protocol: chat.v1, other\r\n"), std::string::npos);

  // 服务端选中并回显
  const auto up = sdec->Feed(BufferView(wire));
  ASSERT_EQ(up.status, Decoder::Status::kFrame);
  auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
  ASSERT_NE(up_msg, nullptr);
  EXPECT_EQ(up_msg->subprotocol, "chat.v1");

  std::string accept_wire;
  ASSERT_TRUE(
      senc->Encode(WsAcceptResponse(up_msg->accept, up_msg->subprotocol), &accept_wire).ok());
  EXPECT_NE(accept_wire.find("Sec-WebSocket-Protocol: chat.v1\r\n"), std::string::npos);
  EXPECT_EQ(cdec->Feed(BufferView(accept_wire)).status, Decoder::Status::kNeedMore);
  EXPECT_EQ(client_codec.selected_subprotocol(), "chat.v1");

  // 无交集：服务端不回显子协议，客户端 selected 为空
  {
    WebSocketClientCodec::Options c2;
    c2.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
    c2.subprotocols = {"chat.v2"};
    WebSocketClientCodec client2(c2);
    auto e2 = client2.NewEncoder();
    auto d2 = client2.NewDecoder();
    std::string wire2;
    ASSERT_TRUE(
        e2->Encode(WsClientHandshakeRequest("example.com", "/ws", {"chat.v2"}), &wire2).ok());
    WebSocketServerCodec server2(sopt);
    auto sd2 = server2.NewDecoder();
    auto se2 = server2.NewEncoder();
    const auto up2 = sd2->Feed(BufferView(wire2));
    ASSERT_EQ(up2.status, Decoder::Status::kFrame);
    auto* msg2 = dynamic_cast<WsUpgradeMessage*>(up2.message.get());
    ASSERT_NE(msg2, nullptr);
    EXPECT_TRUE(msg2->subprotocol.empty());
    std::string accept2;
    ASSERT_TRUE(se2->Encode(WsAcceptResponse(msg2->accept), &accept2).ok());
    EXPECT_EQ(accept2.find("Sec-WebSocket-Protocol"), std::string::npos);
    EXPECT_EQ(d2->Feed(BufferView(accept2)).status, Decoder::Status::kNeedMore);
    EXPECT_TRUE(client2.selected_subprotocol().empty());
  }
  // 服务端回显了客户端未提议的子协议 → 客户端握手失败
  {
    WebSocketClientCodec no_offer;
    auto d3 = no_offer.NewDecoder();
    const std::string accept_wire3 =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        WebSocketAcceptKey(no_offer.client_key()) + "\r\nSec-WebSocket-Protocol: rogue\r\n\r\n";
    const auto r = d3->Feed(BufferView(accept_wire3));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
  }
}

TEST(WebSocketCodecTest, PipelinedHandshakeAndFramesDrainInOrder) {
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  std::string all = kUpgradeRequest;
  all += MakeClientFrame(0x1, "one");
  all += MakeClientFrame(0x1, "two");
  auto r = dec->Feed(BufferView(all));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  ASSERT_NE(dynamic_cast<WsUpgradeMessage*>(r.message.get()), nullptr);

  r = dec->Feed(BufferView{});
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->payload, "one");

  r = dec->Feed(BufferView{});
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(r.message.get())->payload, "two");

  EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
  EXPECT_EQ(dec->buffered_bytes(), 0u);
}

// ---------------- T222：permessage-deflate（需 NETIO_WITH_ZLIB=ON） ----------------

#ifdef NETIO_HAVE_ZLIB
TEST(WebSocketCodecTest, PerMessageDeflateNegotiatesAndRoundTrips) {
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  copt.enable_permessage_deflate = true;
  WebSocketClientCodec client_codec(copt);
  auto cenc = client_codec.NewEncoder();
  auto cdec = client_codec.NewDecoder();

  WebSocketServerCodec::Options sopt;
  sopt.enable_permessage_deflate = true;
  WebSocketServerCodec server_codec(sopt);
  auto sdec = server_codec.NewDecoder();
  auto senc = server_codec.NewEncoder();

  // 1) 客户端提议扩展；服务端接受并回显（无上下文接管）
  std::string handshake_wire;
  ASSERT_TRUE(cenc->Encode(WsClientHandshakeRequest("example.com", "/ws"), &handshake_wire).ok());
  EXPECT_NE(handshake_wire.find("Sec-WebSocket-Extensions: permessage-deflate"), std::string::npos);
  const auto up = sdec->Feed(BufferView(handshake_wire));
  ASSERT_EQ(up.status, Decoder::Status::kFrame);
  auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
  ASSERT_NE(up_msg, nullptr);
  EXPECT_NE(up_msg->extension.find("permessage-deflate"), std::string::npos);
  EXPECT_NE(up_msg->extension.find("server_no_context_takeover"), std::string::npos);

  std::string accept_wire;
  ASSERT_TRUE(
      senc->Encode(WsAcceptResponse(up_msg->accept, "", up_msg->extension), &accept_wire).ok());
  EXPECT_NE(accept_wire.find("Sec-WebSocket-Extensions: permessage-deflate"), std::string::npos);
  EXPECT_EQ(cdec->Feed(BufferView(accept_wire)).status, Decoder::Status::kNeedMore);

  // 2) 客户端 → 服务端：大文本被压缩（RSV1 置位且帧更小），解码还原原文
  const std::string big_text(200, 'A');
  std::string client_frame;
  ASSERT_TRUE(cenc->Encode(WsMessage(WsOpcode::kText, big_text), &client_frame).ok());
  EXPECT_NE(static_cast<unsigned char>(client_frame[0]) & 0x40u, 0u) << "RSV1 not set";
  EXPECT_LT(client_frame.size(), big_text.size());
  const auto sr = sdec->Feed(BufferView(client_frame));
  ASSERT_EQ(sr.status, Decoder::Status::kFrame);
  auto* smsg = dynamic_cast<WsMessage*>(sr.message.get());
  ASSERT_NE(smsg, nullptr);
  EXPECT_EQ(smsg->opcode, WsOpcode::kText);
  EXPECT_EQ(smsg->payload, big_text);

  // 3) 服务端 → 客户端：同样压缩并还原
  std::string server_frame;
  ASSERT_TRUE(senc->Encode(WsMessage(WsOpcode::kText, big_text), &server_frame).ok());
  EXPECT_NE(static_cast<unsigned char>(server_frame[0]) & 0x40u, 0u);
  EXPECT_LT(server_frame.size(), big_text.size());
  const auto cr = cdec->Feed(BufferView(server_frame));
  ASSERT_EQ(cr.status, Decoder::Status::kFrame);
  auto* cmsg = dynamic_cast<WsMessage*>(cr.message.get());
  ASSERT_NE(cmsg, nullptr);
  EXPECT_EQ(cmsg->payload, big_text);

  // 4) 小消息不压缩（明文 RSV1=0，可直接解码）
  std::string small_frame;
  ASSERT_TRUE(cenc->Encode(WsMessage(WsOpcode::kText, "hi"), &small_frame).ok());
  EXPECT_EQ(static_cast<unsigned char>(small_frame[0]) & 0x40u, 0u);
  const auto sr2 = sdec->Feed(BufferView(small_frame));
  ASSERT_EQ(sr2.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(sr2.message.get())->payload, "hi");

  // 5) 控制帧不压缩
  std::string ping_frame;
  ASSERT_TRUE(senc->Encode(WsMessage(WsOpcode::kPing, std::string(40, 'p')), &ping_frame).ok());
  EXPECT_EQ(static_cast<unsigned char>(ping_frame[0]) & 0x40u, 0u);
}

TEST(WebSocketCodecTest, PerMessageDeflateRequiresBothSidesOptIn) {
  // 客户端不提议 → 服务端即使开启也不启用扩展，帧保持明文
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  WebSocketClientCodec client_codec(copt);
  auto cenc = client_codec.NewEncoder();
  auto cdec = client_codec.NewDecoder();
  WebSocketServerCodec::Options sopt;
  sopt.enable_permessage_deflate = true;
  WebSocketServerCodec server_codec(sopt);
  auto sdec = server_codec.NewDecoder();
  auto senc = server_codec.NewEncoder();

  std::string handshake_wire;
  ASSERT_TRUE(cenc->Encode(WsClientHandshakeRequest("example.com", "/ws"), &handshake_wire).ok());
  EXPECT_EQ(handshake_wire.find("Sec-WebSocket-Extensions"), std::string::npos);
  const auto up = sdec->Feed(BufferView(handshake_wire));
  ASSERT_EQ(up.status, Decoder::Status::kFrame);
  auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
  ASSERT_NE(up_msg, nullptr);
  EXPECT_TRUE(up_msg->extension.empty());
  std::string accept_wire;
  ASSERT_TRUE(senc->Encode(WsAcceptResponse(up_msg->accept), &accept_wire).ok());
  EXPECT_EQ(accept_wire.find("Sec-WebSocket-Extensions"), std::string::npos);
  EXPECT_EQ(cdec->Feed(BufferView(accept_wire)).status, Decoder::Status::kNeedMore);

  // 大消息明文传输（不压缩）
  const std::string big_text(200, 'B');
  std::string client_frame;
  ASSERT_TRUE(cenc->Encode(WsMessage(WsOpcode::kText, big_text), &client_frame).ok());
  EXPECT_EQ(static_cast<unsigned char>(client_frame[0]) & 0x40u, 0u);
  const auto sr = sdec->Feed(BufferView(client_frame));
  ASSERT_EQ(sr.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(sr.message.get())->payload, big_text);

  // 客户端提议但服务端未开启：服务端不回显扩展，客户端不启用压缩（仍可正常收发）
  WebSocketClientCodec::Options copt2;
  copt2.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  copt2.enable_permessage_deflate = true;
  WebSocketClientCodec client2(copt2);
  auto e2 = client2.NewEncoder();
  auto d2 = client2.NewDecoder();
  WebSocketServerCodec server2;  // 默认关闭扩展
  auto sd2 = server2.NewDecoder();
  auto se2 = server2.NewEncoder();
  std::string hw2;
  ASSERT_TRUE(e2->Encode(WsClientHandshakeRequest("example.com", "/ws"), &hw2).ok());
  const auto up2 = sd2->Feed(BufferView(hw2));
  ASSERT_EQ(up2.status, Decoder::Status::kFrame);
  auto* m2 = dynamic_cast<WsUpgradeMessage*>(up2.message.get());
  ASSERT_NE(m2, nullptr);
  EXPECT_TRUE(m2->extension.empty());
  std::string aw2;
  ASSERT_TRUE(se2->Encode(WsAcceptResponse(m2->accept), &aw2).ok());
  EXPECT_EQ(d2->Feed(BufferView(aw2)).status, Decoder::Status::kNeedMore);
  std::string cf2;
  ASSERT_TRUE(e2->Encode(WsMessage(WsOpcode::kText, big_text), &cf2).ok());
  EXPECT_EQ(static_cast<unsigned char>(cf2[0]) & 0x40u, 0u);
  const auto r2 = sd2->Feed(BufferView(cf2));
  ASSERT_EQ(r2.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(r2.message.get())->payload, big_text);
}
#endif

TEST(WebSocketCodecTest, ClientRejectsUnofferedExtension) {
  // 客户端未提议压缩，服务端却回显 permessage-deflate → 握手失败
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  WebSocketClientCodec codec(copt);
  auto dec = codec.NewDecoder();
  const std::string wire =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
      "Sec-WebSocket-Extensions: permessage-deflate\r\n\r\n";
  const auto r = dec->Feed(BufferView(wire));
  EXPECT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kProtocolError);
}

TEST(WebSocketCodecTest, ServerConsumesPeerCloseAfterCloseNotify) {
  // T223：CloseNotifyMessage 后收到对端 Close → 解码器静默消费（不再上抛给业务）
  WebSocketServerCodec codec;
  auto dec = codec.NewDecoder();
  DoHandshake(*dec);
  // 正常路径（未发通知）：对端 Close 作为帧交给业务处理器
  const auto normal = dec->Feed(BufferView(MakeClientFrame(0x8, "")));
  ASSERT_EQ(normal.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<WsMessage*>(normal.message.get())->opcode, WsOpcode::kClose);

  WebSocketServerCodec codec2;
  auto dec2 = codec2.NewDecoder();
  DoHandshake(*dec2);
  EXPECT_EQ(codec2.CloseNotifyMessage(), std::string("\x88\x02\x03\xE9", 4));
  // 通知已发出：对端 Close 被静默消费（不产生帧），后续输入也被忽略
  EXPECT_EQ(dec2->Feed(BufferView(MakeClientFrame(0x8, std::string("\x03\xE9", 2)))).status,
            Decoder::Status::kNeedMore);
  EXPECT_EQ(dec2->Feed(BufferView(MakeClientFrame(0x1, "ignored"))).status,
            Decoder::Status::kNeedMore);
}

}  // namespace
}  // namespace netio

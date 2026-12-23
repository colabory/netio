// T220 协议畸形流 fuzz 冒烟（确定性 xorshift，无 libFuzzer 依赖）：
// 对 HTTP 服务端/客户端、WebSocket 服务端/客户端 codec 与 RPC 编解码/路由喂入
// 随机字节与变异模板，断言：无崩溃、状态/消息不变量成立、缓冲上界不被突破。
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "netio/protocol/http_codec.h"
#include "netio/protocol/websocket_codec.h"
#include "netio/rpc/rpc_router.h"

namespace netio {
namespace {

struct Rng {
  std::uint64_t s;
  explicit Rng(std::uint64_t seed) : s(seed == 0 ? 0x9E3779B97F4A7C15ull : seed) {}
  std::uint64_t Next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  std::size_t Below(std::size_t n) { return static_cast<std::size_t>(Next() % (n == 0 ? 1 : n)); }
  std::uint8_t Byte() { return static_cast<std::uint8_t>(Next() & 0xFFu); }
};

std::string RandomBytes(Rng* rng, std::size_t max_len) {
  const std::size_t len = rng->Below(max_len + 1);
  std::string out;
  out.reserve(len);
  for (std::size_t i = 0; i < len; ++i) {
    out.push_back(static_cast<char>(rng->Byte()));
  }
  return out;
}

// 从模板派生变异样本：随机截断 / 翻转若干字节 / 拼接随机噪声。
std::string Mutate(Rng* rng, const std::string& base) {
  std::string out = base;
  const std::size_t flips = rng->Below(6);
  for (std::size_t i = 0; i < flips && !out.empty(); ++i) {
    out[rng->Below(out.size())] = static_cast<char>(rng->Byte());
  }
  if (!out.empty() && rng->Below(4) == 0) {
    out.resize(rng->Below(out.size() + 1));
  }
  if (rng->Below(4) == 0) {
    out += RandomBytes(rng, 32);
  }
  return out;
}

// 反复喂入并断言解码器不变量；出错后 Reset 继续（模拟畸形流处理）。
void FuzzDecoder(Decoder* dec, Rng* rng, const std::vector<std::string>& seeds, int iterations) {
  constexpr std::size_t kMaxBuffered = 64 * 1024;
  for (int i = 0; i < iterations; ++i) {
    std::string chunk;
    if (!seeds.empty() && rng->Below(2) == 0) {
      chunk = Mutate(rng, seeds[rng->Below(seeds.size())]);
    } else {
      chunk = RandomBytes(rng, 256);
    }
    Decoder::Result r = dec->Feed(BufferView(chunk));
    // 每次 Feed 后至多排空一帧
    if (r.status == Decoder::Status::kFrame) {
      ASSERT_NE(r.message, nullptr);
      r = dec->Feed(BufferView{});
    }
    switch (r.status) {
      case Decoder::Status::kNeedMore:
        break;
      case Decoder::Status::kFrame:
        ASSERT_NE(r.message, nullptr);
        dec->Reset();
        break;
      case Decoder::Status::kError:
      case Decoder::Status::kFatal:
        EXPECT_FALSE(r.error.ok());
        dec->Reset();
        break;
    }
    ASSERT_LE(dec->buffered_bytes(), kMaxBuffered) << "buffered bytes exceeded bound";
  }
}

TEST(ProtocolFuzzSmokeTest, HttpServerAndClientDecoders) {
  Rng rng(0xC0FFEE01ull);
  const std::vector<std::string> server_seeds = {
      "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n",
      "POST /echo HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello",
      "POST /c HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
  };
  const std::vector<std::string> client_seeds = {
      "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nworld",
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
      "HTTP/1.1 204 No Content\r\n\r\n",
  };
  HttpServerCodec::Options small_s;
  small_s.max_header_bytes = 512;
  small_s.max_body_bytes = 1024;
  HttpServerCodec server_codec(small_s);
  HttpClientCodec::Options small_c;
  small_c.max_header_bytes = 512;
  small_c.max_body_bytes = 1024;
  HttpClientCodec client_codec(small_c);
  auto sdec = server_codec.NewDecoder();
  auto cdec = client_codec.NewDecoder();
  FuzzDecoder(sdec.get(), &rng, server_seeds, 3000);
  FuzzDecoder(cdec.get(), &rng, client_seeds, 3000);
}

TEST(ProtocolFuzzSmokeTest, WebSocketServerAndClientDecoders) {
  Rng rng(0xC0FFEE02ull);
  const std::string upgrade =
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  std::string masked_text("\x81\x85\x37\xFA\x21\x3D", 6);
  for (char c : std::string("hello")) {
    masked_text.push_back(static_cast<char>(static_cast<std::uint8_t>(c) ^ 0x37u));
  }
  const std::vector<std::string> server_seeds = {upgrade + masked_text,
                                                 upgrade + std::string("\x81\x00", 2)};
  const std::string accepted =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
  const std::vector<std::string> client_seeds = {accepted + std::string("\x81\x05hello", 7),
                                                 accepted + std::string("\x88\x00", 2)};

  WebSocketServerCodec::Options sopt;
  sopt.max_header_bytes = 512;
  sopt.max_frame_bytes = 1024;
  WebSocketServerCodec server_codec(sopt);
  WebSocketClientCodec::Options copt;
  copt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
  copt.max_header_bytes = 512;
  copt.max_frame_bytes = 1024;
  WebSocketClientCodec client_codec(copt);
  auto sdec = server_codec.NewDecoder();
  auto cdec = client_codec.NewDecoder();
  FuzzDecoder(sdec.get(), &rng, server_seeds, 3000);
  FuzzDecoder(cdec.get(), &rng, client_seeds, 3000);
}

TEST(ProtocolFuzzSmokeTest, RpcCodecAndRouterWithRandomPayloads) {
  Rng rng(0xC0FFEE03ull);
  RpcRouter router;
  ASSERT_TRUE(
      router
          .Register("echo",
                    [](std::string_view b) -> Result<std::string> { return std::string(b); })
          .ok());
  for (int i = 0; i < 3000; ++i) {
    std::string payload = RandomBytes(&rng, 64);
    // 一半样本使用合法 8 字节 id 前缀
    if (rng.Below(2) == 0) {
      payload = std::string("abcdefgh") + payload;
    }
    std::string out;
    const Error e = router.Handle(payload, &out);
    if (e.ok()) {
      ASSERT_GE(out.size(), 8u + 5u);
      const auto resp = DecodeRpcResponse(std::string_view(out).substr(8));
      ASSERT_TRUE(resp.ok());
      if (resp.value().status != 0) {
        // 错误体至少包含 4 字节 code
        ASSERT_GE(resp.value().body.size(), 4u);
        ASSERT_TRUE(DecodeRpcErrorCode(resp.value().body).ok());
      }
    } else {
      EXPECT_EQ(e.code, ErrorCode::kProtocolError);
    }
    // 任意响应的解码均不得越界
    const auto rnd_resp = DecodeRpcResponse(RandomBytes(&rng, 48));
    if (rnd_resp.ok()) {
      EXPECT_EQ(rnd_resp.value().status == 0 || rnd_resp.value().status == 1, true);
    }
  }
}

}  // namespace
}  // namespace netio

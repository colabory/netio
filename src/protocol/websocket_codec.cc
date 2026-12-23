#include "netio/protocol/websocket_codec.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

#ifdef NETIO_HAVE_ZLIB
#include <zlib.h>
#endif

namespace netio {

struct WebSocketServerCodec::Shared {
  WebSocketServerCodec::Options opt;
  std::atomic<bool> deflate_active{false};  // 握手协商结果（T222）
  std::atomic<bool> notify_sent{false};     // 已发送 Close 1001（T223 关闭握手）
};

struct WebSocketClientCodec::Shared {
  std::string key;
  std::vector<std::string> subprotocols;
  std::string selected_subprotocol;  // Decoder 握手成功后写入
  std::uint8_t mask_seed[4] = {0x27, 0x5A, 0x91, 0xC3};
  bool enable_permessage_deflate = false;
  std::atomic<bool> deflate_active{false};  // 握手协商结果（T222）
};

namespace {

// ---------------------------------------------------------------------------
// SHA1（RFC3174，标准实现）
// ---------------------------------------------------------------------------

std::array<std::uint8_t, 20> Sha1(const std::string& data) {
  std::uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  std::vector<std::uint8_t> msg(data.begin(), data.end());
  const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
  msg.push_back(0x80u);
  while (msg.size() % 64 != 56) {
    msg.push_back(0u);
  }
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu));
  }
  for (std::size_t off = 0; off < msg.size(); off += 64) {
    std::uint32_t w[80] = {};
    for (int i = 0; i < 16; ++i) {
      const std::size_t p = off + static_cast<std::size_t>(i) * 4;
      w[i] = (static_cast<std::uint32_t>(msg[p]) << 24) |
             (static_cast<std::uint32_t>(msg[p + 1]) << 16) |
             (static_cast<std::uint32_t>(msg[p + 2]) << 8) | static_cast<std::uint32_t>(msg[p + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      const std::uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = (v << 1) | (v >> 31);
    }
    std::uint32_t a = h[0];
    std::uint32_t b = h[1];
    std::uint32_t c = h[2];
    std::uint32_t d = h[3];
    std::uint32_t e = h[4];
    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const std::uint32_t temp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
      e = d;
      d = c;
      c = (b << 30) | (b >> 2);
      b = a;
      a = temp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::array<std::uint8_t, 20> out{};
  for (int i = 0; i < 5; ++i) {
    out[static_cast<std::size_t>(i) * 4] = static_cast<std::uint8_t>(h[i] >> 24);
    out[static_cast<std::size_t>(i) * 4 + 1] = static_cast<std::uint8_t>(h[i] >> 16);
    out[static_cast<std::size_t>(i) * 4 + 2] = static_cast<std::uint8_t>(h[i] >> 8);
    out[static_cast<std::size_t>(i) * 4 + 3] = static_cast<std::uint8_t>(h[i]);
  }
  return out;
}

std::string Base64Encode(const std::uint8_t* data, std::size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (std::size_t i = 0; i < len; i += 3) {
    std::uint32_t n = static_cast<std::uint32_t>(data[i]) << 16;
    if (i + 1 < len) {
      n |= static_cast<std::uint32_t>(data[i + 1]) << 8;
    }
    if (i + 2 < len) {
      n |= static_cast<std::uint32_t>(data[i + 2]);
    }
    out.push_back(kTable[(n >> 18) & 0x3Fu]);
    out.push_back(kTable[(n >> 12) & 0x3Fu]);
    out.push_back(i + 1 < len ? kTable[(n >> 6) & 0x3Fu] : '=');
    out.push_back(i + 2 < len ? kTable[n & 0x3Fu] : '=');
  }
  return out;
}

std::string RandomKey() {
  std::random_device rd;
  std::uint8_t bytes[16];
  for (auto& b : bytes) {
    b = static_cast<std::uint8_t>(rd() & 0xFFu);
  }
  return Base64Encode(bytes, sizeof(bytes));
}

std::array<std::uint8_t, 4> RandomMaskSeed() {
  std::random_device rd;
  std::array<std::uint8_t, 4> seed{};
  for (auto& b : seed) {
    b = static_cast<std::uint8_t>(rd() & 0xFFu);
  }
  return seed;
}

std::string ToLower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

bool ContainsCaseInsensitive(std::string_view haystack, std::string_view needle) {
  return ToLower(haystack).find(ToLower(needle)) != std::string::npos;
}

std::string_view TrimOws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

// 逗号分隔列表 → vector（去空白、忽略空项）。
std::vector<std::string> SplitHeaderList(std::string_view value) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= value.size()) {
    const std::size_t comma = value.find(',', pos);
    const std::string_view item = TrimOws(
        comma == std::string_view::npos ? value.substr(pos) : value.substr(pos, comma - pos));
    if (!item.empty()) {
      out.emplace_back(item);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1;
  }
  return out;
}

constexpr char kAcceptGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

bool IsControlOpcode(WsOpcode op) {
  return op == WsOpcode::kClose || op == WsOpcode::kPing || op == WsOpcode::kPong;
}

// 严格 UTF-8 校验（RFC3629）：拒绝过长编码、代理区、越界码点与非法续字节。
bool IsValidUtf8(std::string_view s) {
  std::size_t i = 0;
  const std::size_t n = s.size();
  while (i < n) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80u) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    std::uint32_t cp = 0;
    if ((c & 0xE0u) == 0xC0u) {
      len = 2;
      cp = c & 0x1Fu;
    } else if ((c & 0xF0u) == 0xE0u) {
      len = 3;
      cp = c & 0x0Fu;
    } else if ((c & 0xF8u) == 0xF0u) {
      len = 4;
      cp = c & 0x07u;
    } else {
      return false;
    }
    if (i + len > n) {
      return false;
    }
    for (std::size_t k = 1; k < len; ++k) {
      const auto cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0u) != 0x80u) {
        return false;
      }
      cp = (cp << 6) | (cc & 0x3Fu);
    }
    if (len == 2 && cp < 0x80u) {
      return false;
    }
    if (len == 3 && (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu))) {
      return false;
    }
    if (len == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) {
      return false;
    }
    i += len;
  }
  return true;
}

// RFC6455 §7.4：允许出现在 Close 帧中的状态码。
bool IsValidCloseCode(std::uint32_t code) {
  if (code >= 3000u && code <= 4999u) {
    return true;
  }
  switch (code) {
    case 1000u:
    case 1001u:
    case 1002u:
    case 1003u:
    case 1007u:
    case 1008u:
    case 1009u:
    case 1010u:
    case 1011u:
    case 1012u:
    case 1013u:
    case 1014u:
      return true;
    default:
      return false;
  }
}

// 构造小载荷（<126）掩码帧（Close 错误响应 / 客户端关闭通知用）：mask[i] = seed[i] ^ frame_no。
std::string MakeMaskedFrame(const std::uint8_t seed[4], std::uint8_t frame_no, std::uint8_t opcode,
                            std::string_view payload) {
  std::uint8_t mask[4];
  for (int i = 0; i < 4; ++i) {
    mask[i] = static_cast<std::uint8_t>(seed[i] ^ frame_no);
  }
  std::string out;
  out.push_back(static_cast<char>(0x80u | (opcode & 0x0Fu)));
  out.push_back(static_cast<char>(0x80u | (payload.size() & 0x7Fu)));
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<char>(mask[i]));
  }
  for (std::size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ mask[i % 4]));
  }
  return out;
}

std::string ClosePayload(std::uint16_t code) {
  std::string p;
  p.push_back(static_cast<char>((code >> 8) & 0xFFu));
  p.push_back(static_cast<char>(code & 0xFFu));
  return p;
}

// ---------------------------------------------------------------------------
// permessage-deflate（T222，RFC7692/7697；无上下文接管：每条消息独立 raw deflate）
// 仅在编译开启 NETIO_WITH_ZLIB 时可用；否则均返回失败（不启用压缩）。
// ---------------------------------------------------------------------------

#ifdef NETIO_HAVE_ZLIB
std::string DeflateRaw(std::string_view input) {
  z_stream zs{};
  if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) !=
      Z_OK) {
    return std::string();
  }
  std::string out;
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());
  char buf[2048];
  int rc = Z_OK;
  for (;;) {
    zs.next_out = reinterpret_cast<Bytef*>(buf);
    zs.avail_out = sizeof(buf);
    rc = deflate(&zs, Z_SYNC_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END) {
      break;
    }
    out.append(buf, sizeof(buf) - zs.avail_out);
    if (zs.avail_in == 0 && zs.avail_out != 0) {
      break;  // 输入耗尽且同步刷新已全部输出
    }
  }
  deflateEnd(&zs);
  if (rc != Z_OK && rc != Z_STREAM_END) {
    return std::string();
  }
  // RFC7697：去掉尾部 4 字节 00 00 FF FF（由对端 inflate 前补回）
  if (out.size() >= 4 && static_cast<unsigned char>(out[out.size() - 4]) == 0x00 &&
      static_cast<unsigned char>(out[out.size() - 3]) == 0x00 &&
      static_cast<unsigned char>(out[out.size() - 2]) == 0xFF &&
      static_cast<unsigned char>(out[out.size() - 1]) == 0xFF) {
    out.resize(out.size() - 4);
  }
  return out;
}

bool InflateRaw(std::string_view input, std::size_t max_out, std::string* out) {
  z_stream zs{};
  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
    return false;
  }
  std::string data(input);
  data.append("\x00\x00\xFF\xFF", 4);
  zs.next_in = reinterpret_cast<Bytef*>(&data[0]);
  zs.avail_in = static_cast<uInt>(data.size());
  out->clear();
  char buf[2048];
  int rc = Z_OK;
  for (;;) {
    zs.next_out = reinterpret_cast<Bytef*>(buf);
    zs.avail_out = sizeof(buf);
    rc = inflate(&zs, Z_SYNC_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
      break;
    }
    const std::size_t produced = sizeof(buf) - zs.avail_out;
    if (out->size() + produced > max_out) {
      inflateEnd(&zs);
      return false;
    }
    out->append(buf, produced);
    if (rc == Z_STREAM_END) {
      break;
    }
    if (zs.avail_in == 0 && zs.avail_out != 0) {
      break;  // 输入耗尽且输出全部写完
    }
  }
  inflateEnd(&zs);
  return rc == Z_OK || rc == Z_STREAM_END || rc == Z_BUF_ERROR;
}
#else
std::string DeflateRaw(std::string_view input) {
  (void)input;
  return std::string();
}

bool InflateRaw(std::string_view input, std::size_t max_out, std::string* out) {
  (void)input;
  (void)max_out;
  (void)out;
  return false;
}
#endif

// 编码服务端帧（不掩码）或客户端帧（掩码）的公共实现；rsv1 = permessage-deflate 压缩标记。
std::string EncodeFrame(WsOpcode opcode, const std::string& payload, const std::uint8_t* mask,
                        bool rsv1 = false) {
  const std::size_t len = payload.size();
  std::string wire;
  wire.reserve(len + 14);
  wire.push_back(
      static_cast<char>(0x80u | (rsv1 ? 0x40u : 0x00u) | static_cast<std::uint8_t>(opcode)));
  const std::uint8_t mask_bit = mask != nullptr ? 0x80u : 0x00u;
  if (len < 126) {
    wire.push_back(static_cast<char>(mask_bit | len));
  } else if (len < 65536) {
    wire.push_back(static_cast<char>(mask_bit | 126u));
    wire.push_back(static_cast<char>((len >> 8) & 0xFFu));
    wire.push_back(static_cast<char>(len & 0xFFu));
  } else {
    wire.push_back(static_cast<char>(mask_bit | 127u));
    for (int i = 7; i >= 0; --i) {
      wire.push_back(static_cast<char>((static_cast<std::uint64_t>(len) >> (i * 8)) & 0xFFu));
    }
  }
  if (mask != nullptr) {
    wire.append(reinterpret_cast<const char*>(mask), 4);
    for (std::size_t i = 0; i < len; ++i) {
      wire.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ mask[i % 4]));
    }
  } else {
    wire += payload;
  }
  return wire;
}

// ---------------------------------------------------------------------------
// 帧解析（服务端与客户端共用；expect_masked 决定掩码要求）
// ---------------------------------------------------------------------------

enum class FrameStep { kFrame, kContinue, kNeedMore, kFatal };

FrameStep ParseFrameStep(std::string* buf, bool expect_masked, std::size_t max_frame_bytes,
                         bool deflate_active, bool* fragmenting, WsOpcode* frag_opcode,
                         std::string* frag, bool* frag_compressed,
                         std::unique_ptr<Message>* out_msg, Error* out_err) {
  if (buf->size() < 2) {
    return FrameStep::kNeedMore;
  }
  const auto b0 = static_cast<std::uint8_t>((*buf)[0]);
  const auto b1 = static_cast<std::uint8_t>((*buf)[1]);
  const bool fin = (b0 & 0x80u) != 0;
  const bool rsv1 = (b0 & 0x40u) != 0;
  const std::uint8_t rsv_rest = static_cast<std::uint8_t>(b0 & 0x30u);
  const auto opcode = static_cast<WsOpcode>(b0 & 0x0Fu);
  const bool masked = (b1 & 0x80u) != 0;
  const std::uint8_t len7 = static_cast<std::uint8_t>(b1 & 0x7Fu);

  const auto fail = [&](ErrorCode code, const char* detail) {
    buf->clear();
    frag->clear();
    *fragmenting = false;
    *frag_compressed = false;
    *out_err = Error{code, 0, detail};
    return FrameStep::kFatal;
  };
  if (rsv_rest != 0) {
    return fail(ErrorCode::kProtocolError, "WebSocket: reserved bits set");
  }
  const bool is_control = IsControlOpcode(opcode);
  const bool is_data = opcode == WsOpcode::kText || opcode == WsOpcode::kBinary;
  if (!is_control && !is_data && opcode != WsOpcode::kContinuation) {
    return fail(ErrorCode::kProtocolError, "WebSocket: unknown opcode");
  }
  // T222：RSV1 仅允许出现在已协商 permessage-deflate 的数据消息首帧上。
  if (rsv1 && (!is_data || !deflate_active)) {
    return fail(ErrorCode::kProtocolError, "WebSocket: reserved bits set");
  }
  if (masked != expect_masked) {
    return fail(ErrorCode::kProtocolError, expect_masked ? "WebSocket: client frame not masked"
                                                         : "WebSocket: server frame masked");
  }
  if (is_control && (!fin || len7 > 125)) {
    return fail(ErrorCode::kProtocolError, "WebSocket: bad control frame");
  }

  std::size_t header_len = 2;
  std::uint64_t payload_len = len7;
  if (len7 == 126) {
    if (buf->size() < 4) {
      return FrameStep::kNeedMore;
    }
    payload_len = (static_cast<std::uint64_t>(static_cast<std::uint8_t>((*buf)[2])) << 8) |
                  static_cast<std::uint64_t>(static_cast<std::uint8_t>((*buf)[3]));
    header_len = 4;
  } else if (len7 == 127) {
    if (buf->size() < 10) {
      return FrameStep::kNeedMore;
    }
    payload_len = 0;
    for (std::size_t i = 0; i < 8; ++i) {
      payload_len =
          (payload_len << 8) | static_cast<std::uint64_t>(static_cast<std::uint8_t>((*buf)[2 + i]));
    }
    header_len = 10;
  }
  if (payload_len > max_frame_bytes) {
    return fail(ErrorCode::kFrameTooLarge, "WebSocket: frame too large");
  }
  const std::size_t mask_len = masked ? 4 : 0;
  const std::size_t total = header_len + mask_len + static_cast<std::size_t>(payload_len);
  if (buf->size() < total) {
    return FrameStep::kNeedMore;
  }
  std::string payload(static_cast<std::size_t>(payload_len), '\0');
  const char* const src = buf->data() + header_len + mask_len;
  if (masked) {
    const auto* const mask = reinterpret_cast<const std::uint8_t*>(buf->data() + header_len);
    for (std::size_t i = 0; i < payload.size(); ++i) {
      payload[i] = static_cast<char>(static_cast<std::uint8_t>(src[i]) ^ mask[i % 4]);
    }
  } else if (!payload.empty()) {
    std::memcpy(payload.data(), src, payload.size());
  }
  buf->erase(0, total);

  if (is_control) {
    if (opcode == WsOpcode::kClose) {
      // RFC6455 §5.5.1 / §7.4：Close 载荷 = 可选 2 字节状态码 + UTF-8 原因
      if (payload.size() == 1) {
        return fail(ErrorCode::kProtocolError, "WebSocket: bad close payload length");
      }
      if (payload.size() >= 2) {
        const auto code =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(payload[0])) << 8) |
            static_cast<std::uint32_t>(static_cast<unsigned char>(payload[1]));
        if (!IsValidCloseCode(code)) {
          return fail(ErrorCode::kProtocolError, "WebSocket: bad close code");
        }
        if (!IsValidUtf8(std::string_view(payload).substr(2))) {
          return fail(ErrorCode::kDecodeError, "WebSocket: invalid UTF-8 in close reason");
        }
      }
    }
    *out_msg = std::make_unique<WsMessage>(opcode, std::move(payload));
    return FrameStep::kFrame;
  }
  if (is_data) {
    if (*fragmenting) {
      return fail(ErrorCode::kProtocolError, "WebSocket: data frame during fragmentation");
    }
    if (fin) {
      if (rsv1) {
        std::string inflated;
        if (!InflateRaw(payload, max_frame_bytes, &inflated)) {
          return fail(ErrorCode::kDecodeError, "WebSocket: invalid compressed payload");
        }
        payload = std::move(inflated);
      }
      if (opcode == WsOpcode::kText && !IsValidUtf8(payload)) {
        return fail(ErrorCode::kDecodeError, "WebSocket: invalid UTF-8 in text frame");
      }
      *out_msg = std::make_unique<WsMessage>(opcode, std::move(payload));
      return FrameStep::kFrame;
    }
    *fragmenting = true;
    *frag_opcode = opcode;
    *frag_compressed = rsv1;
    *frag = std::move(payload);
    return FrameStep::kContinue;  // 继续累积
  }
  // kContinuation
  if (!*fragmenting) {
    return fail(ErrorCode::kProtocolError, "WebSocket: unexpected continuation");
  }
  if (frag->size() + payload.size() > max_frame_bytes) {
    return fail(ErrorCode::kFrameTooLarge, "WebSocket: fragmented message too large");
  }
  *frag += payload;
  if (!fin) {
    return FrameStep::kContinue;
  }
  if (*frag_compressed) {
    std::string inflated;
    if (!InflateRaw(*frag, max_frame_bytes, &inflated)) {
      return fail(ErrorCode::kDecodeError, "WebSocket: invalid compressed payload");
    }
    *frag = std::move(inflated);
  }
  if (*frag_opcode == WsOpcode::kText && !IsValidUtf8(*frag)) {
    return fail(ErrorCode::kDecodeError, "WebSocket: invalid UTF-8 in fragmented text");
  }
  *out_msg = std::make_unique<WsMessage>(*frag_opcode, std::move(*frag));
  frag->clear();
  *fragmenting = false;
  *frag_compressed = false;
  return FrameStep::kFrame;
}

// ---------------------------------------------------------------------------
// 服务端 Decoder / Encoder
// ---------------------------------------------------------------------------

class WsServerDecoder final : public Decoder {
 public:
  explicit WsServerDecoder(std::shared_ptr<WebSocketServerCodec::Shared> shared)
      : shared_(std::move(shared)) {}

  Result Feed(BufferView input) override {
    if (peer_close_done_) {
      return NeedMore();  // T223：已收到对端 Close，忽略后续数据，等待对端关闭 TCP
    }
    if (!input.empty()) {
      buf_.append(input.data(), input.size());
    }
    if (!handshake_done_) {
      Result r;
      TryHandshake(&r);  // 成功产出 WsUpgradeMessage；否则 NeedMore/Fatal
      return r;
    }
    for (;;) {
      Error err{};
      std::unique_ptr<Message> msg;
      switch (ParseFrameStep(&buf_, /*expect_masked=*/true, shared_->opt.max_frame_bytes,
                             shared_->deflate_active.load(), &fragmenting_, &frag_opcode_, &frag_,
                             &frag_compressed_, &msg, &err)) {
        case FrameStep::kContinue:
          continue;
        case FrameStep::kNeedMore:
          return NeedMore();
        case FrameStep::kFatal: {
          Result r;
          r.status = Status::kFatal;
          r.error = err;
          return r;
        }
        case FrameStep::kFrame: {
          auto* ws = dynamic_cast<WsMessage*>(msg.get());
          if (ws != nullptr && ws->opcode == WsOpcode::kClose && shared_->notify_sent.load()) {
            // T223：我方已发送 Close(1001)，对端 Close 即关闭握手完成：静默消费，等待 EOF。
            peer_close_done_ = true;
            buf_.clear();
            return NeedMore();
          }
          Result r;
          r.status = Status::kFrame;
          r.message = std::move(msg);
          return r;
        }
      }
    }
  }

  void Reset() override {
    buf_.clear();
    handshake_done_ = false;
    frag_.clear();
    fragmenting_ = false;
    frag_compressed_ = false;
    peer_close_done_ = false;
  }

  std::size_t buffered_bytes() const noexcept override { return buf_.size() + frag_.size(); }

  // T207：握手期返回 HTTP 错误响应（400/426）；握手后按 RFC6455 发送 Close 帧后断开。
  std::string ErrorResponse(const Error& err) override {
    if (!handshake_done_) {
      if (err.code == ErrorCode::kUnsupported) {
        return "HTTP/1.1 426 Upgrade Required\r\nSec-WebSocket-Version: 13\r\n"
               "Connection: close\r\nContent-Length: 0\r\n\r\n";
      }
      return "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    }
    std::uint16_t code = 1002;  // protocol error
    if (err.code == ErrorCode::kDecodeError) {
      code = 1007;  // invalid payload data（非法 UTF-8）
    } else if (err.code == ErrorCode::kFrameTooLarge) {
      code = 1009;  // message too big
    }
    return closeframe(code);
  }

 private:
  static std::string closeframe(std::uint16_t code) {
    std::string out;
    out.push_back(static_cast<char>(0x88u));
    out.push_back(static_cast<char>(0x02u));
    out.push_back(static_cast<char>((code >> 8) & 0xFFu));
    out.push_back(static_cast<char>(code & 0xFFu));
    return out;
  }

  static Result NeedMore() {
    Result r;
    r.status = Status::kNeedMore;
    return r;
  }
  static Result Fatal(ErrorCode code, const char* detail) {
    Result r;
    r.status = Status::kFatal;
    r.error = Error{code, 0, detail};
    return r;
  }

  // 握手处理：成功 → *out 为 WsUpgradeMessage 帧；否则 NeedMore/Fatal。
  void TryHandshake(Result* out) {
    const std::size_t hend = buf_.find("\r\n\r\n");
    if (hend == std::string::npos) {
      if (buf_.size() > shared_->opt.max_header_bytes) {
        buf_.clear();
        *out = Fatal(ErrorCode::kProtocolError, "WebSocket handshake too large");
        return;
      }
      *out = NeedMore();
      return;
    }
    const std::size_t head_len = hend + 4;
    if (head_len > shared_->opt.max_header_bytes) {
      buf_.clear();
      *out = Fatal(ErrorCode::kProtocolError, "WebSocket handshake too large");
      return;
    }
    std::string accept;
    std::string selected;
    std::string extension;
    bool deflate_active = false;
    const Error e = ParseHandshake(std::string_view(buf_.data(), hend), shared_->opt, &accept,
                                   &selected, &extension, &deflate_active);
    if (!e.ok()) {
      buf_.clear();
      *out = Fatal(e.code, e.detail);
      return;
    }
    shared_->deflate_active.store(deflate_active);
    buf_.erase(0, head_len);
    handshake_done_ = true;
    out->status = Status::kFrame;
    out->message = std::make_unique<WsUpgradeMessage>(std::move(accept), std::move(selected),
                                                      std::move(extension));
  }

  static Error ParseHandshake(std::string_view head, const WebSocketServerCodec::Options& opt,
                              std::string* accept, std::string* selected, std::string* extension,
                              bool* deflate_active) {  // NOLINT(readability-non-const-parameter)
    // 请求行：GET <target> HTTP/1.1
    const std::size_t first_nl = head.find("\r\n");
    const std::string_view request_line =
        first_nl == std::string_view::npos ? head : head.substr(0, first_nl);
    if (request_line.rfind("GET ", 0) != 0) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket handshake: not GET"};
    }
    if (request_line.find(" HTTP/1.1") == std::string_view::npos) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket handshake: HTTP/1.1 required"};
    }
    bool has_upgrade = false;
    bool has_connection = false;
    std::string key;
    std::string version;
    std::vector<std::string> offered;
    std::string extensions_offered;
    if (first_nl != std::string_view::npos) {
      std::string_view rest = head.substr(first_nl + 2);
      while (!rest.empty()) {
        const std::size_t nl = rest.find("\r\n");
        const std::string_view line = nl == std::string_view::npos ? rest : rest.substr(0, nl);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
          const std::string name = ToLower(TrimOws(line.substr(0, colon)));
          const std::string_view value = TrimOws(line.substr(colon + 1));
          if (name == "upgrade") {
            has_upgrade = ContainsCaseInsensitive(value, "websocket");
          } else if (name == "connection") {
            has_connection = ContainsCaseInsensitive(value, "upgrade");
          } else if (name == "sec-websocket-key") {
            key.assign(value);
          } else if (name == "sec-websocket-version") {
            version.assign(value);
          } else if (name == "sec-websocket-protocol") {
            offered = SplitHeaderList(value);
          } else if (name == "sec-websocket-extensions") {
            extensions_offered.assign(value);
          }
        }
        if (nl == std::string_view::npos) {
          break;
        }
        rest.remove_prefix(nl + 2);
      }
    }
    if (!has_upgrade || !has_connection) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket handshake: missing upgrade headers"};
    }
    if (version != "13") {
      // RFC6455 §4.2.2：版本不支持 → 426 Upgrade Required + Sec-WebSocket-Version
      return Error{ErrorCode::kUnsupported, 0, "WebSocket unsupported version"};
    }
    if (key.empty()) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket handshake: missing key"};
    }
    *accept = WebSocketAcceptKey(key);
    // T217：子协议协商——服务端配置了 subprotocol 且客户端列表包含它时选中。
    if (!opt.subprotocol.empty()) {
      for (const auto& p : offered) {
        if (p == opt.subprotocol) {
          *selected = opt.subprotocol;
          break;
        }
      }
    }
    // T222：permessage-deflate 协商（仅编译开启 zlib 且双方均支持时启用；无上下文接管模式）。
    if (opt.enable_permessage_deflate && !extensions_offered.empty() &&
        ContainsCaseInsensitive(extensions_offered, "permessage-deflate")) {
#ifdef NETIO_HAVE_ZLIB
      *deflate_active = true;
      *extension = "permessage-deflate; server_no_context_takeover; client_no_context_takeover";
#else
      (void)deflate_active;
      (void)extension;
#endif
    }
    return Error{};
  }

  std::shared_ptr<WebSocketServerCodec::Shared> shared_;
  std::string buf_;
  bool handshake_done_ = false;
  bool fragmenting_ = false;
  WsOpcode frag_opcode_ = WsOpcode::kText;
  std::string frag_;
  bool frag_compressed_ = false;
  bool peer_close_done_ = false;
};

class WsServerEncoder final : public Encoder {
 public:
  explicit WsServerEncoder(std::shared_ptr<WebSocketServerCodec::Shared> shared)
      : shared_(std::move(shared)) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "WsServerEncoder null out"};
    }
    if (const auto* accept = dynamic_cast<const WsAcceptResponse*>(&msg)) {
      std::string wire =
          "HTTP/1.1 101 Switching Protocols\r\n"
          "Upgrade: websocket\r\n"
          "Connection: Upgrade\r\n"
          "Sec-WebSocket-Accept: ";
      wire += accept->accept;
      wire += "\r\n";
      if (!accept->subprotocol.empty()) {
        wire += "Sec-WebSocket-Protocol: ";
        wire += accept->subprotocol;
        wire += "\r\n";
      }
      if (!accept->extension.empty()) {
        wire += "Sec-WebSocket-Extensions: ";
        wire += accept->extension;
        wire += "\r\n";
      }
      wire += "\r\n";
      out->append(wire);
      return Error{};
    }
    const auto* ws = dynamic_cast<const WsMessage*>(&msg);
    if (ws == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "WsServerEncoder: unexpected message type"};
    }
    if (IsControlOpcode(ws->opcode) && ws->payload.size() > 125) {
      return Error{ErrorCode::kEncodeError, 0, "WebSocket: control frame payload > 125"};
    }
    // T222：协商启用压缩且数据帧足够大时压缩（压缩后不变小则明文发送）。
    bool compressed = false;
    std::string payload = ws->payload;
    if (!IsControlOpcode(ws->opcode) && shared_->deflate_active.load() && payload.size() >= 24) {
      std::string deflated = DeflateRaw(payload);
      if (!deflated.empty() && deflated.size() < payload.size()) {
        payload = std::move(deflated);
        compressed = true;
      }
    }
    out->append(EncodeFrame(ws->opcode, payload, nullptr, compressed));
    return Error{};
  }

 private:
  std::shared_ptr<WebSocketServerCodec::Shared> shared_;
};

// ---------------------------------------------------------------------------
// 客户端 Decoder / Encoder / Codec（T217）
// ---------------------------------------------------------------------------

class WsClientDecoder final : public Decoder {
 public:
  WsClientDecoder(std::shared_ptr<WebSocketClientCodec::Shared> shared,
                  const WebSocketClientCodec::Options& opt)
      : shared_(std::move(shared)), opt_(opt) {}

  Result Feed(BufferView input) override {
    if (!input.empty()) {
      buf_.append(input.data(), input.size());
    }
    for (;;) {
      if (!handshake_done_) {
        const std::size_t hend = buf_.find("\r\n\r\n");
        if (hend == std::string::npos) {
          if (buf_.size() > opt_.max_header_bytes) {
            buf_.clear();
            return Fatal(ErrorCode::kFrameTooLarge, "WebSocket handshake response too large");
          }
          return NeedMore();
        }
        const std::size_t head_len = hend + 4;
        if (head_len > opt_.max_header_bytes) {
          buf_.clear();
          return Fatal(ErrorCode::kFrameTooLarge, "WebSocket handshake response too large");
        }
        const Error e = ParseHandshakeResponse(std::string_view(buf_.data(), hend), *shared_);
        if (!e.ok()) {
          buf_.clear();
          return Fatal(e.code, e.detail);
        }
        buf_.erase(0, head_len);
        handshake_done_ = true;
        continue;  // 继续解析缓冲中可能紧随的数据帧
      }
      Error err{};
      std::unique_ptr<Message> msg;
      switch (ParseFrameStep(&buf_, /*expect_masked=*/false, opt_.max_frame_bytes,
                             shared_->deflate_active.load(), &fragmenting_, &frag_opcode_, &frag_,
                             &frag_compressed_, &msg, &err)) {
        case FrameStep::kContinue:
          continue;
        case FrameStep::kNeedMore:
          return NeedMore();
        case FrameStep::kFatal: {
          Result r;
          r.status = Status::kFatal;
          r.error = err;
          return r;
        }
        case FrameStep::kFrame: {
          Result r;
          r.status = Status::kFrame;
          r.message = std::move(msg);
          return r;
        }
      }
    }
  }

  void Reset() override {
    buf_.clear();
    handshake_done_ = false;
    frag_.clear();
    fragmenting_ = false;
    frag_compressed_ = false;
  }

  std::size_t buffered_bytes() const noexcept override { return buf_.size() + frag_.size(); }

  // T217：握手后协议错误 → 发送掩码 Close 帧（1002/1007/1009）；握手期直接断开。
  std::string ErrorResponse(const Error& err) override {
    if (!handshake_done_) {
      return std::string();
    }
    std::uint16_t code = 1002;
    if (err.code == ErrorCode::kDecodeError) {
      code = 1007;
    } else if (err.code == ErrorCode::kFrameTooLarge) {
      code = 1009;
    }
    return MakeMaskedFrame(shared_->mask_seed, 0, 0x8, ClosePayload(code));
  }

 private:
  static Result NeedMore() {
    Result r;
    r.status = Status::kNeedMore;
    return r;
  }
  static Result Fatal(ErrorCode code, const char* detail) {
    Result r;
    r.status = Status::kFatal;
    r.error = Error{code, 0, detail};
    return r;
  }

  static Error ParseHandshakeResponse(std::string_view head, WebSocketClientCodec::Shared& shared) {
    const std::size_t first_nl = head.find("\r\n");
    const std::string_view status_line =
        first_nl == std::string_view::npos ? head : head.substr(0, first_nl);
    const bool is_101 =
        status_line.rfind("HTTP/1.1 101", 0) == 0 || status_line.rfind("HTTP/1.0 101", 0) == 0;
    if (!is_101 || (status_line.size() > 12 && status_line[12] != ' ')) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket client: handshake rejected"};
    }
    bool has_upgrade = false;
    bool has_connection = false;
    std::string accept;
    std::string proto;
    std::string extensions;
    if (first_nl != std::string_view::npos) {
      std::string_view rest = head.substr(first_nl + 2);
      while (!rest.empty()) {
        const std::size_t nl = rest.find("\r\n");
        const std::string_view line = nl == std::string_view::npos ? rest : rest.substr(0, nl);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
          const std::string name = ToLower(TrimOws(line.substr(0, colon)));
          const std::string_view value = TrimOws(line.substr(colon + 1));
          if (name == "upgrade") {
            has_upgrade = ContainsCaseInsensitive(value, "websocket");
          } else if (name == "connection") {
            has_connection = ContainsCaseInsensitive(value, "upgrade");
          } else if (name == "sec-websocket-accept") {
            accept.assign(value);
          } else if (name == "sec-websocket-protocol") {
            proto.assign(value);
          } else if (name == "sec-websocket-extensions") {
            extensions.assign(value);
          }
        }
        if (nl == std::string_view::npos) {
          break;
        }
        rest.remove_prefix(nl + 2);
      }
    }
    if (!has_upgrade || !has_connection) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket client: missing upgrade headers"};
    }
    if (accept != WebSocketAcceptKey(shared.key)) {
      return Error{ErrorCode::kProtocolError, 0, "WebSocket client: bad accept key"};
    }
    if (!proto.empty()) {
      bool offered = false;
      for (const auto& p : shared.subprotocols) {
        if (p == proto) {
          offered = true;
          break;
        }
      }
      if (!offered) {
        return Error{ErrorCode::kProtocolError, 0, "WebSocket client: unexpected subprotocol"};
      }
    }
    // T222：仅当客户端提议且编译开启 zlib 时接受服务端选中的 permessage-deflate。
    if (!extensions.empty()) {
      bool ok_ext = false;
#ifdef NETIO_HAVE_ZLIB
      ok_ext = shared.enable_permessage_deflate &&
               ContainsCaseInsensitive(extensions, "permessage-deflate");
#endif
      if (!ok_ext) {
        return Error{ErrorCode::kProtocolError, 0, "WebSocket client: unexpected extension"};
      }
      shared.deflate_active.store(true);
    }
    shared.selected_subprotocol = proto;
    return Error{};
  }

  std::shared_ptr<WebSocketClientCodec::Shared> shared_;
  WebSocketClientCodec::Options opt_;
  std::string buf_;
  bool handshake_done_ = false;
  bool fragmenting_ = false;
  WsOpcode frag_opcode_ = WsOpcode::kText;
  std::string frag_;
  bool frag_compressed_ = false;
};

class WsClientEncoder final : public Encoder {
 public:
  explicit WsClientEncoder(std::shared_ptr<WebSocketClientCodec::Shared> shared)
      : shared_(std::move(shared)) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "WsClientEncoder null out"};
    }
    if (const auto* req = dynamic_cast<const WsClientHandshakeRequest*>(&msg)) {
      std::string wire = "GET " + req->target + " HTTP/1.1\r\n";
      wire += "Host: " + req->host + "\r\n";
      wire += "Upgrade: websocket\r\n";
      wire += "Connection: Upgrade\r\n";
      wire += "Sec-WebSocket-Key: " + shared_->key + "\r\n";
      wire += "Sec-WebSocket-Version: 13\r\n";
      if (!req->subprotocols.empty()) {
        wire += "Sec-WebSocket-Protocol: ";
        for (std::size_t i = 0; i < req->subprotocols.size(); ++i) {
          if (i > 0) {
            wire += ", ";
          }
          wire += req->subprotocols[i];
        }
        wire += "\r\n";
      }
#ifdef NETIO_HAVE_ZLIB
      if (shared_->enable_permessage_deflate) {
        wire +=
            "Sec-WebSocket-Extensions: permessage-deflate; "
            "client_no_context_takeover; server_no_context_takeover\r\n";
      }
#endif
      wire += "\r\n";
      out->append(wire);
      return Error{};
    }
    const auto* ws = dynamic_cast<const WsMessage*>(&msg);
    if (ws == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "WsClientEncoder: unexpected message type"};
    }
    if (IsControlOpcode(ws->opcode) && ws->payload.size() > 125) {
      return Error{ErrorCode::kEncodeError, 0, "WebSocket: control frame payload > 125"};
    }
    // 客户端帧必须掩码：每帧掩码 = 种子 XOR 递增计数（每连接随机种子）。
    std::uint8_t mask[4];
    for (int i = 0; i < 4; ++i) {
      mask[i] = static_cast<std::uint8_t>(shared_->mask_seed[i] ^
                                          static_cast<std::uint8_t>(frame_counter_ >> (i * 8)));
    }
    ++frame_counter_;
    // T222：协商启用压缩且数据帧足够大时压缩（压缩后不变小则明文发送）。
    bool compressed = false;
    std::string payload = ws->payload;
    if (!IsControlOpcode(ws->opcode) && shared_->deflate_active.load() && payload.size() >= 24) {
      std::string deflated = DeflateRaw(payload);
      if (!deflated.empty() && deflated.size() < payload.size()) {
        payload = std::move(deflated);
        compressed = true;
      }
    }
    out->append(EncodeFrame(ws->opcode, payload, mask, compressed));
    return Error{};
  }

 private:
  std::shared_ptr<WebSocketClientCodec::Shared> shared_;
  std::uint32_t frame_counter_ = 0;
};

}  // namespace

std::string WebSocketAcceptKey(std::string_view client_key) {
  std::string input(client_key);
  input += kAcceptGuid;
  const auto digest = Sha1(input);
  return Base64Encode(digest.data(), digest.size());
}

WebSocketServerCodec::WebSocketServerCodec() : WebSocketServerCodec(Options()) {}

WebSocketServerCodec::WebSocketServerCodec(Options opt)
    : opt_(std::move(opt)), shared_(std::make_shared<Shared>()) {
  shared_->opt = opt_;
}

std::unique_ptr<Decoder> WebSocketServerCodec::NewDecoder() const {
  return std::make_unique<WsServerDecoder>(shared_);
}

std::unique_ptr<Encoder> WebSocketServerCodec::NewEncoder() const {
  return std::make_unique<WsServerEncoder>(shared_);
}

std::string WebSocketServerCodec::CloseNotifyMessage() const {
  // T223：标记关闭握手已发起——解码器对随后到达的对端 Close 静默消费。
  if (shared_ != nullptr) {
    shared_->notify_sent.store(true);
  }
  std::string close_frame;
  close_frame.push_back(static_cast<char>(0x88u));
  close_frame.push_back(static_cast<char>(0x02u));
  close_frame.push_back(static_cast<char>(0x03u));
  close_frame.push_back(static_cast<char>(0xE9u));
  return close_frame;
}

WebSocketClientCodec::WebSocketClientCodec() : WebSocketClientCodec(Options()) {}

WebSocketClientCodec::WebSocketClientCodec(Options opt)
    : shared_(std::make_shared<Shared>()), opt_(std::move(opt)) {
  shared_->key = opt_.client_key.empty() ? RandomKey() : opt_.client_key;
  shared_->subprotocols = opt_.subprotocols;
  shared_->enable_permessage_deflate = opt_.enable_permessage_deflate;
  const auto seed = RandomMaskSeed();
  for (int i = 0; i < 4; ++i) {
    shared_->mask_seed[i] = seed[static_cast<std::size_t>(i)];
  }
}

std::unique_ptr<Decoder> WebSocketClientCodec::NewDecoder() const {
  return std::make_unique<WsClientDecoder>(shared_, opt_);
}

std::unique_ptr<Encoder> WebSocketClientCodec::NewEncoder() const {
  return std::make_unique<WsClientEncoder>(shared_);
}

const std::string& WebSocketClientCodec::client_key() const noexcept {
  return shared_->key;
}

std::string WebSocketClientCodec::selected_subprotocol() const {
  return shared_->selected_subprotocol;
}

std::string WebSocketClientCodec::CloseNotifyMessage() const {
  if (shared_ == nullptr) {
    return std::string();
  }
  return MakeMaskedFrame(shared_->mask_seed, 0, 0x8, ClosePayload(1000));
}

}  // namespace netio

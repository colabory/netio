// T049 WebSocket libFuzzer 目标：服务端与客户端解码器（握手/帧/分片/控制帧/压缩标记）。
#include <cstddef>
#include <cstdint>
#include <string>

#include "netio/protocol/websocket_codec.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace netio;
  const BufferView input(reinterpret_cast<const char*>(data), size);
  {
    WebSocketServerCodec::Options opt;
    opt.max_header_bytes = 1024;
    opt.max_frame_bytes = 4096;
    WebSocketServerCodec codec(opt);
    auto dec = codec.NewDecoder();
    Decoder::Result r = dec->Feed(input);
    if (r.status == Decoder::Status::kFrame) {
      (void)dec->Feed(BufferView{});
    }
  }
  {
    WebSocketClientCodec::Options opt;
    opt.client_key = "dGhlIHNhbXBsZSBub25jZQ==";
    opt.max_header_bytes = 1024;
    opt.max_frame_bytes = 4096;
    WebSocketClientCodec codec(opt);
    auto dec = codec.NewDecoder();
    Decoder::Result r = dec->Feed(input);
    if (r.status == Decoder::Status::kFrame) {
      (void)dec->Feed(BufferView{});
    }
  }
  return 0;
}

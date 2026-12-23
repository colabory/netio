// T049 HTTP/1.1 libFuzzer
// 目标：同一输入分别喂入服务端与客户端解码器（含请求/响应/chunked/畸形流）。
#include <cstddef>
#include <cstdint>
#include <memory>

#include "netio/protocol/http_codec.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace netio;
  const BufferView input(reinterpret_cast<const char*>(data), size);
  {
    HttpServerCodec::Options opt;
    opt.max_header_bytes = 1024;
    opt.max_body_bytes = 4096;
    HttpServerCodec codec(opt);
    auto dec = codec.NewDecoder();
    Decoder::Result r = dec->Feed(input);
    if (r.status == Decoder::Status::kFrame) {
      // 解出的请求经编码器（响应方向）不应崩溃
      auto enc = codec.NewEncoder();
      std::string out;
      (void)enc->Encode(HttpResponseMessage(HttpResponse::Ok("ok")), &out);
    }
  }
  {
    HttpClientCodec::Options opt;
    opt.max_header_bytes = 1024;
    opt.max_body_bytes = 4096;
    HttpClientCodec codec(opt);
    auto dec = codec.NewDecoder();
    Decoder::Result r = dec->Feed(input);
    if (r.status == Decoder::Status::kFrame) {
      (void)dec->Feed(BufferView{});
    }
  }
  return 0;
}

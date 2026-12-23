// 协议编解码吞吐基准（Release）：LengthField / HTTP/1.1（服务端+客户端）/ WebSocket（编解码）
// / RPC（请求/响应编解码 + RpcRouter::Handle）/ 可选 WebSocket permessage-deflate（需 ZLIB）。
// 用法：bench_protocol_codec [--iterations N] [--report out.json]
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "netio/protocol/http_codec.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/websocket_codec.h"
#include "netio/rpc/rpc_router.h"

using namespace netio;

namespace {

struct Args {
  int iterations = 100000;
  std::string report;
};

Args ParseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
      a.iterations = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
      a.report = argv[++i];
    }
  }
  if (a.iterations < 1) {
    a.iterations = 1;
  }
  return a;
}

struct CaseResult {
  std::string name;
  std::size_t bytes = 0;
  double ns_per_op = 0;
  double ops_per_sec = 0;
  double mb_per_sec = 0;
};

std::vector<CaseResult> g_results;
std::uint64_t g_sink = 0;

template <typename Fn>
void Measure(const char* name, std::size_t bytes_per_op, int iterations, Fn&& fn) {
  for (int i = 0; i < 8; ++i) {
    fn();
  }
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < iterations; ++i) {
    fn();
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  CaseResult r;
  r.name = name;
  r.bytes = bytes_per_op;
  r.ns_per_op = elapsed * 1e9 / static_cast<double>(iterations);
  r.ops_per_sec = static_cast<double>(iterations) / elapsed;
  r.mb_per_sec = static_cast<double>(bytes_per_op) * static_cast<double>(iterations) / elapsed /
                 (1024.0 * 1024.0);
  g_results.push_back(r);
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);
  const int n = args.iterations;
  const std::string payload64(64, 'x');
  const std::string body1k(1024, 'b');

  // ---- LengthField（64B 载荷） ----
  {
    LengthFieldCodec codec;
    auto encoder = codec.NewEncoder();
    auto decoder = codec.NewDecoder();
    std::string frame;
    encoder->Encode(ByteMessage(payload64), &frame);
    const std::size_t frame_bytes = frame.size();
    std::string out;
    Measure("length_field_encode_64B", frame_bytes, n, [&] {
      out.clear();
      (void)encoder->Encode(ByteMessage(payload64), &out);
      g_sink += out.size();
    });
    Measure("length_field_decode_64B", frame_bytes, n, [&] {
      const auto r = decoder->Feed(BufferView(frame));
      g_sink += static_cast<std::uint64_t>(r.status);
    });
  }

  // ---- HTTP/1.1 服务端 ----
  {
    HttpServerCodec codec;
    auto decoder = codec.NewDecoder();
    auto encoder = codec.NewEncoder();
    const std::string get_req =
        "GET /index.html HTTP/1.1\r\nHost: example.com\r\nUser-Agent: bench\r\n"
        "Accept: */*\r\n\r\n";
    const std::string post_req =
        "POST /api/v1/items HTTP/1.1\r\nHost: example.com\r\nContent-Type: application/json\r\n"
        "Content-Length: 1024\r\n\r\n" +
        body1k;
    Measure("http_server_decode_get", get_req.size(), n, [&] {
      const auto r = decoder->Feed(BufferView(get_req));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (r.message != nullptr) {
        g_sink += 1;
      }
    });
    Measure("http_server_decode_post_1k", post_req.size(), n, [&] {
      const auto r = decoder->Feed(BufferView(post_req));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (r.message != nullptr) {
        g_sink += 1;
      }
    });
    std::string out;
    std::size_t wire_bytes = 0;
    Measure("http_server_encode_1k", 0, n, [&] {
      out.clear();
      (void)encoder->Encode(HttpResponseMessage(HttpResponse::Ok(body1k)), &out);
      wire_bytes = out.size();
      g_sink += out.size();
    });
    g_results.back().bytes = wire_bytes;
    g_results.back().mb_per_sec =
        static_cast<double>(wire_bytes) / (g_results.back().ns_per_op * 1e-9) / (1024.0 * 1024.0);
  }

  // ---- HTTP/1.1 客户端 ----
  {
    HttpClientCodec codec;
    auto encoder = codec.NewEncoder();
    auto decoder = codec.NewDecoder();
    HttpRequest req;
    req.method = "POST";
    req.target = "/api/v1/items";
    req.headers["host"] = "example.com";
    req.body = body1k;
    std::string wire;
    encoder->Encode(HttpRequestMessage(req), &wire);
    std::string out;
    const std::size_t wire_bytes = wire.size();
    Measure("http_client_encode_post_1k", wire_bytes, n, [&] {
      out.clear();
      (void)encoder->Encode(HttpRequestMessage(req), &out);
      g_sink += out.size();
    });
    const std::string resp_wire = "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n" + body1k;
    Measure("http_client_decode_resp_1k", resp_wire.size(), n, [&] {
      const auto r = decoder->Feed(BufferView(resp_wire));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (r.message != nullptr) {
        g_sink += 1;
      }
    });
  }

  // ---- WebSocket（128B 文本帧，客户端掩码 / 服务端不掩码） ----
  {
    WebSocketServerCodec server_codec;
    WebSocketClientCodec client_codec;
    auto sdec = server_codec.NewDecoder();
    auto senc = server_codec.NewEncoder();
    auto cenc = client_codec.NewEncoder();
    auto cdec = client_codec.NewDecoder();
    // 先完成一次双向握手：两解码器进入数据阶段（WS Reset 会退回握手态，故解码循环不 Reset）。
    {
      std::string hs_wire;
      cenc->Encode(WsClientHandshakeRequest("example.com", "/ws"), &hs_wire);
      const auto up = sdec->Feed(BufferView(hs_wire));
      if (up.status == Decoder::Status::kFrame) {
        auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
        std::string accept_wire;
        senc->Encode(WsAcceptResponse(up_msg->accept), &accept_wire);
        (void)cdec->Feed(BufferView(accept_wire));
      }
    }
    const std::string text128(128, 't');

    std::string client_frame;
    cenc->Encode(WsMessage(WsOpcode::kText, text128), &client_frame);
    {
      const auto vr = sdec->Feed(BufferView(client_frame));
      const auto* vm = dynamic_cast<WsMessage*>(vr.message.get());
      std::printf("  [ws_server_decode check] ok=%d\n",
                  (vr.status == Decoder::Status::kFrame && vm != nullptr && vm->payload == text128)
                      ? 1
                      : 0);
    }
    Measure("ws_server_decode_128B_masked", client_frame.size(), n, [&] {
      const auto r = sdec->Feed(BufferView(client_frame));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (const auto* m = dynamic_cast<const WsMessage*>(r.message.get())) {
        g_sink += m->payload.size();
      }
    });
    std::string out;
    std::size_t server_frame_bytes = 0;
    Measure("ws_server_encode_128B", 0, n, [&] {
      out.clear();
      (void)senc->Encode(WsMessage(WsOpcode::kText, text128), &out);
      server_frame_bytes = out.size();
      g_sink += out.size();
    });
    g_results.back().bytes = server_frame_bytes;
    g_results.back().mb_per_sec = static_cast<double>(server_frame_bytes) /
                                  (g_results.back().ns_per_op * 1e-9) / (1024.0 * 1024.0);
    std::string server_wire;
    senc->Encode(WsMessage(WsOpcode::kText, text128), &server_wire);
    {
      const auto vr = cdec->Feed(BufferView(server_wire));
      const auto* vm = dynamic_cast<WsMessage*>(vr.message.get());
      std::printf("  [ws_client_decode check] ok=%d\n",
                  (vr.status == Decoder::Status::kFrame && vm != nullptr && vm->payload == text128)
                      ? 1
                      : 0);
    }
    Measure("ws_client_decode_128B", server_wire.size(), n, [&] {
      const auto r = cdec->Feed(BufferView(server_wire));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (const auto* m = dynamic_cast<const WsMessage*>(r.message.get())) {
        g_sink += m->payload.size();
      }
    });
    std::string client_out;
    std::size_t masked_bytes = 0;
    Measure("ws_client_encode_128B_masked", 0, n, [&] {
      client_out.clear();
      (void)cenc->Encode(WsMessage(WsOpcode::kText, text128), &client_out);
      masked_bytes = client_out.size();
      g_sink += client_out.size();
    });
    g_results.back().bytes = masked_bytes;
    g_results.back().mb_per_sec =
        static_cast<double>(masked_bytes) / (g_results.back().ns_per_op * 1e-9) / (1024.0 * 1024.0);
  }

  // ---- RPC ----
  {
    RpcRequest rreq;
    rreq.method = "bench.echo";
    rreq.body = payload64;
    const std::string req_wire = EncodeRpcRequest(rreq);
    std::string out;
    Measure("rpc_encode_request_64B", req_wire.size(), n, [&] {
      out = EncodeRpcRequest(rreq);
      g_sink += out.size();
    });
    Measure("rpc_decode_request_64B", req_wire.size(), n, [&] {
      const auto r = DecodeRpcRequest(std::string_view(req_wire));
      g_sink += static_cast<std::uint64_t>(r.ok());
    });
    RpcRouter router;
    (void)router.Register("bench.echo",
                          [](std::string_view b) -> Result<std::string> { return std::string(b); });
    std::string resp;
    Measure("rpc_router_handle_64B", req_wire.size(), n, [&] {
      resp.clear();
      (void)router.Handle(std::string_view(req_wire), &resp);
      g_sink += resp.size();
    });
  }

#ifdef NETIO_HAVE_ZLIB
  // ---- WebSocket permessage-deflate（1KB 可压缩文本；握手后启用） ----
  {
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
    std::string hs;
    cenc->Encode(WsClientHandshakeRequest("example.com", "/ws"), &hs);
    const auto up = sdec->Feed(BufferView(hs));
    if (up.status == Decoder::Status::kFrame) {
      auto* up_msg = dynamic_cast<WsUpgradeMessage*>(up.message.get());
      std::string accept_wire;
      senc->Encode(WsAcceptResponse(up_msg->accept, "", up_msg->extension), &accept_wire);
      (void)cdec->Feed(BufferView(accept_wire));
    }
    // 1KiB 可压缩但非退化的英文文本（避免全相同字节触发 inflate 的 RLE 快路径而失真）
    std::string text1k;
    const std::string phrase = "The quick brown fox jumps over the lazy dog. 0123456789 ";
    while (text1k.size() < 1024) {
      text1k += phrase;
    }
    text1k.resize(1024);
    std::string comp_frame;
    cenc->Encode(WsMessage(WsOpcode::kText, text1k), &comp_frame);
    {
      // 正确性校验：压缩帧经服务端解码器还原为原文（避免对失败路径计时）。
      const auto vr = sdec->Feed(BufferView(comp_frame));
      const auto* vm = dynamic_cast<WsMessage*>(vr.message.get());
      const bool ok =
          vr.status == Decoder::Status::kFrame && vm != nullptr && vm->payload == text1k;
      std::printf("  [deflate check] compressed_frame=%zuB roundtrip_ok=%d\n", comp_frame.size(),
                  ok ? 1 : 0);
    }
    std::string out;
    Measure("ws_deflate_encode_1k", 0, n, [&] {
      out.clear();
      (void)senc->Encode(WsMessage(WsOpcode::kText, text1k), &out);
      g_sink += out.size();
    });
    // 逻辑载荷 1KiB（线缆压缩后约 70B）；bytes/MB/s 按逻辑载荷计
    g_results.back().bytes = text1k.size();
    g_results.back().mb_per_sec = static_cast<double>(text1k.size()) /
                                  (g_results.back().ns_per_op * 1e-9) / (1024.0 * 1024.0);
    Measure("ws_deflate_decode_1k", text1k.size(), n, [&] {
      const auto r = sdec->Feed(BufferView(comp_frame));
      g_sink += static_cast<std::uint64_t>(r.status);
      if (const auto* m = dynamic_cast<const WsMessage*>(r.message.get())) {
        g_sink += m->payload.size();
      }
    });
  }
#endif

  std::printf("bench_protocol_codec: iterations=%d (sink=%llu)\n", n,
              static_cast<unsigned long long>(g_sink));
  for (const auto& r : g_results) {
    std::printf("  %-30s %8.1f ns/op  %11.0f ops/s  %8.1f MB/s  (%zuB)\n", r.name.c_str(),
                r.ns_per_op, r.ops_per_sec, r.mb_per_sec, r.bytes);
  }

  if (!args.report.empty()) {
    std::ofstream out(args.report);
    out << "{\n  \"name\": \"bench_protocol_codec\",\n  \"iterations\": " << n
        << ",\n  \"cases\": [\n";
    for (std::size_t i = 0; i < g_results.size(); ++i) {
      const auto& r = g_results[i];
      out << "    {\"case\": \"" << r.name << "\", \"bytes\": " << r.bytes
          << ", \"ns_per_op\": " << r.ns_per_op << ", \"ops_per_sec\": " << r.ops_per_sec
          << ", \"mb_per_sec\": " << r.mb_per_sec << "}" << (i + 1 < g_results.size() ? "," : "")
          << "\n";
    }
    out << "  ]\n}\n";
  }
  return 0;
}

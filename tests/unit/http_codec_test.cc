// T203 HttpServerCodec 单元测试：解析/编码/keep-alive/管线化/错误边界。
#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "netio/protocol/http_codec.h"

namespace netio {
namespace {

std::vector<HttpRequest> Drain(Decoder& dec, BufferView input) {
  std::vector<HttpRequest> out;
  Decoder::Result r = dec.Feed(input);
  while (r.status == Decoder::Status::kFrame) {
    auto* m = dynamic_cast<HttpRequestMessage*>(r.message.get());
    EXPECT_NE(m, nullptr);
    if (m != nullptr) {
      out.push_back(std::move(m->request));
    }
    r = dec.Feed(BufferView{});
  }
  EXPECT_EQ(r.status, Decoder::Status::kNeedMore) << (r.error.detail ? r.error.detail : "");
  return out;
}

const std::string kGetRequest =
    "GET /hello?x=1 HTTP/1.1\r\n"
    "Host: example.com\r\n"
    "X-Custom: AbC\r\n"
    "\r\n";

TEST(HttpCodecTest, ParseGetRequestAndHeaders) {
  HttpServerCodec codec;
  auto dec = codec.NewDecoder();
  const auto reqs = Drain(*dec, BufferView(kGetRequest));
  ASSERT_EQ(reqs.size(), 1u);
  EXPECT_EQ(reqs[0].method, "GET");
  EXPECT_EQ(reqs[0].target, "/hello?x=1");
  EXPECT_EQ(reqs[0].version, "HTTP/1.1");
  EXPECT_EQ(reqs[0].Header("host"), "example.com");
  EXPECT_EQ(reqs[0].Header("HOST"), "example.com");
  EXPECT_EQ(reqs[0].Header("x-custom"), "AbC");
  EXPECT_TRUE(reqs[0].Header("missing").empty());
  EXPECT_TRUE(reqs[0].keep_alive);
  EXPECT_TRUE(reqs[0].body.empty());
}

TEST(HttpCodecTest, ParsePostWithContentLengthBody) {
  HttpServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw =
      "POST /echo HTTP/1.1\r\n"
      "Content-Length: 11\r\n"
      "Content-Type: text/plain\r\n"
      "\r\n"
      "hello-body!";
  const auto reqs = Drain(*dec, BufferView(raw));
  ASSERT_EQ(reqs.size(), 1u);
  EXPECT_EQ(reqs[0].method, "POST");
  EXPECT_EQ(reqs[0].target, "/echo");
  EXPECT_EQ(reqs[0].body, "hello-body!");
  EXPECT_EQ(reqs[0].Header("CONTENT-TYPE"), "text/plain");
}

TEST(HttpCodecTest, KeepAliveRulesForVersions) {
  HttpServerCodec codec;
  {
    auto dec = codec.NewDecoder();
    const auto reqs = Drain(*dec, BufferView(std::string("GET / HTTP/1.0\r\n\r\n")));
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_FALSE(reqs[0].keep_alive);
  }
  {
    auto dec = codec.NewDecoder();
    const auto reqs =
        Drain(*dec, BufferView(std::string("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n")));
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_TRUE(reqs[0].keep_alive);
  }
  {
    auto dec = codec.NewDecoder();
    const auto reqs =
        Drain(*dec, BufferView(std::string("GET / HTTP/1.1\r\nConnection: close\r\n\r\n")));
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_FALSE(reqs[0].keep_alive);
  }
}

TEST(HttpCodecTest, PipelinedRequestsDrainInOrder) {
  HttpServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw = kGetRequest + "POST /two HTTP/1.1\r\nContent-Length: 2\r\n\r\nok";
  const auto reqs = Drain(*dec, BufferView(raw));
  ASSERT_EQ(reqs.size(), 2u);
  EXPECT_EQ(reqs[0].target, "/hello?x=1");
  EXPECT_EQ(reqs[1].target, "/two");
  EXPECT_EQ(reqs[1].body, "ok");
}

TEST(HttpCodecTest, PartialFeedReturnsNeedMore) {
  HttpServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw = "POST /p HTTP/1.1\r\nContent-Length: 4\r\n\r\nabcd";
  const std::size_t cut1 = 10;
  const std::size_t cut2 = raw.size() - 2;
  auto r = dec->Feed(BufferView(raw.substr(0, cut1)));
  EXPECT_EQ(r.status, Decoder::Status::kNeedMore);
  EXPECT_GT(dec->buffered_bytes(), 0u);
  r = dec->Feed(BufferView(raw.substr(cut1, cut2 - cut1)));
  EXPECT_EQ(r.status, Decoder::Status::kNeedMore);
  r = dec->Feed(BufferView(raw.substr(cut2)));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  auto* m = dynamic_cast<HttpRequestMessage*>(r.message.get());
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(m->request.body, "abcd");
  EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
  EXPECT_EQ(dec->buffered_bytes(), 0u);
}

TEST(HttpCodecTest, MalformedRequestsReturnError) {
  HttpServerCodec codec;
  const char* bad_inputs[] = {
      "GARBAGE\r\n\r\n",
      "GET / HTTP/2.0\r\n\r\n",
      "GET /\r\n\r\n",
      "GET / HTTP/1.1\r\nBadHeaderNoColon\r\n\r\n",
      "POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n",
  };
  for (const char* raw : bad_inputs) {
    auto dec = codec.NewDecoder();
    const auto r = dec->Feed(BufferView(std::string_view(raw)));
    EXPECT_EQ(r.status, Decoder::Status::kError) << raw;
    EXPECT_EQ(r.error.code, ErrorCode::kDecodeError) << raw;
  }
}

TEST(HttpCodecTest, OversizedHeaderAndBodyAreFatal) {
  {
    HttpServerCodec::Options opt;
    opt.max_header_bytes = 64;
    HttpServerCodec codec(opt);
    auto dec = codec.NewDecoder();
    std::string raw = "GET / HTTP/1.1\r\nX-Long: ";
    raw += std::string(200, 'a');
    raw += "\r\n\r\n";
    const auto r = dec->Feed(BufferView(raw));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
  }
  {
    HttpServerCodec::Options opt;
    opt.max_body_bytes = 16;
    HttpServerCodec codec(opt);
    auto dec = codec.NewDecoder();
    const std::string raw = "POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n";
    const auto r = dec->Feed(BufferView(raw));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
  }
}

TEST(HttpCodecTest, ChunkedRequestBodyDecoded) {
  HttpServerCodec codec;
  // 多块 + 扩展后缀 + trailer
  {
    auto dec = codec.NewDecoder();
    const std::string raw =
        "POST /up HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n"
        "6;ext=1\r\n world\r\n"
        "0\r\nX-Trailer: 1\r\n\r\n";
    const auto reqs = Drain(*dec, BufferView(raw));
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].body, "hello world");
    EXPECT_TRUE(reqs[0].keep_alive);
  }
  // 空 chunked 体
  {
    auto dec = codec.NewDecoder();
    const auto reqs =
        Drain(*dec, BufferView(std::string(
                        "POST /empty HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n")));
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_TRUE(reqs[0].body.empty());
  }
  // 分片喂入 + 尾随管线化请求
  {
    auto dec = codec.NewDecoder();
    const std::string raw =
        "POST /c HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n3\r\ncde\r\n0\r\n\r\n"
        "GET /next HTTP/1.1\r\n\r\n";
    const std::size_t cut = raw.find("3\r\n") + 3;
    auto r = dec->Feed(BufferView(raw.substr(0, cut)));
    EXPECT_EQ(r.status, Decoder::Status::kNeedMore);
    r = dec->Feed(BufferView(raw.substr(cut)));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* m = dynamic_cast<HttpRequestMessage*>(r.message.get());
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->request.body, "abcde");
    r = dec->Feed(BufferView{});
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<HttpRequestMessage*>(r.message.get())->request.target, "/next");
    EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
  }
  // 非法 chunk 大小 / 缺少 CRLF 终止
  {
    auto dec = codec.NewDecoder();
    const auto r = dec->Feed(
        BufferView(std::string("POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n")));
    EXPECT_EQ(r.status, Decoder::Status::kError);
  }
  {
    auto dec = codec.NewDecoder();
    const auto r = dec->Feed(
        BufferView(std::string("POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabXX")));
    EXPECT_EQ(r.status, Decoder::Status::kError);
  }
}

TEST(HttpCodecTest, UnknownTransferEncodingIsFatalUnsupported) {
  HttpServerCodec codec;
  auto dec = codec.NewDecoder();
  const std::string raw = "POST / HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n";
  const auto r = dec->Feed(BufferView(raw));
  EXPECT_EQ(r.status, Decoder::Status::kFatal);
  EXPECT_EQ(r.error.code, ErrorCode::kUnsupported);
}

TEST(HttpCodecTest, ErrorResponseMapsStatusCodes) {
  HttpServerCodec codec;
  {
    auto dec = codec.NewDecoder();
    const auto r = dec->Feed(BufferView(std::string("NOT A REQUEST\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kError);
    const std::string resp = dec->ErrorResponse(r.error);
    EXPECT_EQ(resp.rfind("HTTP/1.1 400 Bad Request\r\n", 0), 0u);
    EXPECT_NE(resp.find("Connection: close\r\n"), std::string::npos);
  }
  {
    HttpServerCodec::Options opt;
    opt.max_body_bytes = 4;
    HttpServerCodec small(opt);
    auto dec = small.NewDecoder();
    const auto r =
        dec->Feed(BufferView(std::string("POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
    const std::string resp = dec->ErrorResponse(r.error);
    EXPECT_EQ(resp.rfind("HTTP/1.1 413 Payload Too Large\r\n", 0), 0u);
  }
  {
    auto dec = codec.NewDecoder();
    const auto r =
        dec->Feed(BufferView(std::string("POST / HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kFatal);
    const std::string resp = dec->ErrorResponse(r.error);
    EXPECT_EQ(resp.rfind("HTTP/1.1 501 Not Implemented\r\n", 0), 0u);
  }
}

TEST(HttpCodecTest, EncodeResponseAddsContentLengthAndConnection) {
  HttpServerCodec codec;
  auto enc = codec.NewEncoder();
  HttpResponse resp = HttpResponse::Ok("hello");
  resp.SetHeader("X-Test", "1");
  std::string out;
  ASSERT_TRUE(enc->Encode(HttpResponseMessage(resp), &out).ok());
  EXPECT_EQ(out.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
  EXPECT_NE(out.find("x-test: 1\r\n"), std::string::npos);  // 头键统一小写输出
  EXPECT_NE(out.find("Content-Length: 5\r\n"), std::string::npos);
  EXPECT_NE(out.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_NE(out.find("\r\n\r\nhello"), std::string::npos);
  EXPECT_EQ(out.size() - out.find("\r\n\r\n") - 4, 5u);

  HttpResponse close_resp = HttpResponse::Status(404, "nope");
  close_resp.keep_alive = false;
  std::string out2;
  ASSERT_TRUE(enc->Encode(HttpResponseMessage(close_resp), &out2).ok());
  EXPECT_EQ(out2.rfind("HTTP/1.1 404 Not Found\r\n", 0), 0u);
  EXPECT_NE(out2.find("Connection: close\r\n"), std::string::npos);
  EXPECT_NE(out2.find("Content-Length: 4\r\n"), std::string::npos);
}

TEST(HttpCodecTest, EncodeRejectsWrongMessageTypeWithoutTouchingOut) {
  HttpServerCodec codec;
  auto enc = codec.NewEncoder();
  std::string out = "keep";
  const Error e = enc->Encode(ByteMessage("x"), &out);
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
  EXPECT_EQ(out, "keep");
}

TEST(HttpCodecTest, QueryAndPathHelpers) {
  EXPECT_EQ(UrlDecode("a%20b%2Fc"), "a b/c");
  EXPECT_EQ(UrlDecode("100%ZZ"), "100%ZZ");  // 无效转义原样保留
  const auto q = ParseQueryString("a=1&b=hello+world&c=%E4%BD%A0&flag");
  EXPECT_EQ(q.at("a"), "1");
  EXPECT_EQ(q.at("b"), "hello world");
  EXPECT_EQ(q.at("c"), "\xE4\xBD\xA0");
  EXPECT_EQ(q.at("flag"), "");

  HttpRequest req;
  req.target = "/users/42?x=1";
  EXPECT_EQ(req.path(), "/users/42");
  EXPECT_EQ(req.query(), "x=1");
  req.target = "/only-path";
  EXPECT_EQ(req.path(), "/only-path");
  EXPECT_TRUE(req.query().empty());
}

TEST(HttpCodecTest, EncodeChunkedStreamMessages) {
  HttpServerCodec codec;
  auto enc = codec.NewEncoder();

  HttpResponse head = HttpResponse::Ok();
  head.SetHeader("Content-Type", "text/event-stream");
  head.SetHeader("Content-Length", "999");  // 流式响应须忽略
  std::string out;
  ASSERT_TRUE(enc->Encode(HttpStreamStart(head), &out).ok());
  EXPECT_EQ(out.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
  EXPECT_NE(out.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
  EXPECT_NE(out.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_NE(out.find("content-type: text/event-stream\r\n"), std::string::npos);
  EXPECT_EQ(out.find("content-length"), std::string::npos);
  EXPECT_EQ(out.size() - out.find("\r\n\r\n") - 4, 0u);

  std::string chunks;
  ASSERT_TRUE(enc->Encode(HttpStreamChunk("data: 1\n\n"), &chunks).ok());
  ASSERT_TRUE(enc->Encode(HttpStreamChunk(""), &chunks).ok());  // 空块忽略
  ASSERT_TRUE(enc->Encode(HttpStreamChunk(std::string(16, 'x')), &chunks).ok());
  ASSERT_TRUE(enc->Encode(HttpStreamEnd(), &chunks).ok());
  EXPECT_EQ(chunks,
            "9\r\ndata: 1\n\n\r\n"
            "10\r\nxxxxxxxxxxxxxxxx\r\n"
            "0\r\n\r\n");

  HttpResponse close_head = HttpResponse::Ok();
  close_head.keep_alive = false;
  std::string out2;
  ASSERT_TRUE(enc->Encode(HttpStreamStart(close_head), &out2).ok());
  EXPECT_NE(out2.find("Connection: close\r\n"), std::string::npos);
}

TEST(HttpCodecTest, ClientEncoderAddsHostContentLengthConnection) {
  HttpClientCodec::Options opt;
  opt.default_host = "api.test";
  HttpClientCodec codec(opt);
  auto enc = codec.NewEncoder();

  HttpRequest req;
  req.method = "GET";
  req.target = "/hello?x=1";
  std::string out;
  ASSERT_TRUE(enc->Encode(HttpRequestMessage(req), &out).ok());
  EXPECT_EQ(out.rfind("GET /hello?x=1 HTTP/1.1\r\n", 0), 0u);
  EXPECT_NE(out.find("Host: api.test\r\n"), std::string::npos);
  EXPECT_NE(out.find("Content-Length: 0\r\n"), std::string::npos);
  EXPECT_NE(out.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_NE(out.find("\r\n\r\n"), std::string::npos);

  HttpRequest post;
  post.method = "POST";
  post.target = "/echo";
  post.body = "hello";
  post.headers["Host"] = "explicit.host";
  post.keep_alive = false;
  std::string out2;
  ASSERT_TRUE(enc->Encode(HttpRequestMessage(post), &out2).ok());
  EXPECT_NE(out2.find("Host: explicit.host\r\n"), std::string::npos);
  EXPECT_EQ(out2.find("api.test"), std::string::npos);
  EXPECT_NE(out2.find("Content-Length: 5\r\n"), std::string::npos);
  EXPECT_NE(out2.find("Connection: close\r\n"), std::string::npos);
  EXPECT_EQ(out2.substr(out2.find("\r\n\r\n") + 4), "hello");

  // 编码错误类型
  std::string keep = "keep";
  EXPECT_EQ(enc->Encode(ByteMessage("x"), &keep).code, ErrorCode::kEncodeError);
  EXPECT_EQ(keep, "keep");
}

TEST(HttpCodecTest, ClientDecodesResponsesWithClChunkedAndPipelining) {
  HttpClientCodec codec;
  auto dec = codec.NewDecoder();

  // Content-Length 响应
  {
    std::string out;
    const std::string raw = "HTTP/1.1 200 OK\r\nX-Test: 1\r\nContent-Length: 5\r\n\r\nworld";
    auto r = dec->Feed(BufferView(raw));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* m = dynamic_cast<HttpResponseMessage*>(r.message.get());
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->response.status, 200);
    EXPECT_EQ(m->response.reason, "OK");
    EXPECT_EQ(m->response.body, "world");
    EXPECT_EQ(m->response.headers.at("x-test"), "1");
    EXPECT_TRUE(m->response.keep_alive);
  }

  // chunked 响应 + 100 Continue 中间响应 + 204 无体 + 管线化两条响应
  {
    auto dec2 = codec.NewDecoder();
    const std::string raw =
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n"
        "HTTP/1.1 204 No Content\r\n\r\n";
    auto r = dec2->Feed(BufferView(raw));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* m = dynamic_cast<HttpResponseMessage*>(r.message.get());
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->response.status, 200);
    EXPECT_EQ(m->response.body, "hello world");
    r = dec2->Feed(BufferView{});
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    m = dynamic_cast<HttpResponseMessage*>(r.message.get());
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->response.status, 204);
    EXPECT_TRUE(m->response.body.empty());
    EXPECT_EQ(dec2->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
    EXPECT_EQ(dec2->buffered_bytes(), 0u);
  }

  // 半包
  {
    auto dec3 = codec.NewDecoder();
    EXPECT_EQ(dec3->Feed(BufferView(std::string("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nab")))
                  .status,
              Decoder::Status::kNeedMore);
    const auto r = dec3->Feed(BufferView(std::string("c")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<HttpResponseMessage*>(r.message.get())->response.body, "abc");
  }

  // 非法状态行 / 不支持的传输编码 / 超限
  {
    auto d = codec.NewDecoder();
    EXPECT_EQ(d->Feed(BufferView(std::string("GARBAGE\r\n\r\n"))).status, Decoder::Status::kError);
  }
  {
    auto d = codec.NewDecoder();
    const auto r =
        d->Feed(BufferView(std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n")));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kUnsupported);
  }
  {
    HttpClientCodec::Options small;
    small.max_body_bytes = 4;
    HttpClientCodec small_codec(small);
    auto d = small_codec.NewDecoder();
    const auto r =
        d->Feed(BufferView(std::string("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n")));
    EXPECT_EQ(r.status, Decoder::Status::kFatal);
    EXPECT_EQ(r.error.code, ErrorCode::kFrameTooLarge);
  }
}

TEST(HttpCodecTest, HeadResponseHasHeadersButNoBodyOnBothSides) {
  // 服务端：解码 HEAD 后编码响应省略 body 但保留 Content-Length；随后 GET 正常带 body
  {
    HttpServerCodec codec;
    auto dec = codec.NewDecoder();
    auto enc = codec.NewEncoder();
    auto r = dec->Feed(BufferView(std::string("HEAD /x HTTP/1.1\r\nHost: h\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    EXPECT_EQ(dynamic_cast<HttpRequestMessage*>(r.message.get())->request.method, "HEAD");
    std::string out;
    ASSERT_TRUE(enc->Encode(HttpResponseMessage(HttpResponse::Ok("world")), &out).ok());
    EXPECT_NE(out.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_EQ(out.size() - out.find("\r\n\r\n") - 4, 0u) << "HEAD response must not carry body";

    // 后续 GET 响应仍带 body（方法 FIFO 正确配对）
    r = dec->Feed(BufferView(std::string("GET /x HTTP/1.1\r\nHost: h\r\n\r\n")));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    std::string out2;
    ASSERT_TRUE(enc->Encode(HttpResponseMessage(HttpResponse::Ok("world")), &out2).ok());
    EXPECT_NE(out2.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_EQ(out2.substr(out2.find("\r\n\r\n") + 4), "world");
  }
  // 客户端：HEAD 请求的响应带 Content-Length 但没有 body 字节 → 按无体处理且流不错位
  {
    HttpClientCodec codec;
    auto enc = codec.NewEncoder();
    auto dec = codec.NewDecoder();
    HttpRequest head_req;
    head_req.method = "HEAD";
    head_req.target = "/x";
    std::string wire;
    ASSERT_TRUE(enc->Encode(HttpRequestMessage(head_req), &wire).ok());
    HttpRequest get_req;
    get_req.method = "GET";
    get_req.target = "/y";
    ASSERT_TRUE(enc->Encode(HttpRequestMessage(get_req), &wire).ok());

    const std::string raw =
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n"  // HEAD 响应：仅头
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    auto r = dec->Feed(BufferView(raw));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* head_resp = dynamic_cast<HttpResponseMessage*>(r.message.get());
    ASSERT_NE(head_resp, nullptr);
    EXPECT_EQ(head_resp->response.status, 200);
    EXPECT_EQ(head_resp->response.headers.at("content-length"), "5");
    EXPECT_TRUE(head_resp->response.body.empty());
    r = dec->Feed(BufferView{});
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* get_resp = dynamic_cast<HttpResponseMessage*>(r.message.get());
    ASSERT_NE(get_resp, nullptr);
    EXPECT_EQ(get_resp->response.body, "ok");
    EXPECT_EQ(dec->Feed(BufferView{}).status, Decoder::Status::kNeedMore);
  }
}

}  // namespace
}  // namespace netio

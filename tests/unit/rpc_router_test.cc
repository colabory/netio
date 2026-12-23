// T205 RPC 编解码与 RpcRouter 单元测试。
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "netio/obs/metrics.h"
#include "netio/rpc/rpc_router.h"

namespace netio {
namespace {

TEST(RpcRouterTest, EncodeDecodeRequestRoundTrip) {
  RpcRequest req;
  req.method = "add";
  req.body = "1,2";
  const std::string wire = EncodeRpcRequest(req);
  EXPECT_EQ(wire.size(), 4 + 3 + 4 + 3);
  // [u32 3 BE][add][u32 3 BE][1,2]
  EXPECT_EQ(wire.substr(0, 4), std::string("\x00\x00\x00\x03", 4));
  EXPECT_EQ(wire.substr(4, 3), "add");
  EXPECT_EQ(wire.substr(7, 4), std::string("\x00\x00\x00\x03", 4));
  EXPECT_EQ(wire.substr(11), "1,2");

  const auto decoded = DecodeRpcRequest(wire);
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value().method, "add");
  EXPECT_EQ(decoded.value().body, "1,2");

  // 空 body
  RpcRequest empty_body;
  empty_body.method = "ping";
  const auto d2 = DecodeRpcRequest(EncodeRpcRequest(empty_body));
  ASSERT_TRUE(d2.ok());
  EXPECT_EQ(d2.value().method, "ping");
  EXPECT_TRUE(d2.value().body.empty());
}

TEST(RpcRouterTest, DecodeRequestRejectsMalformedInput) {
  EXPECT_EQ(DecodeRpcRequest("").error().code, ErrorCode::kProtocolError);
  EXPECT_EQ(DecodeRpcRequest("\x00\x00").error().code, ErrorCode::kProtocolError);
  // method_len = 99 超出载荷
  EXPECT_EQ(DecodeRpcRequest(std::string("\x00\x00\x00\x63", 4)).error().code,
            ErrorCode::kProtocolError);
  // method_len = 3 但缺 body_len
  EXPECT_EQ(DecodeRpcRequest(std::string("\x00\x00\x00\x03"
                                         "abc",
                                         7))
                .error()
                .code,
            ErrorCode::kProtocolError);
  // body_len 与实际不符
  EXPECT_EQ(DecodeRpcRequest(std::string("\x00\x00\x00\x01"
                                         "a"
                                         "\x00\x00\x00\x05"
                                         "xy",
                                         11))
                .error()
                .code,
            ErrorCode::kProtocolError);
}

TEST(RpcRouterTest, EncodeDecodeResponseRoundTrip) {
  const std::string ok = EncodeRpcResponse(0, "5");
  EXPECT_EQ(ok.size(), 6u);
  EXPECT_EQ(ok[0], '\0');
  EXPECT_EQ(ok.substr(1, 4), std::string("\x00\x00\x00\x01", 4));
  EXPECT_EQ(ok.substr(5), "5");
  const auto d = DecodeRpcResponse(ok);
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "5");

  const auto err = DecodeRpcResponse(EncodeRpcResponse(1, "method not found"));
  ASSERT_TRUE(err.ok());
  EXPECT_EQ(err.value().status, 1u);
  EXPECT_EQ(err.value().body, "method not found");

  EXPECT_EQ(DecodeRpcResponse("ab").error().code, ErrorCode::kProtocolError);
  EXPECT_EQ(DecodeRpcResponse(std::string("\x00\x00\x00\x00\x09"
                                          "x",
                                          6))
                .error()
                .code,
            ErrorCode::kProtocolError);
}

TEST(RpcRouterTest, RegisterHandleUnknownAndErrors) {
  RpcRouter router;
  const auto ok_handler = [](std::string_view) -> Result<std::string> { return std::string("x"); };
  EXPECT_EQ(router.Register("", ok_handler).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(router.Register("m", nullptr).error().code, ErrorCode::kInvalidArgument);

  ASSERT_TRUE(router
                  .Register("add",
                            [](std::string_view body) -> Result<std::string> {
                              const std::size_t comma = body.find(',');
                              const int a = std::stoi(std::string(body.substr(0, comma)));
                              const int b = std::stoi(std::string(body.substr(comma + 1)));
                              return std::to_string(a + b);
                            })
                  .ok());
  EXPECT_EQ(router.Register("add", ok_handler).error().code, ErrorCode::kInvalidState);
  EXPECT_TRUE(router.Has("add"));
  EXPECT_EQ(router.size(), 1u);

  // 成功：响应 = 8 字节 id 前缀 + [status=0][len=1]["5"]
  const std::string id = "ABCDEFGH";
  const std::string req = id + EncodeRpcRequest(RpcRequest{"add", "2,3"});
  std::string resp;
  ASSERT_TRUE(router.Handle(req, &resp).ok());
  ASSERT_GE(resp.size(), 8u + 5u);
  EXPECT_EQ(resp.substr(0, 8), id);
  EXPECT_EQ(resp[8], '\0');
  const auto d = DecodeRpcResponse(std::string_view(resp).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "5");

  // 未知方法 → status=1 + [error_code=kInvalidArgument]["method not found"]
  const std::string unknown = id + EncodeRpcRequest(RpcRequest{"nope", ""});
  std::string resp2;
  ASSERT_TRUE(router.Handle(unknown, &resp2).ok());
  EXPECT_EQ(resp2.substr(0, 8), id);
  const auto d2 = DecodeRpcResponse(std::string_view(resp2).substr(8));
  ASSERT_TRUE(d2.ok());
  EXPECT_EQ(d2.value().status, 1u);
  const auto c2 = DecodeRpcErrorCode(d2.value().body);
  ASSERT_TRUE(c2.ok());
  EXPECT_EQ(c2.value(), ErrorCode::kInvalidArgument);
  EXPECT_NE(d2.value().body.find("method not found"), std::string::npos);

  // 处理器返回错误 → status=1 + [error_code=kInvalidArgument]["boom"]
  ASSERT_TRUE(router
                  .Register("fail",
                            [](std::string_view) -> Result<std::string> {
                              return Error{ErrorCode::kInvalidArgument, 0, "boom"};
                            })
                  .ok());
  std::string resp3;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"fail", ""}), &resp3).ok());
  const auto d3 = DecodeRpcResponse(std::string_view(resp3).substr(8));
  ASSERT_TRUE(d3.ok());
  EXPECT_EQ(d3.value().status, 1u);
  const auto c3 = DecodeRpcErrorCode(d3.value().body);
  ASSERT_TRUE(c3.ok());
  EXPECT_EQ(c3.value(), ErrorCode::kInvalidArgument);
  EXPECT_NE(d3.value().body.find("boom"), std::string::npos);

  // 过短载荷 → kProtocolError
  std::string out;
  EXPECT_EQ(router.Handle("short", &out).code, ErrorCode::kProtocolError);
  // 格式非法请求 → kProtocolError
  EXPECT_EQ(router.Handle(std::string("12345678") + "xx", &out).code, ErrorCode::kProtocolError);

  EXPECT_TRUE(router.Unregister("fail"));
  EXPECT_FALSE(router.Unregister("fail"));
  EXPECT_FALSE(router.Has("fail"));
}

TEST(RpcRouterTest, ErrorBodyCodec) {
  const std::string body = EncodeRpcErrorBody(ErrorCode::kTimeout, "timed out");
  ASSERT_GE(body.size(), 4u);
  const auto code = DecodeRpcErrorCode(body);
  ASSERT_TRUE(code.ok());
  EXPECT_EQ(code.value(), ErrorCode::kTimeout);
  EXPECT_EQ(body.substr(4), "timed out");
  EXPECT_EQ(DecodeRpcErrorCode("ab").error().code, ErrorCode::kProtocolError);
}

TEST(RpcRouterTest, LimitsRespondErrorWithoutExecuting) {
  RpcRouterOptions opt;
  opt.max_method_bytes = 8;
  opt.max_body_bytes = 4;
  RpcRouter router(opt);
  std::atomic<int> executed{0};
  ASSERT_TRUE(router
                  .Register("echo",
                            [&](std::string_view body) -> Result<std::string> {
                              executed.fetch_add(1);
                              return std::string(body);
                            })
                  .ok());
  const std::string id = "12345678";

  // 方法名超限
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"123456789", ""}), &out).ok());
  auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kInvalidArgument);

  // 请求体超限
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"echo", "12345"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kFrameTooLarge);

  EXPECT_EQ(executed.load(), 0);
  // 边界内正常执行
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"echo", "1234"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "1234");
  EXPECT_EQ(executed.load(), 1);
}

TEST(RpcRouterTest, MaxInflightRespondsOverload) {
  RpcRouterOptions opt;
  opt.max_inflight = 1;
  RpcRouter router(opt);
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  ASSERT_TRUE(router
                  .Register("slow",
                            [&](std::string_view body) -> Result<std::string> {
                              std::unique_lock<std::mutex> lock(mu);
                              entered = true;
                              cv.notify_all();
                              cv.wait(lock, [&] { return release; });
                              return std::string(body);
                            })
                  .ok());
  const std::string id = "abcdefgh";
  std::string slow_out;
  Error slow_err{};
  std::thread worker(
      [&] { slow_err = router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "a"}), &slow_out); });
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; }));
  }
  // 并发槽已占用 → 立即返回 kResourceExhausted
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "b"}), &out).ok());
  auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kResourceExhausted);

  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
    cv.notify_all();
  }
  worker.join();
  ASSERT_TRUE(slow_err.ok());
  const auto dslow = DecodeRpcResponse(std::string_view(slow_out).substr(8));
  ASSERT_TRUE(dslow.ok());
  EXPECT_EQ(dslow.value().status, 0u);
  EXPECT_EQ(dslow.value().body, "a");

  // 释放后可再次执行
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "c"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "c");
}

TEST(RpcRouterTest, MetricsRecordedPerMethodAndStatus) {
  MetricsRegistry registry;
  RpcRouter router(RpcRouterOptions{}, &registry);
  ASSERT_TRUE(
      router
          .Register("echo",
                    [](std::string_view body) -> Result<std::string> { return std::string(body); })
          .ok());
  ASSERT_TRUE(router
                  .Register("fail",
                            [](std::string_view) -> Result<std::string> {
                              return Error{ErrorCode::kInvalidArgument, 0, "boom"};
                            })
                  .ok());
  const std::string id = "12345678";
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"echo", "hi"}), &out).ok());
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"fail", ""}), &out).ok());
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"nope", ""}), &out).ok());

  const std::string text = registry.ExportPrometheus();
  EXPECT_NE(text.find("netio_rpc_calls_total{method=\"echo\",status=\"ok\"} 1"), std::string::npos);
  EXPECT_NE(text.find("netio_rpc_calls_total{method=\"fail\",status=\"error\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_rpc_calls_total{method=\"<unknown>\",status=\"error\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_rpc_latency_seconds_count 3"), std::string::npos);
}

TEST(RpcRouterTest, InterceptorChainShortCircuitAndTransform) {
  RpcRouter router;
  ASSERT_TRUE(
      router
          .Register("echo",
                    [](std::string_view b) -> Result<std::string> { return std::string(b); })
          .ok());
  std::atomic<int> outer_calls{0};
  ASSERT_TRUE(router
                  .AddInterceptor([&](std::string_view, std::string_view body,
                                      const RpcRouter::Next& next) -> Result<std::string> {
                    outer_calls.fetch_add(1);
                    if (body == "deny") {
                      return Error{ErrorCode::kUnsupported, 0, "denied"};
                    }
                    Result<std::string> r = next();
                    if (r.ok()) {
                      return r.value() + "|outer";
                    }
                    return r;
                  })
                  .ok());
  ASSERT_TRUE(router
                  .AddInterceptor([](std::string_view method, std::string_view,
                                     const RpcRouter::Next& next) -> Result<std::string> {
                    if (method != "echo") {
                      return Error{ErrorCode::kInvalidArgument, 0, "bad method"};
                    }
                    return next();
                  })
                  .ok());
  EXPECT_EQ(router.AddInterceptor(nullptr).error().code, ErrorCode::kInvalidArgument);

  const std::string id = "12345678";
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"echo", "x"}), &out).ok());
  auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "x|outer");

  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"echo", "deny"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kUnsupported);
  EXPECT_EQ(outer_calls.load(), 2);
}

TEST(RpcRouterTest, PerMethodInflightLimit) {
  RpcRouterOptions opt;
  opt.max_inflight_per_method = 1;
  RpcRouter router(opt);
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  ASSERT_TRUE(router
                  .Register("slow",
                            [&](std::string_view body) -> Result<std::string> {
                              std::unique_lock<std::mutex> lock(mu);
                              entered = true;
                              cv.notify_all();
                              cv.wait(lock, [&] { return release; });
                              return std::string(body);
                            })
                  .ok());
  ASSERT_TRUE(
      router
          .Register("fast",
                    [](std::string_view body) -> Result<std::string> { return std::string(body); })
          .ok());
  const std::string id = "abcdefgh";
  std::string slow_out;
  Error slow_err{};
  std::thread worker(
      [&] { slow_err = router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "a"}), &slow_out); });
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; }));
  }
  std::string out;
  // 同方法并发槽已满 → 过载
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "b"}), &out).ok());
  auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kResourceExhausted);
  // 其它方法不受影响
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"fast", "c"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "c");
  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
    cv.notify_all();
  }
  worker.join();
  ASSERT_TRUE(slow_err.ok());
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"slow", "d"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "d");
}

TEST(RpcRouterTest, TypedHandlerAdapter) {
  struct AddReq {
    int a = 0;
    int b = 0;
  };
  struct AddResp {
    int sum = 0;
  };
  const auto decode = [](std::string_view b) -> Result<AddReq> {
    const std::size_t comma = b.find(',');
    if (comma == std::string_view::npos) {
      return Error{ErrorCode::kInvalidArgument, 0, "expected a,b"};
    }
    return AddReq{std::stoi(std::string(b.substr(0, comma))),
                  std::stoi(std::string(b.substr(comma + 1)))};
  };
  const auto handler = [](const AddReq& r) -> Result<AddResp> { return AddResp{r.a + r.b}; };
  const auto encode = [](const AddResp& r) { return std::to_string(r.sum); };

  RpcRouter router;
  ASSERT_TRUE(
      router.Register("add", MakeRpcHandler<AddReq, AddResp>(decode, handler, encode)).ok());
  const std::string id = "12345678";
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"add", "2,3"}), &out).ok());
  auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 0u);
  EXPECT_EQ(d.value().body, "5");

  // 解码失败 → 错误响应（处理器不执行）
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"add", "bad"}), &out).ok());
  d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kInvalidArgument);
}

TEST(RpcRouterTest, RegisterAsyncValidationAndSyncHandleUnsupported) {
  RpcRouter router;
  EXPECT_EQ(router.RegisterAsync("m", nullptr).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(
      router.RegisterAsync("", [](std::string_view, std::function<void(Result<std::string>)>) {})
          .error()
          .code,
      ErrorCode::kInvalidArgument);
  const RpcRouter::AsyncHandler async_echo = [](std::string_view b,
                                                std::function<void(Result<std::string>)> reply) {
    reply(std::string(b));
  };
  ASSERT_TRUE(router.RegisterAsync("m", async_echo).ok());
  EXPECT_EQ(router.RegisterAsync("m", async_echo).error().code, ErrorCode::kInvalidState);
  EXPECT_TRUE(router.Has("m"));

  // 同步 Handle 无法完成异步注册的方法 → 错误响应 kUnsupported
  const std::string id = "12345678";
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"m", "x"}), &out).ok());
  const auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, 1u);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kUnsupported);
}

TEST(RpcRouterTest, RegisterStreamValidationAndSyncHandleUnsupported) {
  RpcRouter router;
  EXPECT_EQ(router.RegisterStream("m", nullptr).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(router.RegisterStream("", [](std::string_view, RpcStreamWriter) {}).error().code,
            ErrorCode::kInvalidArgument);
  const RpcRouter::StreamHandler stream_handler = [](std::string_view, RpcStreamWriter writer) {
    writer.Finish();
  };
  ASSERT_TRUE(router.RegisterStream("stream", stream_handler).ok());
  EXPECT_EQ(router.RegisterStream("stream", stream_handler).error().code, ErrorCode::kInvalidState);
  EXPECT_TRUE(router.Has("stream"));

  // 同步 Handle 无法完成流式方法 → 错误响应 kUnsupported
  const std::string id = "12345678";
  std::string out;
  ASSERT_TRUE(router.Handle(id + EncodeRpcRequest(RpcRequest{"stream", "x"}), &out).ok());
  const auto d = DecodeRpcResponse(std::string_view(out).substr(8));
  ASSERT_TRUE(d.ok());
  EXPECT_EQ(d.value().status, kRpcStatusError);
  EXPECT_EQ(DecodeRpcErrorCode(d.value().body).value(), ErrorCode::kUnsupported);

  // 流分块状态码（2）编解码往返
  const std::string chunk = EncodeRpcResponse(kRpcStatusStreamChunk, "part");
  const auto dc = DecodeRpcResponse(chunk);
  ASSERT_TRUE(dc.ok());
  EXPECT_EQ(dc.value().status, 2u);
  EXPECT_EQ(dc.value().body, "part");
}

}  // namespace
}  // namespace netio

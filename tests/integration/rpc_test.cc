// T205 RPC 端到端集成测试：NetServer(LengthField + router.AsAppHandler) + NetClient + RpcClient。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "netio/obs/metrics.h"
#include "netio/rpc/rpc_router.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

Result<std::string> CallSync(RpcClient& rpc, const std::string& method, const std::string& body,
                             int timeout_ms = 3000) {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  Error err{};
  std::string value;
  const Error e = rpc.Call(
      method, body,
      [&](Result<std::string> r) {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
        if (r.ok()) {
          value = r.value();
        } else {
          err = r.error();
        }
        cv.notify_one();  // 持锁通知：等待线程返回前回调已不再触碰 cv
      },
      milliseconds(timeout_ms));
  if (!e.ok()) {
    return e;
  }
  std::unique_lock<std::mutex> lock(mu);
  cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; });
  if (!done) {
    return Error{ErrorCode::kTimeout, 0, "CallSync wait timeout"};
  }
  if (err.code != ErrorCode::kOk) {
    return err;
  }
  return value;
}

TEST(RpcIntegrationTest, CallsErrorsDisconnectAndShutdown) {
  MetricsRegistry registry;
  RpcRouter router(RpcRouterOptions{}, &registry);
  ASSERT_TRUE(router
                  .Register("add",
                            [](std::string_view body) -> Result<std::string> {
                              const std::size_t comma = body.find(',');
                              const int a = std::stoi(std::string(body.substr(0, comma)));
                              const int b = std::stoi(std::string(body.substr(comma + 1)));
                              return std::to_string(a + b);
                            })
                  .ok());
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

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.max_reconnect_attempts = 0;
  NetClient client(opt);
  std::atomic<int> connected{0};
  std::atomic<int> disconnected{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnDisconnected([&](CloseReason) { disconnected.fetch_add(1); });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);

  RpcClient rpc(client);
  const auto add = CallSync(rpc, "add", "2,3");
  ASSERT_TRUE(add.ok());
  EXPECT_EQ(add.value(), "5");

  const auto echo = CallSync(rpc, "echo", "hi");
  ASSERT_TRUE(echo.ok());
  EXPECT_EQ(echo.value(), "hi");

  const auto empty = CallSync(rpc, "echo", "");
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty.value(), "");

  // 远端处理器失败 → 精确还原服务端 ErrorCode
  const auto fail = CallSync(rpc, "fail", "");
  ASSERT_FALSE(fail.ok());
  EXPECT_EQ(fail.error().code, ErrorCode::kInvalidArgument);

  // 未知方法 → kInvalidArgument（服务端 "method not found"）
  const auto unknown = CallSync(rpc, "no_such_method", "x");
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, ErrorCode::kInvalidArgument);

  // 协议级指标已记录（按方法 + 状态）
  const std::string metrics_text = registry.ExportPrometheus();
  EXPECT_NE(metrics_text.find("netio_rpc_calls_total{method=\"add\",status=\"ok\"} 1"),
            std::string::npos);
  EXPECT_NE(metrics_text.find("netio_rpc_calls_total{method=\"fail\",status=\"error\"} 1"),
            std::string::npos);
  EXPECT_NE(metrics_text.find("netio_rpc_calls_total{method=\"<unknown>\",status=\"error\"} 1"),
            std::string::npos);
  EXPECT_NE(metrics_text.find("netio_rpc_latency_seconds_count 5"), std::string::npos);

  // 服务端优雅关闭 → 客户端断开
  ASSERT_TRUE(server->GracefulShutdown().ok());
  for (int i = 0; i < 3000 && disconnected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  // max_reconnect_attempts=0：断开回调一次，随后以 kError 报告重连终止（各一次）
  EXPECT_GE(disconnected.load(), 1);
  EXPECT_FALSE(client.connected());

  // 断开后调用 → 同步返回 kConnectionClosed（不回调）
  const auto after_close = CallSync(rpc, "echo", "x");
  ASSERT_FALSE(after_close.ok());
  EXPECT_EQ(after_close.error().code, ErrorCode::kConnectionClosed);

  client.Disconnect();
}

TEST(RpcIntegrationTest, ExecutorAsyncInterceptorsAndLateResponseDropped) {
  ThreadPool pool(2, 64);
  RpcRouterOptions opt;
  opt.executor = &pool;
  RpcRouter router(opt);
  std::atomic<int> ic_calls{0};

  ASSERT_TRUE(
      router
          .Register("work",
                    [](std::string_view b) -> Result<std::string> { return std::string(b); })
          .ok());
  ASSERT_TRUE(router
                  .Register("slow",
                            [](std::string_view b) -> Result<std::string> {
                              std::this_thread::sleep_for(milliseconds(80));
                              return std::string(b);
                            })
                  .ok());
  ASSERT_TRUE(
      router
          .RegisterAsync(
              "async",
              [&pool](std::string_view body, std::function<void(Result<std::string>)> reply) {
                const auto submitted =
                    pool.Submit([owned = std::string(body), reply = std::move(reply)]() mutable {
                      reply(std::string("a:") + owned);
                    });
                if (!submitted.ok()) {
                  reply(Result<std::string>(submitted.error()));
                }
              })
          .ok());
  ASSERT_TRUE(router
                  .AddInterceptor([&](std::string_view, std::string_view body,
                                      const RpcRouter::Next& next) -> Result<std::string> {
                    ic_calls.fetch_add(1);
                    if (body == "forbidden") {
                      return Error{ErrorCode::kUnsupported, 0, "denied"};
                    }
                    return next();
                  })
                  .ok());

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options client_opt;
  client_opt.addr = server->listen_addr();
  client_opt.max_reconnect_attempts = 0;
  NetClient client(client_opt);
  std::atomic<int> connected{0};
  std::atomic<int> push_messages{0};
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetOnMessage([&](MessagePtr) { push_messages.fetch_add(1); });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);
  RpcClient rpc(client);

  // 执行器：同步 handler 在 worker 线程执行并异步回复
  const auto work = CallSync(rpc, "work", "x");
  ASSERT_TRUE(work.ok());
  EXPECT_EQ(work.value(), "x");

  // 异步注册（不经拦截器）
  const auto async = CallSync(rpc, "async", "y");
  ASSERT_TRUE(async.ok());
  EXPECT_EQ(async.value(), "a:y");

  // 拦截器短路
  const auto denied = CallSync(rpc, "work", "forbidden");
  ASSERT_FALSE(denied.ok());
  EXPECT_EQ(denied.error().code, ErrorCode::kUnsupported);

  // 超时闭环：晚到响应不落入 on_message（T214）
  const auto late = CallSync(rpc, "slow", "late", 20);
  ASSERT_FALSE(late.ok());
  EXPECT_EQ(late.error().code, ErrorCode::kTimeout);
  std::this_thread::sleep_for(milliseconds(200));
  EXPECT_EQ(push_messages.load(), 0) << "late response leaked into on_message";
  // 连接仍可用
  const auto after = CallSync(rpc, "work", "after");
  ASSERT_TRUE(after.ok());
  EXPECT_EQ(after.value(), "after");

  // 拦截器调用次数：work(x), work(forbidden), slow(late, worker 内), work(after)；async 不经过
  EXPECT_EQ(ic_calls.load(), 4);

  // 关闭顺序：先排空执行器，再优雅关闭服务端
  pool.Shutdown();
  ASSERT_TRUE(server->GracefulShutdown().ok());
  client.Disconnect();
}

TEST(RpcIntegrationTest, ClientPoolRoundRobinCallsAndStop) {
  RpcRouter router;
  ASSERT_TRUE(
      router
          .Register("echo",
                    [](std::string_view body) -> Result<std::string> { return std::string(body); })
          .ok());
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(2)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .On(router.AsAppHandler())
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  RpcClientPool::Options popt;
  popt.addr = server->listen_addr();
  popt.connections = 2;
  popt.connect_wait = milliseconds(3000);
  RpcClientPool pool(popt);
  ASSERT_TRUE(pool.Start().ok());
  EXPECT_EQ(pool.size(), 2u);
  EXPECT_EQ(pool.connected_count(), 2u);
  EXPECT_EQ(pool.Start().error().code, ErrorCode::kInvalidState);

  auto pool_call = [&](const std::string& method, const std::string& body) -> Result<std::string> {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Error err{};
    std::string value;
    const Error e = pool.Call(
        method, body,
        [&](Result<std::string> r) {
          std::lock_guard<std::mutex> lock(mu);
          done = true;
          if (r.ok()) {
            value = r.value();
          } else {
            err = r.error();
          }
          cv.notify_one();
        },
        milliseconds(3000));
    if (!e.ok()) {
      return e;
    }
    std::unique_lock<std::mutex> lock(mu);
    cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; });
    if (!done) {
      return Error{ErrorCode::kTimeout, 0, "pool call wait timeout"};
    }
    if (err.code != ErrorCode::kOk) {
      return err;
    }
    return value;
  };

  for (int i = 0; i < 6; ++i) {
    const std::string body = "v" + std::to_string(i);
    const auto r = pool_call("echo", body);
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value(), body);
  }

  pool.Stop();
  EXPECT_EQ(pool.size(), 0u);
  const auto after = pool_call("echo", "x");
  ASSERT_FALSE(after.ok());
  EXPECT_EQ(after.error().code, ErrorCode::kConnectionClosed);

  // 非法配置
  RpcClientPool bad(RpcClientPool::Options{});
  EXPECT_EQ(bad.Start().error().code, ErrorCode::kInvalidArgument);

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

TEST(RpcIntegrationTest, OfflineClientCallReturnsConnectionClosed) {
  NetClient offline;
  RpcClient rpc(offline);
  const auto r = CallSync(rpc, "echo", "x");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kConnectionClosed);
  // 空回调
  EXPECT_EQ(offline.Request(ByteMessage("x"), nullptr, milliseconds(100)).code,
            ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace netio

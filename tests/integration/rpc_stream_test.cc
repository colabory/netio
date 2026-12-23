// T2xx RPC 流式调用集成测试：RpcRouter::RegisterStream + RpcStreamWriter + RpcClient::CallStream。
// 覆盖分块顺序/终态、远端错误流、handler 放弃 writer 的自动终态、超时、并发流、普通方法兼容。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "netio/rpc/rpc_router.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

struct StreamOutcome {
  std::vector<std::string> chunks;
  Error terminal{};
  bool done = false;
  int done_calls = 0;
};

// 阻塞等待流结束（回调在 NetClient loop 线程执行，持锁通知 cv）。
bool CallStreamSync(RpcClient& rpc, const std::string& method, const std::string& body,
                    int timeout_ms, StreamOutcome* out) {
  std::mutex mu;
  std::condition_variable cv;
  StreamOutcome result;
  const Error e = rpc.CallStream(
      method, body,
      [&](std::string_view chunk) {
        std::lock_guard<std::mutex> lock(mu);
        result.chunks.emplace_back(chunk);
      },
      [&](Error err) {
        std::lock_guard<std::mutex> lock(mu);
        result.terminal = err;
        result.done = true;
        ++result.done_calls;
        cv.notify_all();
      },
      milliseconds(timeout_ms));
  if (!e.ok()) {
    out->terminal = e;
    return false;
  }
  std::unique_lock<std::mutex> lock(mu);
  cv.wait_for(lock, std::chrono::seconds(5), [&] { return result.done; });
  *out = std::move(result);
  return out->done;
}

TEST(RpcStreamTest, ChunksOrderedTerminalAndErrors) {
  RpcRouter router;
  ASSERT_TRUE(router
                  .RegisterStream("count",
                                  [](std::string_view body, RpcStreamWriter writer) {
                                    const int n = std::stoi(std::string(body));
                                    for (int i = 0; i < n; ++i) {
                                      (void)writer.Send("chunk-" + std::to_string(i));
                                    }
                                    EXPECT_TRUE(writer.Finish());
                                    EXPECT_FALSE(writer.Finish());      // 幂等
                                    EXPECT_FALSE(writer.Send("late"));  // 已结束不可再写
                                  })
                  .ok());
  ASSERT_TRUE(router
                  .RegisterStream("fail_mid",
                                  [](std::string_view, RpcStreamWriter writer) {
                                    (void)writer.Send("a");
                                    EXPECT_TRUE(writer.Fail(ErrorCode::kInvalidArgument, "boom"));
                                  })
                  .ok());
  ASSERT_TRUE(router
                  .RegisterStream("abandon",
                                  [](std::string_view, RpcStreamWriter writer) {
                                    // 不调用 Finish/Fail：handler 返回后 writer 析构自动以
                                    // kInvalidState 结束，客户端不会永久悬挂。
                                    (void)writer.Send("x");
                                  })
                  .ok());
  ASSERT_TRUE(
      router
          .Register("echo",
                    [](std::string_view body) -> Result<std::string> { return std::string(body); })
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
  client.SetOnConnected([&] { connected.fetch_add(1); });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);
  RpcClient rpc(client);

  // 1) 分块顺序 + 终态 Ok 恰好一次
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "count", "5", 3000, &out));
    ASSERT_EQ(out.chunks.size(), 5u);
    for (std::size_t i = 0; i < out.chunks.size(); ++i) {
      EXPECT_EQ(out.chunks[i], "chunk-" + std::to_string(i));
    }
    EXPECT_EQ(out.terminal.code, ErrorCode::kOk);
    EXPECT_EQ(out.done_calls, 1);
  }
  // 2) 远端错误流：先收到分块，再以还原的 ErrorCode 结束
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "fail_mid", "", 3000, &out));
    ASSERT_EQ(out.chunks.size(), 1u);
    EXPECT_EQ(out.chunks[0], "a");
    EXPECT_EQ(out.terminal.code, ErrorCode::kInvalidArgument);
    EXPECT_EQ(out.done_calls, 1);
  }
  // 3) handler 放弃 writer：自动 kInvalidState 终态
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "abandon", "", 3000, &out));
    ASSERT_EQ(out.chunks.size(), 1u);
    EXPECT_EQ(out.chunks[0], "x");
    EXPECT_EQ(out.terminal.code, ErrorCode::kInvalidState);
  }
  // 4) 未知方法：单帧 status=1 错误响应（无分块）
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "no_such", "", 3000, &out));
    EXPECT_TRUE(out.chunks.empty());
    EXPECT_EQ(out.terminal.code, ErrorCode::kInvalidArgument);
  }
  // 5) 普通单响应方法兼容：无分块，on_done(Ok) 一次
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "echo", "hi", 3000, &out));
    EXPECT_TRUE(out.chunks.empty());
    EXPECT_EQ(out.terminal.code, ErrorCode::kOk);
    EXPECT_EQ(out.done_calls, 1);
  }

  client.Disconnect();
  const auto sr = server->GracefulShutdown();
  (void)sr;
}

TEST(RpcStreamTest, ConcurrentStreamsAndTimeout) {
  RpcRouter router;
  std::mutex writers_mu;
  std::vector<RpcStreamWriter> held_writers;  // "hang" 方法保留的 writer
  std::mutex threads_mu;
  std::vector<std::thread> threads;

  // 延迟流：handler 立即返回，后台线程跨线程写入 2 个分块后 Finish。
  ASSERT_TRUE(router
                  .RegisterStream("delayed",
                                  [&](std::string_view body, RpcStreamWriter writer) {
                                    std::thread t([body = std::string(body),
                                                   writer = std::move(writer)]() mutable {
                                      std::this_thread::sleep_for(milliseconds(20));
                                      (void)writer.Send("d1-" + body);
                                      std::this_thread::sleep_for(milliseconds(20));
                                      (void)writer.Send("d2-" + body);
                                      (void)writer.Finish();
                                    });
                                    std::lock_guard<std::mutex> lock(threads_mu);
                                    threads.push_back(std::move(t));
                                  })
                  .ok());
  // 挂起流：保持 writer 不结束，用于测试客户端总超时。
  ASSERT_TRUE(router
                  .RegisterStream("hang",
                                  [&](std::string_view, RpcStreamWriter writer) {
                                    (void)writer.Send("first");
                                    std::lock_guard<std::mutex> lock(writers_mu);
                                    held_writers.push_back(std::move(writer));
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
  client.SetOnConnected([&] { connected.fetch_add(1); });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);
  RpcClient rpc(client);

  // 两条并发流（同连接不同 id）+ 串行等待结果
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::string> chunks_a;
  std::vector<std::string> chunks_b;
  Error done_a{ErrorCode::kInvalidState, 0, "pending"};
  Error done_b = done_a;
  int done_count = 0;
  ASSERT_TRUE(rpc.CallStream(
                     "delayed", "A",
                     [&](std::string_view c) {
                       std::lock_guard<std::mutex> lock(mu);
                       chunks_a.emplace_back(c);
                     },
                     [&](Error e) {
                       std::lock_guard<std::mutex> lock(mu);
                       done_a = e;
                       ++done_count;
                       cv.notify_all();
                     },
                     milliseconds(3000))
                  .ok());
  ASSERT_TRUE(rpc.CallStream(
                     "delayed", "B",
                     [&](std::string_view c) {
                       std::lock_guard<std::mutex> lock(mu);
                       chunks_b.emplace_back(c);
                     },
                     [&](Error e) {
                       std::lock_guard<std::mutex> lock(mu);
                       done_b = e;
                       ++done_count;
                       cv.notify_all();
                     },
                     milliseconds(3000))
                  .ok());
  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return done_count == 2; }));
  }
  EXPECT_EQ(done_a.code, ErrorCode::kOk);
  EXPECT_EQ(done_b.code, ErrorCode::kOk);
  ASSERT_EQ(chunks_a.size(), 2u);
  EXPECT_EQ(chunks_a[0], "d1-A");
  EXPECT_EQ(chunks_a[1], "d2-A");
  ASSERT_EQ(chunks_b.size(), 2u);
  EXPECT_EQ(chunks_b[0], "d1-B");
  EXPECT_EQ(chunks_b[1], "d2-B");

  // 总超时：首块到达后流仍未结束，80ms 后 on_done(kTimeout) 恰好一次
  {
    StreamOutcome out;
    ASSERT_TRUE(CallStreamSync(rpc, "hang", "", 80, &out));
    ASSERT_EQ(out.chunks.size(), 1u);
    EXPECT_EQ(out.chunks[0], "first");
    EXPECT_EQ(out.terminal.code, ErrorCode::kTimeout);
    EXPECT_EQ(out.done_calls, 1);
  }

  for (auto& t : threads) {
    t.join();
  }
  {
    std::lock_guard<std::mutex> lock(writers_mu);
    held_writers.clear();  // 析构 → 自动终态（连接尚在；客户端已超时，响应被丢弃）
  }
  client.Disconnect();
  const auto sr = server->GracefulShutdown();
  (void)sr;
}

}  // namespace
}  // namespace netio

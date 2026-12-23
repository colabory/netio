// T210/T211 异步回复与连接上下文集成测试：
//  - Builder::OnConnect + Connection::SetUserContext/GetUserContext（每连接业务状态）
//  - RequestContext 拷贝到回调外 → ReplyAsync（跨线程延迟回复）
//  - ConnectionHandle::Send（跨线程服务端主动推送，TCP 与 WebSocket）
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "netio/core/event_loop.h"
#include "netio/net/socket.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/websocket_codec.h"
#include "netio/sdk/app_handler.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

bool PumpOnce(EventLoop& loop, int ms) {
  const auto r = loop.ScheduleTimer(milliseconds(ms), [] {});
  if (!r.ok()) {
    return false;
  }
  loop.RunOnce();
  return true;
}

template <typename Fn>
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 2) {
    if (cond()) {
      return true;
    }
    if (!PumpOnce(loop, 2)) {
      return false;
    }
  }
  return cond();
}

struct RawClient {
  Socket sock;
  EventLoop pump;
  std::string rx;
  bool eof = false;

  bool Connect(const std::string& addr) {
    const auto parsed = ParseIpv4Endpoint(addr);
    EXPECT_TRUE(parsed.ok());
    if (!parsed.ok()) {
      return false;
    }
    auto s = Socket::CreateTcp();
    EXPECT_TRUE(s.ok());
    if (!s.ok()) {
      return false;
    }
    const auto cr = s.value().Connect(parsed.value());
    EXPECT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
    sock = std::move(s.value());
    return true;
  }
  void PumpIo() {
    char buf[4096];
    for (;;) {
      const auto r = sock.Recv(buf, sizeof(buf));
      if (!r.ok() || r.value() == 0) {
        if (r.ok() && r.value() == 0) {
          eof = true;
        }
        break;
      }
      rx.append(buf, r.value());
    }
  }
  bool SendAll(const std::string& data) {
    return PumpUntil(pump, [&] {
      const auto s = sock.Send(data.data(), data.size());
      PumpIo();
      return s.ok() && s.value() == data.size();
    });
  }
  std::string TakeAll() {
    std::string out;
    out.swap(rx);
    return out;
  }
};

struct ConnState {
  int count = 0;
};

TEST(AsyncReplyTest, OnConnectUserContextAndReplyAsyncAndHandlePush) {
  std::mutex mu;
  std::shared_ptr<RequestContext> deferred_ctx;
  ConnectionHandle saved_handle;

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("length_field")
                    .OnConnect([](Connection& conn) {
                      // T211：每连接业务状态挂载到独立槽位（不覆盖框架 Pipeline 槽位）
                      conn.SetUserContext(std::make_shared<ConnState>());
                    })
                    .On([&](RequestContext& ctx, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      ConnState* state = ctx.connection()->GetUserContext<ConnState>();
                      if (state == nullptr) {
                        return Error{ErrorCode::kInvalidState, 0, "missing user context"};
                      }
                      ++state->count;
                      if (b->payload == "defer") {
                        // 保存上下文副本，回调外（另一线程）异步回复
                        std::lock_guard<std::mutex> lock(mu);
                        deferred_ctx = std::make_shared<RequestContext>(ctx);
                        return Error{};
                      }
                      if (b->payload == "handle") {
                        std::lock_guard<std::mutex> lock(mu);
                        saved_handle = ctx.connection_handle();
                        return ctx.Reply(std::make_unique<ByteMessage>("saved"));
                      }
                      return ctx.Reply(std::make_unique<ByteMessage>(
                          "count=" + std::to_string(state->count) + ":" + b->payload));
                    })
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  RawClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  LengthFieldCodec codec;
  auto enc = codec.NewEncoder();
  auto dec = codec.NewDecoder();
  auto send_msg = [&](const std::string& payload) {
    std::string frame;
    EXPECT_TRUE(enc->Encode(ByteMessage(payload), &frame).ok());
    EXPECT_TRUE(client.SendAll(frame));
  };
  std::string reply;
  auto pump_reply = [&] {
    reply.clear();
    EXPECT_TRUE(PumpUntil(client.pump, [&] {
      client.PumpIo();
      auto dr = dec->Feed(BufferView(client.rx.data(), client.rx.size()));
      client.rx.clear();
      while (dr.status == Decoder::Status::kFrame) {
        reply = dynamic_cast<ByteMessage*>(dr.message.get())->payload;
        dr = dec->Feed(BufferView{});
      }
      return !reply.empty();
    }));
    return reply;
  };

  // 同一连接的业务上下文跨消息保持
  send_msg("a");
  EXPECT_EQ(pump_reply(), "count=1:a");
  send_msg("b");
  EXPECT_EQ(pump_reply(), "count=2:b");

  // ReplyAsync：回调返回后在主线程（非 loop 线程）异步回复
  send_msg("defer");
  std::shared_ptr<RequestContext> ctx_holder;
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    std::lock_guard<std::mutex> lock(mu);
    ctx_holder = deferred_ctx;
    return ctx_holder != nullptr;
  }));
  client.PumpIo();  // 确认此时尚无回复
  EXPECT_TRUE(client.rx.empty());
  // 从另一线程异步回复（内部投递回 loop 线程编码发送）
  bool replied = false;
  std::thread worker(
      [&] { replied = ctx_holder->ReplyAsync(std::make_unique<ByteMessage>("late")); });
  worker.join();
  EXPECT_TRUE(replied);
  EXPECT_EQ(pump_reply(), "late");
  // 释放上下文副本（否则其持有的连接强引用会延长连接生命周期）
  ctx_holder.reset();
  {
    std::lock_guard<std::mutex> lock(mu);
    deferred_ctx.reset();
  }

  // ConnectionHandle::Send：保存句柄后跨线程主动推送
  send_msg("handle");
  EXPECT_EQ(pump_reply(), "saved");
  ConnectionHandle handle;
  {
    std::lock_guard<std::mutex> lock(mu);
    handle = saved_handle;
  }
  ASSERT_TRUE(handle.valid());
  ASSERT_TRUE(handle.Send(std::make_unique<ByteMessage>("push")));
  EXPECT_EQ(pump_reply(), "push");

  ASSERT_TRUE(server->GracefulShutdown().ok());
  EXPECT_FALSE(handle.valid());  // 连接与 server 销毁后句柄失效
}

std::string MakeMaskedFrame(std::uint8_t opcode, std::string_view payload) {
  constexpr std::uint8_t kMask[4] = {0x11, 0x22, 0x33, 0x44};
  std::string out;
  out.push_back(static_cast<char>(0x80u | opcode));
  out.push_back(static_cast<char>(0x80u | payload.size()));
  out.append(reinterpret_cast<const char*>(kMask), 4);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ kMask[i % 4]));
  }
  return out;
}

TEST(AsyncReplyTest, WebSocketServerPushViaConnectionHandle) {
  std::mutex mu;
  ConnectionHandle ws_handle;

  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .Protocol("websocket")
                    .On(MakeWebSocketHandler([&](RequestContext& ctx, const WsMessage& ws) {
                      if (ws.payload == "subscribe") {
                        std::lock_guard<std::mutex> lock(mu);
                        ws_handle = ctx.connection_handle();
                        return ctx.Reply(std::make_unique<WsMessage>(WsOpcode::kText, "ok"));
                      }
                      return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
                    }))
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  RawClient client;
  ASSERT_TRUE(client.Connect(server->listen_addr()));
  ASSERT_TRUE(client.SendAll(
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"));
  ASSERT_TRUE(PumpUntil(client.pump, [&] {
    client.PumpIo();
    return client.rx.find("\r\n\r\n") != std::string::npos;
  }));
  const std::size_t sep = client.rx.find("\r\n\r\n");
  const std::string head = client.rx.substr(0, sep);
  client.rx.erase(0, sep + 4);
  ASSERT_EQ(head.rfind("HTTP/1.1 101", 0), 0u);

  // 取一个服务端帧（未掩码，payload <126）
  auto take_frame = [&](std::uint8_t* opcode, std::string* payload) {
    payload->clear();
    return PumpUntil(client.pump, [&] {
      client.PumpIo();
      if (client.rx.size() < 2) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(client.rx[1]);
      if ((b1 & 0x80u) != 0) {
        return false;
      }
      const std::size_t len = b1 & 0x7Fu;
      if (client.rx.size() < 2 + len) {
        return false;
      }
      *opcode = static_cast<std::uint8_t>(static_cast<unsigned>(client.rx[0]) & 0x0Fu);
      payload->assign(client.rx, 2, len);
      client.rx.erase(0, 2 + len);
      return true;
    });
  };

  // 订阅并保存句柄
  ASSERT_TRUE(client.SendAll(MakeMaskedFrame(0x1, "subscribe")));
  std::uint8_t opcode = 0;
  std::string payload;
  ASSERT_TRUE(take_frame(&opcode, &payload));
  EXPECT_EQ(payload, "ok");

  // 主线程主动推送（经统一层 Pipeline 编码为服务端 WS 帧）
  ConnectionHandle handle;
  {
    std::lock_guard<std::mutex> lock(mu);
    handle = ws_handle;
  }
  ASSERT_TRUE(handle.Send(std::make_unique<WsMessage>(WsOpcode::kText, "push-1")));
  ASSERT_TRUE(take_frame(&opcode, &payload));
  EXPECT_EQ(opcode, 0x1u);
  EXPECT_EQ(payload, "push-1");

  ASSERT_TRUE(server->GracefulShutdown().ok());
}

}  // namespace
}  // namespace netio

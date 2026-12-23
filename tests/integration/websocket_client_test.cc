// T217 WebSocket 客户端集成测试：NetClient(Protocol "websocket_client") + SendMessage
// 对接 NetServer("websocket") + MakeWebSocketHandler（回显）。
// 握手 101 自动校验与数据阶段对上层透明；文本回显、子协议协商、close 关闭。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "netio/protocol/websocket_codec.h"
#include "netio/sdk/net_client.h"
#include "netio/sdk/net_server.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

TEST(WebSocketClientTest, HandshakeEchoSubprotocolAndClose) {
  // 服务端配置子协议 chat.v1
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .SetCodecFactory([] {
                      WebSocketServerCodec::Options opt;
                      opt.subprotocol = "chat.v1";
                      return std::make_unique<WebSocketServerCodec>(opt);
                    })
                    .On(MakeWebSocketHandler([](RequestContext& ctx, const WsMessage& ws) {
                      return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
                    }))
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.protocol = "websocket_client";
  opt.max_reconnect_attempts = 0;
  opt.codec_factory = [] {
    WebSocketClientCodec::Options copt;
    copt.subprotocols = {"chat.v1"};
    return std::make_unique<WebSocketClientCodec>(copt);
  };
  NetClient client(opt);

  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> connected{0};
  std::shared_ptr<WsMessage> last_message;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetHandler([&](RequestContext&, MessagePtr msg) -> Error {
    auto* m = dynamic_cast<WsMessage*>(msg.get());
    if (m == nullptr) {
      return Error{};
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      last_message = std::make_shared<WsMessage>(m->opcode, m->payload);
      cv.notify_all();
    }
    return Error{};
  });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);

  auto wait_message = [&](std::uint8_t opcode, std::string* payload) -> bool {
    std::unique_lock<std::mutex> lock(mu);
    if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_message != nullptr; })) {
      return false;
    }
    const bool op_match = static_cast<std::uint8_t>(last_message->opcode) == opcode;
    *payload = last_message->payload;
    last_message.reset();
    return op_match;
  };

  // 1) 握手请求 + 文本帧可以连续投递（服务端按序处理：先 101 后数据）
  ASSERT_TRUE(client
                  .SendMessage(std::make_unique<WsClientHandshakeRequest>(
                      "127.0.0.1", "/ws", std::vector<std::string>{"chat.v1"}))
                  .ok());
  ASSERT_TRUE(client.SendMessage(std::make_unique<WsMessage>(WsOpcode::kText, "hello-ws")).ok());
  std::string payload;
  ASSERT_TRUE(wait_message(0x1, &payload));
  EXPECT_EQ(payload, "hello-ws");

  // 2) 再发一帧文本（已处于数据阶段）
  ASSERT_TRUE(client.SendMessage(std::make_unique<WsMessage>(WsOpcode::kText, "second")).ok());
  ASSERT_TRUE(wait_message(0x1, &payload));
  EXPECT_EQ(payload, "second");

  // 3) 客户端发 close → 服务端回 close 并断开
  ASSERT_TRUE(client.SendMessage(std::make_unique<WsMessage>(WsOpcode::kClose, "")).ok());
  ASSERT_TRUE(wait_message(0x8, &payload));

  client.Disconnect();
  ASSERT_TRUE(server->GracefulShutdown().ok());
}

#ifdef NETIO_HAVE_ZLIB
TEST(WebSocketClientTest, PerMessageDeflateEndToEndThroughUnifiedLayer) {
  // 服务端开启 permessage-deflate；客户端经 codec_factory 开启；统一层自动透传扩展协商
  auto server = NetServer::Builder()
                    .Listen("127.0.0.1:0")
                    .IoThreads(1)
                    .SignalHandlers(false)
                    .SetCodecFactory([] {
                      WebSocketServerCodec::Options opt;
                      opt.enable_permessage_deflate = true;
                      return std::make_unique<WebSocketServerCodec>(opt);
                    })
                    .On(MakeWebSocketHandler([](RequestContext& ctx, const WsMessage& ws) {
                      return ctx.Reply(std::make_unique<WsMessage>(ws.opcode, ws.payload));
                    }))
                    .Build();
  ASSERT_TRUE(server->Start().ok());

  NetClient::Options opt;
  opt.addr = server->listen_addr();
  opt.protocol = "websocket_client";
  opt.max_reconnect_attempts = 0;
  opt.codec_factory = [] {
    WebSocketClientCodec::Options copt;
    copt.enable_permessage_deflate = true;
    return std::make_unique<WebSocketClientCodec>(copt);
  };
  NetClient client(opt);

  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> connected{0};
  std::shared_ptr<WsMessage> last_message;
  client.SetOnConnected([&] { connected.fetch_add(1); });
  client.SetHandler([&](RequestContext&, MessagePtr msg) -> Error {
    auto* m = dynamic_cast<WsMessage*>(msg.get());
    if (m == nullptr) {
      return Error{};
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      last_message = std::make_shared<WsMessage>(m->opcode, m->payload);
      cv.notify_all();
    }
    return Error{};
  });
  ASSERT_TRUE(client.Connect().ok());
  for (int i = 0; i < 3000 && connected.load() == 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  ASSERT_EQ(connected.load(), 1);

  ASSERT_TRUE(
      client.SendMessage(std::make_unique<WsClientHandshakeRequest>("127.0.0.1", "/ws")).ok());
  const std::string big(256, 'Z');
  ASSERT_TRUE(client.SendMessage(std::make_unique<WsMessage>(WsOpcode::kText, big)).ok());
  std::unique_lock<std::mutex> lock(mu);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last_message != nullptr; }));
  EXPECT_EQ(last_message->payload, big);
  lock.unlock();

  client.Disconnect();
  ASSERT_TRUE(server->GracefulShutdown().ok());
}
#endif

}  // namespace
}  // namespace netio

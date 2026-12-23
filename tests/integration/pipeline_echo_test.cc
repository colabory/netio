// T048 Pipeline + Connection 集成：Acceptor → Connection → LengthField Pipeline 端到端回显。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/acceptor.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/pipeline.h"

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
bool PumpUntil(EventLoop& loop, Fn&& cond, int max_ms = 5000) {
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

TEST(PipelineEchoIntegrationTest, EchoThroughConnectionAndLengthFieldPipeline) {
  EventLoop loop;
  Acceptor acceptor(&loop, "127.0.0.1:0");
  std::shared_ptr<Connection> server_conn;
  std::unique_ptr<Pipeline> server_pipeline;

  ASSERT_TRUE(acceptor
                  .Start([&](Socket s, const std::string&) {
                    auto transport = std::make_unique<TcpTransport>(&loop, std::move(s));
                    server_conn = Connection::Create(&loop, std::move(transport));
                    ASSERT_NE(server_conn, nullptr);

                    server_pipeline = std::make_unique<Pipeline>();
                    server_pipeline->SetCodec(std::make_unique<LengthFieldCodec>());
                    Pipeline* const raw_pipeline = server_pipeline.get();
                    server_pipeline->SetHandler([raw_pipeline](Connection* c, MessagePtr msg) {
                      std::string out;
                      const Error enc = raw_pipeline->Encode(c, std::move(msg), &out);
                      if (!enc.ok()) {
                        return enc;
                      }
                      const auto sr = c->Send(BufferView(out.data(), out.size()));
                      (void)sr;
                      return Error{};
                    });
                    server_conn->SetReadCallback([raw_pipeline](Connection* c, BufferView data) {
                      const Error e = raw_pipeline->Feed(c, data);
                      (void)e;
                    });
                  })
                  .ok());

  const auto parsed = ParseIpv4Endpoint(acceptor.listen_addr());
  ASSERT_TRUE(parsed.ok());
  auto client = Socket::CreateTcp();
  ASSERT_TRUE(client.ok());
  const auto cr = client.value().Connect(parsed.value());
  ASSERT_TRUE(cr.ok() || cr.error().code == ErrorCode::kWouldBlock);
  ASSERT_TRUE(PumpUntil(loop, [&] { return server_conn != nullptr; }));

  // 客户端用同一协议编码两帧粘包发送
  LengthFieldCodec client_codec;
  auto client_encoder = client_codec.NewEncoder();
  auto client_decoder = client_codec.NewDecoder();
  std::string frames;
  ASSERT_TRUE(client_encoder->Encode(ByteMessage("one"), &frames).ok());
  ASSERT_TRUE(client_encoder->Encode(ByteMessage("two-longer-payload"), &frames).ok());
  const auto sent = client.value().Send(frames.data(), frames.size());
  ASSERT_TRUE(sent.ok());
  ASSERT_EQ(sent.value(), frames.size());

  std::vector<std::string> echoed;
  ASSERT_TRUE(PumpUntil(
      loop,
      [&] {
        char buf[512];
        for (;;) {
          const auto r = client.value().Recv(buf, sizeof(buf));
          if (!r.ok() || r.value() == 0) {
            break;
          }
          auto dr = client_decoder->Feed(BufferView(buf, r.value()));
          while (dr.status == Decoder::Status::kFrame) {
            echoed.push_back(dynamic_cast<ByteMessage*>(dr.message.get())->payload);
            dr = client_decoder->Feed(BufferView{});
          }
        }
        return echoed.size() >= 2;
      },
      5000));

  ASSERT_EQ(echoed.size(), 2u);
  EXPECT_EQ(echoed[0], "one");
  EXPECT_EQ(echoed[1], "two-longer-payload");

  server_conn->Close();
  acceptor.Stop();
}

}  // namespace
}  // namespace netio

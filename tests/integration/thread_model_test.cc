// T057 线程模型集成测试：真实 loop 线程 + 多生产者跨线程 Post / 跨线程 Send 与关闭竞态。
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "netio/core/event_loop.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "socket_pair_util.h"

namespace netio {
namespace {

TEST(ThreadModelIntegrationTest, EventLoopPostStressFromMultipleThreads) {
  EventLoop loop;
  std::thread loop_thread([&] { loop.Run(); });

  std::atomic<int> executed{0};
  std::vector<std::thread> producers;
  for (int t = 0; t < 4; ++t) {
    producers.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) {
        const auto r = loop.Post([&] { executed.fetch_add(1); });
        ASSERT_TRUE(r.ok());
      }
    });
  }
  for (auto& p : producers) {
    p.join();
  }

  std::promise<void> drained;
  ASSERT_TRUE(loop.Post([&] { drained.set_value(); }).ok());
  drained.get_future().wait();
  EXPECT_EQ(executed.load(), 8000);

  loop.Stop();
  loop_thread.join();
}

TEST(ThreadModelIntegrationTest, CrossThreadSendStressWithCloseRace) {
  EventLoop loop;
  std::thread loop_thread([&] { loop.Run(); });

  std::atomic<int> close_count{0};
  std::promise<void> ready;
  std::shared_ptr<Connection> conn;
  Socket peer;

  ASSERT_TRUE(
      loop.Post([&] {
            auto pair = MakeConnectedTcpPair();
            ASSERT_TRUE(pair.ok());
            peer = std::move(pair.value().first);
            Connection::Options opts;
            opts.write_queue.high_watermark = 16 * 1024;
            opts.write_queue.low_watermark = 4 * 1024;
            opts.write_queue.policy = BackpressurePolicy::kReject;
            auto transport = std::make_unique<TcpTransport>(&loop, std::move(pair.value().second));
            conn = Connection::Create(&loop, std::move(transport), opts);
            ASSERT_NE(conn, nullptr);
            conn->SetCloseCallback([&](Connection*, CloseReason) { close_count.fetch_add(1); });
            ready.set_value();
          })
          .ok());
  ready.get_future().wait();
  ASSERT_NE(conn, nullptr);

  // 4 个线程并发跨线程 Send（对端不读 → 最终触发写队列背压/关闭竞态）
  std::atomic<int> accepted{0};
  std::atomic<int> rejected{0};
  const char payload[] = "ping-payload";
  std::vector<std::thread> workers;
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([&] {
      for (int i = 0; i < 5000; ++i) {
        const auto r = conn->Send(BufferView(payload, sizeof(payload) - 1));
        if (r.ok() && r.value().status != SendResult::Status::kRejected) {
          accepted.fetch_add(1);
        } else {
          rejected.fetch_add(1);
        }
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }

  std::promise<void> drained;
  ASSERT_TRUE(loop.Post([&] { drained.set_value(); }).ok());
  drained.get_future().wait();

  std::promise<void> closed;
  ASSERT_TRUE(loop.Post([&] {
                    conn->Close();
                    closed.set_value();
                  })
                  .ok());
  closed.get_future().wait();

  loop.Stop();
  loop_thread.join();

  EXPECT_EQ(close_count.load(), 1);  // on_close 恰好一次
  EXPECT_EQ(conn->state(), ConnectionState::kClosed);
  EXPECT_GT(accepted.load() + rejected.load(), 0);
  peer.Close();
}

}  // namespace
}  // namespace netio

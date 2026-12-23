// T060 指标接线测试：使用本地 MetricsRegistry 隔离全局状态，通过 ExportPrometheus 断言。
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>

#include "mock_poller.h"
#include "netio/core/event_loop.h"
#include "netio/memory/buffer_pool.h"
#include "netio/net/connection.h"
#include "netio/net/tcp_transport.h"
#include "netio/obs/metrics.h"
#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/pipeline.h"
#include "netio/runtime/thread_pool.h"
#include "socket_pair_util.h"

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

TEST(MetricsWiringTest, EventLoopObservesLatencyAndRegistersStallCounter) {
  MetricsRegistry reg;
  auto mock = std::make_unique<MockPoller>();
  FakeClock clock;
  EventLoop loop(std::move(mock), &clock, 1024, &reg);
  loop.RunOnce();
  loop.RunOnce();

  const std::string text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_loop_latency_seconds_count 2"), std::string::npos);
  EXPECT_NE(text.find("netio_loop_stall_total 0"), std::string::npos);
  EXPECT_NE(text.find("netio_timer_pending 0"), std::string::npos);

  // timer_pending 随调度/取消更新
  const auto id = loop.ScheduleTimer(milliseconds(100), [] {});
  ASSERT_TRUE(id.ok());
  EXPECT_NE(reg.ExportPrometheus().find("netio_timer_pending 1"), std::string::npos);
  loop.CancelTimer(id.value());
  EXPECT_NE(reg.ExportPrometheus().find("netio_timer_pending 0"), std::string::npos);
}

TEST(MetricsWiringTest, PipelineDecodeErrorsAndBufferPoolPages) {
  MetricsRegistry reg;

  // Pipeline 解码错误指标
  LengthFieldConfig cfg;  // adjustment 0，header 4
  cfg.max_frame_size = 64;
  Pipeline p(&reg);
  p.SetCodec(std::make_unique<LengthFieldCodec>(cfg));
  p.SetHandler([](Connection*, MessagePtr) { return Error{}; });
  std::string bad_small("\x00\x00\x00\x01", 4);
  EXPECT_EQ(p.Feed(nullptr, BufferView(bad_small.data(), bad_small.size())).code,
            ErrorCode::kDecodeError);
  p.Reset();
  std::string bad_large("\x00\x00\x01\x00", 4);
  EXPECT_EQ(p.Feed(nullptr, BufferView(bad_large.data(), bad_large.size())).code,
            ErrorCode::kFrameTooLarge);

  std::string text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_decode_errors_total{reason=\"decode_error\"} 1"), std::string::npos);
  EXPECT_NE(text.find("netio_decode_errors_total{reason=\"frame_too_large\"} 1"),
            std::string::npos);

  // BufferPool 缓存字节 gauge
  BufferPool pool;
  pool.SetMetrics(&reg);
  const auto blk = pool.Alloc(512);  // class 1k
  ASSERT_TRUE(blk.ok());
  pool.Free(blk.value());
  text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_memory_buffer_pool_bytes{class=\"1k\"} 1024"), std::string::npos);
}

TEST(MetricsWiringTest, ConnectionLifecycleAndByteMetrics) {
  MetricsRegistry reg;
  EventLoop loop;
  auto pair = MakeConnectedTcpPair();
  ASSERT_TRUE(pair.ok());
  Socket peer = std::move(pair.value().first);
  Socket server = std::move(pair.value().second);

  Connection::Options opts;
  opts.metrics = &reg;
  auto transport = std::make_unique<TcpTransport>(&loop, std::move(server));
  auto conn = Connection::Create(&loop, std::move(transport), opts);
  ASSERT_NE(conn, nullptr);

  std::string received;
  conn->SetReadCallback([&](Connection*, BufferView d) { received.append(d.data(), d.size()); });

  std::string text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_connections_current 1"), std::string::npos);
  EXPECT_NE(text.find("netio_connections_opened_total 1"), std::string::npos);

  // 读字节
  const auto peer_sent = peer.Send("hello", 5);
  ASSERT_TRUE(peer_sent.ok());
  ASSERT_TRUE(PumpUntil(loop, [&] { return received == "hello"; }));
  EXPECT_NE(reg.ExportPrometheus().find("netio_bytes_read_total 5"), std::string::npos);

  // 写字节
  const auto sent = conn->Send(BufferView("abc", 3));
  ASSERT_TRUE(sent.ok());
  EXPECT_NE(reg.ExportPrometheus().find("netio_bytes_written_total 3"), std::string::npos);

  conn->Close();
  text = reg.ExportPrometheus();
  EXPECT_NE(text.find("netio_connections_current 0"), std::string::npos);
  EXPECT_NE(text.find("netio_connections_closed_total{reason=\"local_close\"} 1"),
            std::string::npos);
  EXPECT_NE(text.find("netio_write_queue_bytes 0"), std::string::npos);
  EXPECT_NE(text.find("netio_write_queue_depth 0"), std::string::npos);
}

TEST(MetricsWiringTest, ThreadPoolQueueDepthAndRejectedMetrics) {
  MetricsRegistry reg;
  {
    ThreadPool pool(1, 2, &reg);
    std::promise<void> started;
    std::promise<void> release;
    auto release_future = release.get_future();
    ASSERT_TRUE(pool.Submit([&] {
                      started.set_value();
                      release_future.wait();
                    })
                    .ok());
    started.get_future().wait();

    ASSERT_TRUE(pool.Submit([] {}).ok());
    ASSERT_TRUE(pool.Submit([] {}).ok());
    const auto full = pool.Submit([] {});
    ASSERT_FALSE(full.ok());

    const std::string text = reg.ExportPrometheus();
    EXPECT_NE(text.find("netio_threadpool_rejected_total 1"), std::string::npos);
    EXPECT_NE(text.find("netio_threadpool_queue_depth 2"), std::string::npos);

    release.set_value();
    pool.Shutdown();
  }
  EXPECT_NE(reg.ExportPrometheus().find("netio_threadpool_queue_depth 0"), std::string::npos);
}

}  // namespace
}  // namespace netio

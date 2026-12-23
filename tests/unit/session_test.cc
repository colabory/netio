// Session 单元测试（T047）：MockPoller + FakeClock，单线程 RunOnce 驱动。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "mock_poller.h"
#include "netio/core/event_loop.h"
#include "netio/protocol/session.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

class SessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockPoller>();
    mock_ = mock.get();
    loop_ = std::make_unique<EventLoop>(std::move(mock), &clock_);
  }

  void AdvanceAndRun(int ms) {
    clock_.Advance(milliseconds(ms));
    loop_->RunOnce();
  }

  FakeClock clock_;
  MockPoller* mock_ = nullptr;
  std::unique_ptr<EventLoop> loop_;
};

TEST_F(SessionTest, RequestSendsAndResponseMatches) {
  std::vector<std::pair<std::uint64_t, std::string>> sent;
  Session session(loop_.get(), [&](std::uint64_t id, const Message& msg) -> Error {
    const auto* b = dynamic_cast<const ByteMessage*>(&msg);
    sent.emplace_back(id, b != nullptr ? b->payload : std::string());
    return Error{};
  });

  bool called = false;
  Result<MessagePtr> result(Error{ErrorCode::kInvalidState, 0, "no result yet"});
  const Error e = session.Request(42, std::make_unique<ByteMessage>("hello"), milliseconds(100),
                                  [&](Result<MessagePtr> r) {
                                    called = true;
                                    result = std::move(r);
                                  });
  ASSERT_TRUE(e.ok());
  EXPECT_EQ(session.pending_count(), 1u);
  EXPECT_TRUE(session.IsPending(42));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(sent[0].first, 42u);
  EXPECT_EQ(sent[0].second, "hello");

  ASSERT_TRUE(session.HandleResponse(42, std::make_unique<ByteMessage>("world")).ok());
  EXPECT_TRUE(called);
  ASSERT_TRUE(result.ok());
  auto* msg = dynamic_cast<ByteMessage*>(result.value().get());
  ASSERT_NE(msg, nullptr);
  EXPECT_EQ(msg->payload, "world");
  EXPECT_EQ(session.pending_count(), 0u);
  EXPECT_FALSE(session.IsPending(42));
}

TEST_F(SessionTest, SenderFailureLeavesNoPending) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error {
    return Error{ErrorCode::kEncodeError, 0, "send failed"};
  });
  int calls = 0;
  const Error e = session.Request(1, std::make_unique<ByteMessage>("x"), milliseconds(100),
                                  [&](Result<MessagePtr>) { ++calls; });
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
  EXPECT_EQ(session.pending_count(), 0u);
  EXPECT_EQ(calls, 0);
}

TEST_F(SessionTest, RequestRejectsInvalidArgs) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  EXPECT_EQ(session.Request(1, std::make_unique<ByteMessage>("x"), milliseconds(10), nullptr).code,
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(session.Request(1, nullptr, milliseconds(10), [](Result<MessagePtr>) {}).code,
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(session.pending_count(), 0u);
}

TEST_F(SessionTest, DuplicateIdRejected) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  ASSERT_TRUE(session
                  .Request(1, std::make_unique<ByteMessage>("a"), milliseconds(100),
                           [](Result<MessagePtr>) {})
                  .ok());
  const Error e = session.Request(1, std::make_unique<ByteMessage>("b"), milliseconds(100),
                                  [](Result<MessagePtr>) {});
  EXPECT_EQ(e.code, ErrorCode::kInvalidState);
  EXPECT_EQ(session.pending_count(), 1u);
}

TEST_F(SessionTest, MaxPendingRejectedThenFreed) {
  int sends = 0;
  Session session(
      loop_.get(),
      [&](std::uint64_t, const Message&) -> Error {
        ++sends;
        return Error{};
      },
      2);
  ASSERT_TRUE(session
                  .Request(1, std::make_unique<ByteMessage>("a"), milliseconds(100),
                           [](Result<MessagePtr>) {})
                  .ok());
  ASSERT_TRUE(session
                  .Request(2, std::make_unique<ByteMessage>("b"), milliseconds(100),
                           [](Result<MessagePtr>) {})
                  .ok());
  const Error e = session.Request(3, std::make_unique<ByteMessage>("c"), milliseconds(100),
                                  [](Result<MessagePtr>) {});
  EXPECT_EQ(e.code, ErrorCode::kResourceExhausted);
  EXPECT_EQ(sends, 2);  // 被拒绝的请求不会调用 sender

  ASSERT_TRUE(session.HandleResponse(1, std::make_unique<ByteMessage>("r")).ok());
  EXPECT_TRUE(session
                  .Request(3, std::make_unique<ByteMessage>("c"), milliseconds(100),
                           [](Result<MessagePtr>) {})
                  .ok());
}

TEST_F(SessionTest, TimeoutFiresCallbackAndLateResponseRejected) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  bool called = false;
  ErrorCode got = ErrorCode::kOk;
  ASSERT_TRUE(session
                  .Request(7, std::make_unique<ByteMessage>("q"), milliseconds(50),
                           [&](Result<MessagePtr> r) {
                             called = true;
                             got = r.ok() ? ErrorCode::kOk : r.error().code;
                           })
                  .ok());

  AdvanceAndRun(49);
  EXPECT_FALSE(called);
  AdvanceAndRun(1);
  EXPECT_TRUE(called);
  EXPECT_EQ(got, ErrorCode::kTimeout);
  EXPECT_EQ(session.pending_count(), 0u);

  const Error late = session.HandleResponse(7, std::make_unique<ByteMessage>("late"));
  EXPECT_EQ(late.code, ErrorCode::kInvalidArgument);
}

TEST_F(SessionTest, HandleResponseUnknownIdRejected) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  const Error e = session.HandleResponse(99, std::make_unique<ByteMessage>("x"));
  EXPECT_EQ(e.code, ErrorCode::kInvalidArgument);
}

TEST_F(SessionTest, FailAllInvokesPendingWithCode) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  std::vector<std::uint64_t> ids;
  std::vector<ErrorCode> codes;
  for (std::uint64_t id = 1; id <= 2; ++id) {
    ASSERT_TRUE(session
                    .Request(id, std::make_unique<ByteMessage>("q"), milliseconds(100),
                             [&, id](Result<MessagePtr> r) {
                               ids.push_back(id);
                               codes.push_back(r.ok() ? ErrorCode::kOk : r.error().code);
                             })
                    .ok());
  }
  session.FailAll(ErrorCode::kConnectionClosed);
  EXPECT_EQ(session.pending_count(), 0u);
  ASSERT_EQ(ids.size(), 2u);
  ASSERT_EQ(codes.size(), 2u);
  EXPECT_EQ(codes[0], ErrorCode::kConnectionClosed);
  EXPECT_EQ(codes[1], ErrorCode::kConnectionClosed);

  // 失败后定时器已取消：推进时间不应再次回调
  AdvanceAndRun(1000);
  EXPECT_EQ(ids.size(), 2u);
}

TEST_F(SessionTest, CancelRemovesWithoutCallback) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  int calls = 0;
  ASSERT_TRUE(session
                  .Request(5, std::make_unique<ByteMessage>("q"), milliseconds(50),
                           [&](Result<MessagePtr>) { ++calls; })
                  .ok());
  EXPECT_TRUE(session.Cancel(5));
  EXPECT_FALSE(session.Cancel(5));
  EXPECT_EQ(session.pending_count(), 0u);

  AdvanceAndRun(100);
  EXPECT_EQ(calls, 0);
}

TEST_F(SessionTest, IdleTimeoutFiresAfterInactivityAndTouchResets) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  int idle_calls = 0;
  session.SetIdleTimeout(milliseconds(100), [&] { ++idle_calls; });

  AdvanceAndRun(60);
  EXPECT_EQ(idle_calls, 0);
  session.Touch();    // 重置：下次到期 = 当前(60) + 100 = 160
  AdvanceAndRun(60);  // t = 120
  EXPECT_EQ(idle_calls, 0);
  AdvanceAndRun(40);  // t = 160
  EXPECT_EQ(idle_calls, 1);
  AdvanceAndRun(200);  // 一次性：不再重复触发
  EXPECT_EQ(idle_calls, 1);
}

TEST_F(SessionTest, HeartbeatFiresPeriodicallyUntilStopped) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  int beats = 0;
  session.SetHeartbeatInterval(milliseconds(100), [&] { ++beats; });

  AdvanceAndRun(100);
  EXPECT_EQ(beats, 1);
  AdvanceAndRun(100);
  EXPECT_EQ(beats, 2);

  session.SetHeartbeatInterval(milliseconds(0), nullptr);  // 停止
  AdvanceAndRun(500);
  EXPECT_EQ(beats, 2);
}

TEST_F(SessionTest, RequestAndResponseTouchActivity) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  int idle_calls = 0;
  session.SetIdleTimeout(milliseconds(100), [&] { ++idle_calls; });

  AdvanceAndRun(60);
  ASSERT_TRUE(session
                  .Request(1, std::make_unique<ByteMessage>("q"), milliseconds(500),
                           [](Result<MessagePtr>) {})
                  .ok());  // Touch → 到期 160
  AdvanceAndRun(60);       // t = 120
  EXPECT_EQ(idle_calls, 0);
  ASSERT_TRUE(session.HandleResponse(1, std::make_unique<ByteMessage>("r")).ok());  // Touch → 220
  AdvanceAndRun(60);                                                                // t = 180
  EXPECT_EQ(idle_calls, 0);
  AdvanceAndRun(40);  // t = 220
  EXPECT_EQ(idle_calls, 1);
}

TEST_F(SessionTest, RequestStreamDeliversChunksThenFinal) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  std::vector<std::string> chunks;
  int finals = 0;
  const auto is_final = [](const Message& msg) {
    const auto* b = dynamic_cast<const ByteMessage*>(&msg);
    return b != nullptr && b->payload.rfind("END", 0) == 0;
  };
  const Error e = session.RequestStream(
      7, std::make_unique<ByteMessage>("go"), milliseconds(500), is_final,
      [&](Result<MessagePtr> r) {
        if (r.ok()) {
          ++finals;
          if (const auto* b = dynamic_cast<const ByteMessage*>(r.value().get())) {
            chunks.push_back(b->payload);
          }
        } else {
          chunks.push_back("ERR");
        }
      });
  ASSERT_TRUE(e.ok());
  EXPECT_EQ(session.pending_count(), 1u);

  // 非终态分块：pending 保留，回调多次
  ASSERT_TRUE(session.HandleResponseOrChunk(7, std::make_unique<ByteMessage>("c1")).ok());
  ASSERT_TRUE(session.HandleResponseOrChunk(7, std::make_unique<ByteMessage>("c2")).ok());
  EXPECT_EQ(session.pending_count(), 1u);
  ASSERT_EQ(chunks.size(), 2u);
  EXPECT_EQ(chunks[0], "c1");
  EXPECT_EQ(chunks[1], "c2");

  // 终态：结束 pending 并再回调一次
  ASSERT_TRUE(session.HandleResponseOrChunk(7, std::make_unique<ByteMessage>("END")).ok());
  EXPECT_EQ(session.pending_count(), 0u);
  EXPECT_FALSE(session.IsPending(7));
  ASSERT_EQ(chunks.size(), 3u);
  EXPECT_EQ(chunks[2], "END");
  EXPECT_EQ(finals, 3);

  // 终态后迟到的分块：未知 id
  EXPECT_EQ(session.HandleResponseOrChunk(7, std::make_unique<ByteMessage>("late")).code,
            ErrorCode::kInvalidArgument);
}

TEST_F(SessionTest, RequestStreamTimeoutAndFailAllEndOnce) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  std::vector<ErrorCode> outcomes;
  const auto is_final = [](const Message& msg) {
    const auto* b = dynamic_cast<const ByteMessage*>(&msg);
    return b != nullptr && b->payload == "END";
  };
  ASSERT_TRUE(session
                  .RequestStream(9, std::make_unique<ByteMessage>("go"), milliseconds(50), is_final,
                                 [&](Result<MessagePtr> r) {
                                   outcomes.push_back(r.ok() ? ErrorCode::kOk : r.error().code);
                                 })
                  .ok());
  ASSERT_TRUE(session.HandleResponseOrChunk(9, std::make_unique<ByteMessage>("c1")).ok());
  AdvanceAndRun(60);  // 总超时到期：pending 结束并回调 kTimeout 一次
  EXPECT_EQ(session.pending_count(), 0u);
  ASSERT_EQ(outcomes.size(), 2u);
  EXPECT_EQ(outcomes[0], ErrorCode::kOk);
  EXPECT_EQ(outcomes[1], ErrorCode::kTimeout);
  session.FailAll(ErrorCode::kConnectionClosed);  // 已无 pending：不再回调
  EXPECT_EQ(outcomes.size(), 2u);

  // 未到期即断开：FailAll 恰好一次错误回调
  ASSERT_TRUE(session
                  .RequestStream(10, std::make_unique<ByteMessage>("go"), milliseconds(500),
                                 is_final,
                                 [&](Result<MessagePtr> r) {
                                   outcomes.push_back(r.ok() ? ErrorCode::kOk : r.error().code);
                                 })
                  .ok());
  session.FailAll(ErrorCode::kConnectionClosed);
  ASSERT_EQ(outcomes.size(), 3u);
  EXPECT_EQ(outcomes[2], ErrorCode::kConnectionClosed);

  // 空谓词/空回调校验
  EXPECT_EQ(session
                .RequestStream(11, std::make_unique<ByteMessage>("x"), milliseconds(10),
                               Session::FinalPredicate(), [](Result<MessagePtr>) {})
                .code,
            ErrorCode::kInvalidArgument);
}

}  // namespace
}  // namespace netio

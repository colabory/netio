// T075/T076 协程适配层单测（独立 C++20 目标；MockPoller + FakeClock 驱动）。
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>

#include "mock_poller.h"
#include "netio/core/event_loop.h"
#include "netio/protocol/session.h"
#include "netio/sdk/coroutine.h"

namespace netio {
namespace {

using std::chrono::milliseconds;

Task<int> InnerValue(int v) {
  co_return v + 1;
}

Task<int> OuterChain(int v) {
  const int inner = co_await InnerValue(v);
  co_return inner * 2;
}

Task<int> ThreeDeep() {
  const int a = co_await OuterChain(1);  // 4
  const int b = co_await OuterChain(a);  // 10
  co_return a + b;                       // 14
}

TEST(CoroutineTaskTest, TaskChainResolvesThroughCoAwait) {
  Task<int> root = OuterChain(20);
  EXPECT_FALSE(root.done());
  root.Start();
  ASSERT_TRUE(root.done());
  EXPECT_EQ(root.TakeResult(), 42);

  Task<int> deep = ThreeDeep();
  deep.Start();
  ASSERT_TRUE(deep.done());
  EXPECT_EQ(deep.TakeResult(), 14);
}

Task<void> SleepAndSet(EventLoop& loop, Duration delay, bool* flag) {
  co_await SleepFor(loop, delay);
  *flag = true;
}

Task<void> AwaitSessionRequest(Session& session, std::uint64_t id, std::string* out,
                               ErrorCode* code) {
  const Result<MessagePtr> r =
      co_await RequestAsync(session, id, std::make_unique<ByteMessage>("q"), milliseconds(50));
  if (!r.ok()) {
    *code = r.error().code;
    co_return;
  }
  auto* b = dynamic_cast<ByteMessage*>(r.value().get());
  *out = b != nullptr ? b->payload : std::string();
  *code = ErrorCode::kOk;
}

class CoroutineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockPoller>();
    mock_ = mock.get();
    loop_ = std::make_unique<EventLoop>(std::move(mock), &clock_, 1024);
  }

  FakeClock clock_;
  MockPoller* mock_ = nullptr;
  std::unique_ptr<EventLoop> loop_;
};

TEST_F(CoroutineTest, SleepForSuspendsUntilTimerDue) {
  bool flag = false;
  Task<void> t = SleepAndSet(*loop_, milliseconds(50), &flag);
  t.Start();
  EXPECT_FALSE(flag);
  EXPECT_FALSE(t.done());

  clock_.Advance(milliseconds(49));
  loop_->RunOnce();
  EXPECT_FALSE(flag);

  clock_.Advance(milliseconds(1));
  loop_->RunOnce();
  EXPECT_TRUE(flag);
  EXPECT_TRUE(t.done());
}

TEST_F(CoroutineTest, SleepForZeroDoesNotSuspend) {
  bool flag = false;
  Task<void> t = SleepAndSet(*loop_, Duration::zero(), &flag);
  t.Start();
  EXPECT_TRUE(flag);
  EXPECT_TRUE(t.done());
}

TEST_F(CoroutineTest, SessionRequestAwaitResumesWithResponse) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  std::string out;
  ErrorCode code = ErrorCode::kInvalidState;
  Task<void> t = AwaitSessionRequest(session, 7, &out, &code);
  t.Start();
  EXPECT_FALSE(t.done());

  ASSERT_TRUE(session.HandleResponse(7, std::make_unique<ByteMessage>("answer")).ok());
  EXPECT_TRUE(t.done());
  EXPECT_EQ(out, "answer");
  EXPECT_EQ(code, ErrorCode::kOk);
}

TEST_F(CoroutineTest, SessionRequestAwaitTimesOut) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error { return Error{}; });
  std::string out;
  ErrorCode code = ErrorCode::kOk;
  Task<void> t = AwaitSessionRequest(session, 8, &out, &code);
  t.Start();
  EXPECT_FALSE(t.done());

  clock_.Advance(milliseconds(50));
  loop_->RunOnce();
  EXPECT_TRUE(t.done());
  EXPECT_EQ(code, ErrorCode::kTimeout);
  EXPECT_TRUE(out.empty());
}

TEST_F(CoroutineTest, SessionRequestAwaitSyncErrorContinuesImmediately) {
  Session session(loop_.get(), [](std::uint64_t, const Message&) -> Error {
    return Error{ErrorCode::kEncodeError, 0, "send failed"};
  });
  std::string out;
  ErrorCode code = ErrorCode::kOk;
  Task<void> t = AwaitSessionRequest(session, 9, &out, &code);
  t.Start();
  EXPECT_TRUE(t.done());
  EXPECT_EQ(code, ErrorCode::kEncodeError);
}

}  // namespace
}  // namespace netio

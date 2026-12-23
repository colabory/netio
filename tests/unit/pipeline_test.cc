#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/pipeline.h"

namespace netio {
namespace {

class TagMiddleware final : public Middleware {
 public:
  TagMiddleware(std::string tag, std::string name, std::vector<std::string>* log)
      : tag_(std::move(tag)), name_(std::move(name)), log_(log) {}

  Error OnRead(MessagePtr msg, MessagePtr* out) override {
    log_->push_back(name_ + ":read");
    if (auto* b = dynamic_cast<ByteMessage*>(msg.get())) {
      b->payload += tag_;
    }
    *out = std::move(msg);
    return Error{};
  }
  Error OnWrite(MessagePtr msg, MessagePtr* out) override {
    log_->push_back(name_ + ":write");
    if (auto* b = dynamic_cast<ByteMessage*>(msg.get())) {
      b->payload += tag_;
    }
    *out = std::move(msg);
    return Error{};
  }
  void OnClose() override { log_->push_back(name_ + ":close"); }

 private:
  std::string tag_;
  std::string name_;
  std::vector<std::string>* log_;
};

class RejectMiddleware final : public Middleware {
 public:
  explicit RejectMiddleware(ErrorCode code) : code_(code) {}
  Error OnRead(MessagePtr /*msg*/, MessagePtr* /*out*/) override {
    return Error{code_, 0, "rejected by middleware"};
  }

 private:
  ErrorCode code_;
};

std::string EncodeFrame(Pipeline& p, const std::string& payload) {
  std::string out;
  const Error e = p.Encode(nullptr, std::make_unique<ByteMessage>(payload), &out);
  EXPECT_TRUE(e.ok());
  return out;
}

TEST(PipelineTest, FeedAndEncodeWithoutCodecReturnInvalidState) {
  Pipeline p;
  const auto e = p.Feed(nullptr, BufferView("x", 1));
  EXPECT_EQ(e.code, ErrorCode::kInvalidState);
  std::string out;
  const auto enc = p.Encode(nullptr, std::make_unique<ByteMessage>("x"), &out);
  EXPECT_EQ(enc.code, ErrorCode::kInvalidState);
}

TEST(PipelineTest, InboundMiddlewareOrderAndHandler) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  std::vector<std::string> log;
  ASSERT_TRUE(p.AddInbound(std::make_shared<TagMiddleware>("-1", "mw1", &log)).ok());
  ASSERT_TRUE(p.AddInbound(std::make_shared<TagMiddleware>("-2", "mw2", &log)).ok());

  std::string handled;
  p.SetHandler([&](Connection*, MessagePtr msg) {
    handled = dynamic_cast<ByteMessage*>(msg.get())->payload;
    return Error{};
  });

  const std::string frame = EncodeFrame(p, "x");
  const Error e = p.Feed(nullptr, BufferView(frame.data(), frame.size()));
  EXPECT_TRUE(e.ok());
  EXPECT_EQ(handled, "x-1-2");
  EXPECT_EQ(log, (std::vector<std::string>{"mw1:read", "mw2:read"}));
}

TEST(PipelineTest, StickyFramesAreAllDispatched) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  std::vector<std::string> handled;
  p.SetHandler([&](Connection*, MessagePtr msg) {
    handled.push_back(dynamic_cast<ByteMessage*>(msg.get())->payload);
    return Error{};
  });

  const std::string frame = EncodeFrame(p, "x");
  const std::string two = frame + frame;
  const Error e = p.Feed(nullptr, BufferView(two.data(), two.size()));
  EXPECT_TRUE(e.ok());
  EXPECT_EQ(handled, (std::vector<std::string>{"x", "x"}));
}

TEST(PipelineTest, PartialFramesAcrossFeeds) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  std::string handled;
  int calls = 0;
  p.SetHandler([&](Connection*, MessagePtr msg) {
    handled = dynamic_cast<ByteMessage*>(msg.get())->payload;
    ++calls;
    return Error{};
  });

  const std::string frame = EncodeFrame(p, "partial");
  const BufferView first(frame.data(), frame.size() - 1);
  EXPECT_TRUE(p.Feed(nullptr, first).ok());
  EXPECT_EQ(calls, 0);
  EXPECT_GT(p.buffered_bytes(), 0u);

  const BufferView last(frame.data() + frame.size() - 1, 1);
  EXPECT_TRUE(p.Feed(nullptr, last).ok());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(handled, "partial");
  EXPECT_EQ(p.buffered_bytes(), 0u);
}

TEST(PipelineTest, OutboundMiddlewareRunsInReverseOrder) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  std::vector<std::string> log;
  ASSERT_TRUE(p.AddOutbound(std::make_shared<TagMiddleware>("-A", "mwA", &log)).ok());
  ASSERT_TRUE(p.AddOutbound(std::make_shared<TagMiddleware>("-B", "mwB", &log)).ok());

  std::string out;
  const Error e = p.Encode(nullptr, std::make_unique<ByteMessage>("y"), &out);
  ASSERT_TRUE(e.ok());
  EXPECT_EQ(log, (std::vector<std::string>{"mwB:write", "mwA:write"}));

  LengthFieldCodec codec;
  auto dec = codec.NewDecoder();
  const auto r = dec->Feed(BufferView(out.data(), out.size()));
  ASSERT_EQ(r.status, Decoder::Status::kFrame);
  EXPECT_EQ(dynamic_cast<ByteMessage*>(r.message.get())->payload, "y-B-A");
}

TEST(PipelineTest, MiddlewareErrorShortCircuitsHandler) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  ASSERT_TRUE(p.AddInbound(std::make_shared<RejectMiddleware>(ErrorCode::kProtocolError)).ok());
  int handler_calls = 0;
  p.SetHandler([&](Connection*, MessagePtr) {
    ++handler_calls;
    return Error{};
  });

  const std::string frame = EncodeFrame(p, "x");
  const Error e = p.Feed(nullptr, BufferView(frame.data(), frame.size()));
  EXPECT_EQ(e.code, ErrorCode::kProtocolError);
  EXPECT_EQ(handler_calls, 0);
}

TEST(PipelineTest, HandlerErrorPropagates) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  p.SetHandler(
      [&](Connection*, MessagePtr) { return Error{ErrorCode::kEncodeError, 0, "handler failed"}; });

  const std::string frame = EncodeFrame(p, "x");
  const Error e = p.Feed(nullptr, BufferView(frame.data(), frame.size()));
  EXPECT_EQ(e.code, ErrorCode::kEncodeError);
}

TEST(PipelineTest, DecodeErrorsPropagate) {
  LengthFieldConfig cfg;  // adjustment 0, header 4
  cfg.max_frame_size = 64;
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>(cfg));
  int handler_calls = 0;
  p.SetHandler([&](Connection*, MessagePtr) {
    ++handler_calls;
    return Error{};
  });

  // 帧总长 1 < header 4 → 可恢复错误
  std::string too_small("\x00\x00\x00\x01", 4);
  EXPECT_EQ(p.Feed(nullptr, BufferView(too_small.data(), too_small.size())).code,
            ErrorCode::kDecodeError);

  // 帧总长 256 > max 64 → 致命错误
  p.Reset();
  std::string too_large("\x00\x00\x01\x00", 4);
  EXPECT_EQ(p.Feed(nullptr, BufferView(too_large.data(), too_large.size())).code,
            ErrorCode::kFrameTooLarge);
  EXPECT_EQ(handler_calls, 0);
}

TEST(PipelineTest, OnCloseNotifiesInboundThenOutbound) {
  Pipeline p;
  std::vector<std::string> log;
  ASSERT_TRUE(p.AddInbound(std::make_shared<TagMiddleware>("", "in1", &log)).ok());
  ASSERT_TRUE(p.AddInbound(std::make_shared<TagMiddleware>("", "in2", &log)).ok());
  ASSERT_TRUE(p.AddOutbound(std::make_shared<TagMiddleware>("", "out1", &log)).ok());
  p.OnClose();
  EXPECT_EQ(log, (std::vector<std::string>{"in1:close", "in2:close", "out1:close"}));
}

TEST(PipelineTest, EncodeRejectsNullMessageAndNullOut) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  std::string out;
  EXPECT_EQ(p.Encode(nullptr, nullptr, &out).code, ErrorCode::kEncodeError);
  EXPECT_EQ(p.Encode(nullptr, std::make_unique<ByteMessage>("x"), nullptr).code,
            ErrorCode::kInvalidArgument);
}

TEST(PipelineTest, AddMiddlewareRejectsNullAndEmpty) {
  Pipeline p;
  EXPECT_EQ(p.AddInbound(nullptr).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(p.AddOutbound(nullptr).error().code, ErrorCode::kInvalidArgument);
}

TEST(PipelineTest, FunctionMiddlewareWorks) {
  Pipeline p;
  p.SetCodec(std::make_unique<LengthFieldCodec>());
  auto mw = std::make_shared<FunctionMiddleware>([](MessagePtr msg, MessagePtr* out) {
    if (auto* b = dynamic_cast<ByteMessage*>(msg.get())) {
      b->payload += "!";
    }
    *out = std::move(msg);
    return Error{};
  });
  ASSERT_TRUE(p.AddInbound(mw).ok());
  std::string handled;
  p.SetHandler([&](Connection*, MessagePtr msg) {
    handled = dynamic_cast<ByteMessage*>(msg.get())->payload;
    return Error{};
  });
  const std::string frame = EncodeFrame(p, "hi");
  EXPECT_TRUE(p.Feed(nullptr, BufferView(frame.data(), frame.size())).ok());
  EXPECT_EQ(handled, "hi!");
}

}  // namespace
}  // namespace netio

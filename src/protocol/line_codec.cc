#include "netio/protocol/line_codec.h"

#include <string>

namespace netio {

namespace {

constexpr char kDelimiter = '\n';

class LineDecoder final : public Decoder {
 public:
  explicit LineDecoder(std::uint32_t max_line_size) : max_line_size_(max_line_size) {}

  Result Feed(BufferView input) override {
    if (!input.empty()) {
      pending_.append(input.data(), input.size());
    }
    const std::size_t pos = pending_.find(kDelimiter);
    if (pos == std::string::npos) {
      if (pending_.size() > max_line_size_) {
        return MakeError(Status::kFatal,
                         Error{ErrorCode::kFrameTooLarge, 0, "LineCodec: line too long"});
      }
      return Result{};  // kNeedMore
    }
    if (pos > max_line_size_) {
      return MakeError(Status::kFatal,
                       Error{ErrorCode::kFrameTooLarge, 0, "LineCodec: line too long"});
    }
    std::string payload = pending_.substr(0, pos);
    pending_.erase(0, pos + 1);
    Result r;
    r.status = Status::kFrame;
    r.message = std::make_unique<ByteMessage>(std::move(payload));
    return r;
  }

  void Reset() override { pending_.clear(); }
  std::size_t buffered_bytes() const noexcept override { return pending_.size(); }

 private:
  static Result MakeError(Status status, Error err) {
    Result r;
    r.status = status;
    r.error = err;
    return r;
  }

  std::uint32_t max_line_size_;
  std::string pending_;
};

class LineEncoder final : public Encoder {
 public:
  explicit LineEncoder(std::uint32_t max_line_size) : max_line_size_(max_line_size) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "LineCodec: null out"};
    }
    const auto* byte_msg = dynamic_cast<const ByteMessage*>(&msg);
    if (byte_msg == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "LineCodec: message is not ByteMessage"};
    }
    if (byte_msg->payload.size() > max_line_size_) {
      return Error{ErrorCode::kFrameTooLarge, 0, "LineCodec: payload too large"};
    }
    out->append(byte_msg->payload);
    out->push_back(kDelimiter);
    return Error{};
  }

 private:
  std::uint32_t max_line_size_;
};

}  // namespace

LineCodec::LineCodec(std::uint32_t max_line_size)
    : max_line_size_(max_line_size == 0 ? kDefaultMaxLineSize : max_line_size) {}

std::unique_ptr<Decoder> LineCodec::NewDecoder() const {
  return std::make_unique<LineDecoder>(max_line_size_);
}

std::unique_ptr<Encoder> LineCodec::NewEncoder() const {
  return std::make_unique<LineEncoder>(max_line_size_);
}

}  // namespace netio

#include "netio/protocol/length_field_codec.h"

#include <string>

namespace netio {

namespace {

bool ValidConfig(const LengthFieldConfig& c) noexcept {
  if (c.length_size != 1 && c.length_size != 2 && c.length_size != 4 && c.length_size != 8) {
    return false;
  }
  const std::uint64_t header = static_cast<std::uint64_t>(c.length_offset) + c.length_size;
  return header <= c.max_frame_size;
}

std::uint64_t ReadLength(const char* p, std::uint32_t size, bool big_endian) noexcept {
  std::uint64_t v = 0;
  if (big_endian) {
    for (std::uint32_t i = 0; i < size; ++i) {
      v = (v << 8) | static_cast<unsigned char>(p[i]);
    }
  } else {
    for (std::uint32_t i = 0; i < size; ++i) {
      v |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8u * i);
    }
  }
  return v;
}

void WriteLength(char* p, std::uint32_t size, bool big_endian, std::uint64_t v) noexcept {
  for (std::uint32_t i = 0; i < size; ++i) {
    const std::uint32_t shift = big_endian ? (8u * (size - 1u - i)) : (8u * i);
    p[i] = static_cast<char>((v >> shift) & 0xFFu);
  }
}

class LengthFieldDecoder final : public Decoder {
 public:
  explicit LengthFieldDecoder(const LengthFieldConfig& cfg) : cfg_(cfg) {}

  Result Feed(BufferView input) override {
    if (!ValidConfig(cfg_)) {
      return MakeError(Status::kFatal,
                       Error{ErrorCode::kInvalidArgument, 0, "LengthFieldCodec: invalid config"});
    }
    if (!input.empty()) {
      pending_.append(input.data(), input.size());
    }
    return TryParse();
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

  Result TryParse() {
    const std::size_t header = cfg_.header_size();
    if (pending_.size() < header) {
      return Result{};  // kNeedMore
    }
    const std::uint64_t raw =
        ReadLength(pending_.data() + cfg_.length_offset, cfg_.length_size, cfg_.big_endian);
    const std::int64_t frame_len =
        static_cast<std::int64_t>(raw) + static_cast<std::int64_t>(cfg_.length_adjustment);
    if (frame_len < static_cast<std::int64_t>(header)) {
      return MakeError(Status::kError,
                       Error{ErrorCode::kDecodeError, 0, "LengthFieldCodec: length too small"});
    }
    if (frame_len > static_cast<std::int64_t>(cfg_.max_frame_size)) {
      return MakeError(Status::kFatal,
                       Error{ErrorCode::kFrameTooLarge, 0, "LengthFieldCodec: frame too large"});
    }
    const std::size_t total = static_cast<std::size_t>(frame_len);
    if (pending_.size() < total) {
      return Result{};  // 半包：等待更多数据
    }
    std::string payload = pending_.substr(header, total - header);
    pending_.erase(0, total);

    Result r;
    r.status = Status::kFrame;
    r.message = std::make_unique<ByteMessage>(std::move(payload));
    return r;
  }

  LengthFieldConfig cfg_;
  std::string pending_;
};

class LengthFieldEncoder final : public Encoder {
 public:
  explicit LengthFieldEncoder(const LengthFieldConfig& cfg) : cfg_(cfg) {}

  Error Encode(const Message& msg, std::string* out) override {
    if (out == nullptr) {
      return Error{ErrorCode::kInvalidArgument, 0, "LengthFieldCodec: null out"};
    }
    const auto* byte_msg = dynamic_cast<const ByteMessage*>(&msg);
    if (byte_msg == nullptr) {
      return Error{ErrorCode::kEncodeError, 0, "LengthFieldCodec: message is not ByteMessage"};
    }
    if (!ValidConfig(cfg_)) {
      return Error{ErrorCode::kInvalidArgument, 0, "LengthFieldCodec: invalid config"};
    }
    const std::size_t header = cfg_.header_size();
    const std::uint64_t frame_len = static_cast<std::uint64_t>(header) + byte_msg->payload.size();
    if (frame_len > cfg_.max_frame_size) {
      return Error{ErrorCode::kFrameTooLarge, 0, "LengthFieldCodec: payload too large"};
    }
    const std::int64_t value =
        static_cast<std::int64_t>(frame_len) - static_cast<std::int64_t>(cfg_.length_adjustment);
    if (value < 0) {
      return Error{ErrorCode::kEncodeError, 0, "LengthFieldCodec: negative length field"};
    }
    // 先完成全部校验再追加，失败不修改 out。
    std::string header_buf(header, '\0');
    WriteLength(header_buf.data() + cfg_.length_offset, cfg_.length_size, cfg_.big_endian,
                static_cast<std::uint64_t>(value));
    out->append(header_buf);
    out->append(byte_msg->payload);
    return Error{};
  }

 private:
  LengthFieldConfig cfg_;
};

}  // namespace

bool LengthFieldConfig::valid() const noexcept {
  return ValidConfig(*this);
}

LengthFieldCodec::LengthFieldCodec() : LengthFieldCodec(LengthFieldConfig{}) {}

LengthFieldCodec::LengthFieldCodec(const LengthFieldConfig& cfg) : config_(cfg) {}

std::unique_ptr<Decoder> LengthFieldCodec::NewDecoder() const {
  return std::make_unique<LengthFieldDecoder>(config_);
}

std::unique_ptr<Encoder> LengthFieldCodec::NewEncoder() const {
  return std::make_unique<LengthFieldEncoder>(config_);
}

}  // namespace netio

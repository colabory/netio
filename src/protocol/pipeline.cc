#include "netio/protocol/pipeline.h"

#include <utility>

#include "netio/obs/metric_names.h"
#include "netio/obs/metrics.h"

namespace netio {

Pipeline::Pipeline() = default;

Pipeline::Pipeline(MetricsRegistry* metrics) : metrics_(metrics) {}

Pipeline::~Pipeline() = default;

void Pipeline::CountDecodeError(const char* reason) {
  if (metrics_ == nullptr) {
    return;
  }
  Counter* const counter =
      metrics_->RegisterCounter(metrics::kDecodeErrorsTotal, {{"reason", reason}});
  if (counter != nullptr) {
    counter->Inc();
  }
}

void Pipeline::SetCodec(std::unique_ptr<Codec> codec) {
  if (codec == nullptr) {
    codec_.reset();
    decoder_.reset();
    encoder_.reset();
    codec_name_.clear();
    return;
  }
  codec_name_.assign(codec->name());
  decoder_ = codec->NewDecoder();
  encoder_ = codec->NewEncoder();
  codec_ = std::move(codec);
}

Result<void> Pipeline::AddInbound(std::shared_ptr<Middleware> mw) {
  if (mw == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "Pipeline::AddInbound null middleware"};
  }
  if (inbound_.size() >= kMaxStages) {
    return Error{ErrorCode::kResourceExhausted, 0, "Pipeline: too many inbound stages"};
  }
  inbound_.push_back(std::move(mw));
  return Result<void>();
}

Result<void> Pipeline::AddOutbound(std::shared_ptr<Middleware> mw) {
  if (mw == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "Pipeline::AddOutbound null middleware"};
  }
  if (outbound_.size() >= kMaxStages) {
    return Error{ErrorCode::kResourceExhausted, 0, "Pipeline: too many outbound stages"};
  }
  outbound_.push_back(std::move(mw));
  return Result<void>();
}

void Pipeline::SetHandler(Handler handler) {
  handler_ = std::move(handler);
}

Error Pipeline::Feed(Connection* conn, BufferView bytes) {
  if (decoder_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "Pipeline: codec not set"};
  }
  // 第一轮喂入新字节，之后用空视图排空解码器缓冲中的剩余帧。
  BufferView input = bytes;
  for (;;) {
    auto dr = decoder_->Feed(input);
    input = BufferView{};
    switch (dr.status) {
      case Decoder::Status::kNeedMore:
        return Error{};
      case Decoder::Status::kError:
      case Decoder::Status::kFatal: {
        const bool fatal = dr.status == Decoder::Status::kFatal;
        const Error err =
            dr.error.ok() ? Error{ErrorCode::kDecodeError, 0, "Pipeline: decode error"} : dr.error;
        const char* reason = "decode_error";
        if (err.code == ErrorCode::kFrameTooLarge) {
          reason = "frame_too_large";
        } else if (fatal) {
          reason = "fatal";
        }
        CountDecodeError(reason);
        return err;
      }
      case Decoder::Status::kFrame:
        break;
    }
    // 入站中间件链
    MessagePtr current = std::move(dr.message);
    for (auto& mw : inbound_) {
      MessagePtr next;
      const Error e = mw->OnRead(std::move(current), &next);
      if (!e.ok()) {
        return e;
      }
      current = std::move(next);
    }
    if (handler_) {
      const Error e = handler_(conn, std::move(current));
      if (!e.ok()) {
        return e;
      }
    }
    // 继续排空解码器
  }
}

Error Pipeline::Encode(Connection* conn, MessagePtr msg, std::string* out) {
  (void)conn;
  if (encoder_ == nullptr) {
    return Error{ErrorCode::kInvalidState, 0, "Pipeline: codec not set"};
  }
  if (out == nullptr) {
    return Error{ErrorCode::kInvalidArgument, 0, "Pipeline::Encode null out"};
  }
  if (msg == nullptr) {
    return Error{ErrorCode::kEncodeError, 0, "Pipeline::Encode null message"};
  }
  MessagePtr current = std::move(msg);
  // 出站中间件逆序执行
  for (auto it = outbound_.rbegin(); it != outbound_.rend(); ++it) {
    MessagePtr next;
    const Error e = (*it)->OnWrite(std::move(current), &next);
    if (!e.ok()) {
      return e;
    }
    current = std::move(next);
  }
  if (current == nullptr) {
    return Error{ErrorCode::kEncodeError, 0, "Pipeline::Encode null message after middleware"};
  }
  // Encoder 契约保证失败时不修改 out，直接编码到调用方缓冲区（省去临时串与一次拷贝）。
  return encoder_->Encode(*current, out);
}

void Pipeline::OnClose() {
  for (auto& mw : inbound_) {
    mw->OnClose();
  }
  for (auto& mw : outbound_) {
    mw->OnClose();
  }
}

void Pipeline::Reset() {
  if (decoder_ != nullptr) {
    decoder_->Reset();
  }
}

std::string Pipeline::ErrorResponse(const Error& err) const {
  return decoder_ != nullptr ? decoder_->ErrorResponse(err) : std::string();
}

std::string Pipeline::CloseNotifyMessage() const {
  return codec_ != nullptr ? codec_->CloseNotifyMessage() : std::string();
}

bool Pipeline::WaitsForPeerClose() const {
  return codec_ != nullptr && codec_->WaitsForPeerClose();
}

std::size_t Pipeline::buffered_bytes() const noexcept {
  return decoder_ != nullptr ? decoder_->buffered_bytes() : 0;
}

}  // namespace netio

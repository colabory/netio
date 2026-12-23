// NetIO public API: netio/sdk/typed_codec.h (T082)
// 强类型编解码适配：TypedCodec<T> 把字节型 Codec（如 LengthFieldCodec）包装为
// TypedMessage<T> ↔ 字节载荷，处理器直接拿到业务类型。模板仅源码集成，不跨 ABI。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "netio/protocol/codec.h"

namespace netio {

// 业务消息包装：T 必须可默认构造（反序列化目标）。
template <typename T>
class TypedMessage final : public Message {
 public:
  explicit TypedMessage(T value) : value_(std::move(value)) {}
  const T& value() const noexcept { return value_; }
  T& value() noexcept { return value_; }

 private:
  T value_;
};

// 从解码后的 Message 提取 T（类型不符返回 nullptr）。
template <typename T>
const T* GetTypedValue(const Message& msg) noexcept {
  const auto* typed = dynamic_cast<const TypedMessage<T>*>(&msg);
  return typed != nullptr ? &typed->value() : nullptr;
}

template <typename T>
class TypedCodec final : public Codec {
  static_assert(std::is_default_constructible_v<T>,
                "TypedCodec<T>: T must be default constructible");

 public:
  using Serialize = std::function<std::string(const T&)>;
  using Deserialize = std::function<bool(const std::string&, T*)>;

  TypedCodec(std::unique_ptr<Codec> inner, Serialize serialize, Deserialize deserialize)
      : inner_(std::move(inner)),
        serialize_(std::move(serialize)),
        deserialize_(std::move(deserialize)) {}

  std::string_view name() const noexcept override { return inner_->name(); }

  std::unique_ptr<Decoder> NewDecoder() const override {
    return std::make_unique<TypedDecoder>(inner_->NewDecoder(), deserialize_);
  }
  std::unique_ptr<Encoder> NewEncoder() const override {
    return std::make_unique<TypedEncoder>(inner_->NewEncoder(), serialize_);
  }

 private:
  class TypedDecoder final : public Decoder {
   public:
    TypedDecoder(std::unique_ptr<Decoder> inner, Deserialize deserialize)
        : inner_(std::move(inner)), deserialize_(std::move(deserialize)) {}

    Result Feed(BufferView input) override {
      auto r = inner_->Feed(input);
      if (r.status != Status::kFrame) {
        return r;
      }
      const auto* byte_msg = dynamic_cast<ByteMessage*>(r.message.get());
      if (byte_msg == nullptr) {
        return MakeError(ErrorCode::kDecodeError,
                         "TypedCodec: inner codec did not yield ByteMessage");
      }
      T value{};
      if (!deserialize_ || !deserialize_(byte_msg->payload, &value)) {
        return MakeError(ErrorCode::kDecodeError, "TypedCodec: deserialize failed");
      }
      Result out;
      out.status = Status::kFrame;
      out.message = std::make_unique<TypedMessage<T>>(std::move(value));
      return out;
    }

    void Reset() override { inner_->Reset(); }
    std::size_t buffered_bytes() const noexcept override { return inner_->buffered_bytes(); }

   private:
    static Result MakeError(ErrorCode code, const char* detail) {
      Result r;
      r.status = Status::kError;
      r.error = Error{code, 0, detail};
      return r;
    }

    std::unique_ptr<Decoder> inner_;
    Deserialize deserialize_;
  };

  class TypedEncoder final : public Encoder {
   public:
    TypedEncoder(std::unique_ptr<Encoder> inner, Serialize serialize)
        : inner_(std::move(inner)), serialize_(std::move(serialize)) {}

    Error Encode(const Message& msg, std::string* out) override {
      const auto* typed = dynamic_cast<const TypedMessage<T>*>(&msg);
      if (typed == nullptr) {
        return Error{ErrorCode::kEncodeError, 0, "TypedCodec: wrong message type"};
      }
      if (!serialize_) {
        return Error{ErrorCode::kEncodeError, 0, "TypedCodec: no serializer"};
      }
      ByteMessage byte_msg(serialize_(typed->value()));
      return inner_->Encode(byte_msg, out);
    }

   private:
    std::unique_ptr<Encoder> inner_;
    Serialize serialize_;
  };

  std::unique_ptr<Codec> inner_;
  Serialize serialize_;
  Deserialize deserialize_;
};

}  // namespace netio

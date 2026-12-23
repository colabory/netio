#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>

#include "netio/protocol/length_field_codec.h"
#include "netio/protocol/line_codec.h"
#include "netio/protocol/protocol_registry.h"

namespace netio {
namespace {

TEST(ProtocolRegistryTest, HttpAndWebSocketAreBuiltin) {
  auto& reg = ProtocolRegistry::Instance();
  EXPECT_TRUE(reg.Contains("http"));
  EXPECT_TRUE(reg.Contains("websocket"));
  auto http = reg.Create("http");
  ASSERT_TRUE(http.ok());
  EXPECT_EQ(http.value()->name(), "http");
  auto ws = reg.Create("websocket");
  ASSERT_TRUE(ws.ok());
  EXPECT_EQ(ws.value()->name(), "websocket");
}

TEST(ProtocolRegistryTest, BuiltinsAreRegistered) {
  ProtocolRegistry& reg = ProtocolRegistry::Instance();
  EXPECT_TRUE(reg.Contains("length_field"));
  EXPECT_TRUE(reg.Contains("line"));
  EXPECT_GE(reg.size(), 2u);
}

TEST(ProtocolRegistryTest, CreateBuiltinCodecsByName) {
  ProtocolRegistry& reg = ProtocolRegistry::Instance();

  auto len = reg.Create("length_field");
  ASSERT_TRUE(len.ok());
  ASSERT_NE(len.value(), nullptr);
  EXPECT_EQ(len.value()->name(), "length_field");

  auto line = reg.Create("line");
  ASSERT_TRUE(line.ok());
  ASSERT_NE(line.value(), nullptr);
  EXPECT_EQ(line.value()->name(), "line");
}

TEST(ProtocolRegistryTest, CreateWithConfigPointer) {
  ProtocolRegistry& reg = ProtocolRegistry::Instance();
  LengthFieldConfig cfg;
  cfg.length_offset = 2;
  cfg.length_size = 2;
  const auto created = reg.Create("length_field", &cfg);
  ASSERT_TRUE(created.ok());
  const auto* lf = dynamic_cast<LengthFieldCodec*>(created.value().get());
  ASSERT_NE(lf, nullptr);
  EXPECT_EQ(lf->config().length_offset, 2u);
  EXPECT_EQ(lf->config().length_size, 2u);

  const std::uint32_t max_line = 16;
  const auto created_line = reg.Create("line", &max_line);
  ASSERT_TRUE(created_line.ok());
  const auto* lc = dynamic_cast<LineCodec*>(created_line.value().get());
  ASSERT_NE(lc, nullptr);
  EXPECT_EQ(lc->max_line_size(), 16u);
}

TEST(ProtocolRegistryTest, UnknownProtocolFails) {
  ProtocolRegistry& reg = ProtocolRegistry::Instance();
  const auto r = reg.Create("no_such_protocol");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(ProtocolRegistryTest, RegisterCustomAndDuplicateRejected) {
  ProtocolRegistry reg;  // 本地实例，避免污染单例
  const auto dup = reg.Register(
      "line", [](const void*) -> std::unique_ptr<Codec> { return std::make_unique<LineCodec>(); });
  ASSERT_FALSE(dup.ok());
  EXPECT_EQ(dup.error().code, ErrorCode::kInvalidState);

  ASSERT_TRUE(reg.Register("custom",
                           [](const void*) -> std::unique_ptr<Codec> {
                             return std::make_unique<LineCodec>(128);
                           })
                  .ok());
  EXPECT_TRUE(reg.Contains("custom"));
  const auto created = reg.Create("custom");
  ASSERT_TRUE(created.ok());
  const auto* lc = dynamic_cast<LineCodec*>(created.value().get());
  ASSERT_NE(lc, nullptr);
  EXPECT_EQ(lc->max_line_size(), 128u);
}

TEST(ProtocolRegistryTest, RegisterRejectsInvalidArgs) {
  ProtocolRegistry reg;
  const auto empty_name = reg.Register(
      "", [](const void*) -> std::unique_ptr<Codec> { return std::make_unique<LineCodec>(); });
  ASSERT_FALSE(empty_name.ok());
  EXPECT_EQ(empty_name.error().code, ErrorCode::kInvalidArgument);

  const auto null_factory = reg.Register("x", ProtocolRegistry::Factory{});
  ASSERT_FALSE(null_factory.ok());
  EXPECT_EQ(null_factory.error().code, ErrorCode::kInvalidArgument);
}

TEST(ProtocolRegistryTest, NullFactoryResultReportsPluginError) {
  ProtocolRegistry reg;
  ASSERT_TRUE(
      reg.Register("broken", [](const void*) -> std::unique_ptr<Codec> { return nullptr; }).ok());
  const auto r = reg.Create("broken");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kPluginError);
}

}  // namespace
}  // namespace netio

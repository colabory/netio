// 动态插件加载测试（仅当 -DNETIO_ENABLE_DYN_PLUGIN=ON 时构建并运行）。
#include <gtest/gtest.h>

#if defined(NETIO_ENABLE_DYN_PLUGIN) && NETIO_ENABLE_DYN_PLUGIN

#include <string>

#include "netio/plugin/plugin_registry.h"
#include "netio/protocol/protocol_registry.h"

namespace netio {
namespace {

TEST(DynamicPluginTest, LoadSharedLibraryRegistersCodecAndUnloads) {
  PluginRegistry& reg = PluginRegistry::Instance();
  reg.UnloadAll();

  const auto info = reg.LoadSharedLibrary(NETIO_TEST_DYN_PLUGIN_PATH);
  ASSERT_TRUE(info.ok()) << ToString(info.error().code);
  EXPECT_EQ(info.value().name, "test_dyn_plugin");
  EXPECT_EQ(reg.size(), 1u);

  {
    // 注意：动态插件的 Codec/Decoder/Encoder 实例必须在 UnloadAll（dlclose）之前销毁，
    // 否则其析构会调用已卸载库中的 free_state/encode 等函数指针。
    auto codec = ProtocolRegistry::Instance().Create("dyn_framed");
    ASSERT_TRUE(codec.ok());
    auto enc = codec.value()->NewEncoder();
    auto dec = codec.value()->NewDecoder();
    std::string frame;
    ASSERT_TRUE(enc->Encode(ByteMessage("dyn-payload"), &frame).ok());
    const auto r = dec->Feed(BufferView(frame.data(), frame.size()));
    ASSERT_EQ(r.status, Decoder::Status::kFrame);
    auto* out = dynamic_cast<ByteMessage*>(r.message.get());
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(out->payload, "dyn-payload");
  }

  reg.UnloadAll();
  EXPECT_EQ(reg.size(), 0u);
  EXPECT_FALSE(ProtocolRegistry::Instance().Contains("dyn_framed"));

  // 重名/再次加载仍可工作（卸载后可重载）
  const auto again = reg.LoadSharedLibrary(NETIO_TEST_DYN_PLUGIN_PATH);
  ASSERT_TRUE(again.ok());
  reg.UnloadAll();
}

}  // namespace
}  // namespace netio

#else

TEST(DynamicPluginTest, DisabledInThisBuild) {
  SUCCEED();
}

#endif

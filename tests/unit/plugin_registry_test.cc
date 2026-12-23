// T070 插件契约测试：C ABI 插件（test_plugin）加载 → 注册 codec/exporter/log sink → 使用 → 卸载。
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "contract/codec_contract.h"
#include "netio/obs/metrics.h"
#include "netio/plugin/plugin_registry.h"
#include "netio/protocol/protocol_registry.h"

namespace netio {
namespace {

// ---------------------------------------------------------------------------
// 测试插件：自定义 "test_framed" 协议（2 字节大端长度 + 载荷）
// ---------------------------------------------------------------------------

struct FramedState {
  std::string buf;
};

void* framed_new_state() {
  return new FramedState();
}
void framed_free_state(void* s) {
  delete static_cast<FramedState*>(s);
}

int framed_decode(void* s, const char* data, std::size_t len, char** out_payload,
                  std::size_t* out_len) {
  auto* st = static_cast<FramedState*>(s);
  if (data != nullptr && len > 0) {
    st->buf.append(data, len);
  }
  if (st->buf.size() < 2) {
    return 0;
  }
  const auto b0 = static_cast<unsigned char>(st->buf[0]);
  const auto b1 = static_cast<unsigned char>(st->buf[1]);
  const std::size_t n = (static_cast<std::size_t>(b0) << 8) | b1;
  if (st->buf.size() < 2 + n) {
    return 0;
  }
  char* p = static_cast<char*>(std::malloc(n == 0 ? 1 : n));
  if (p == nullptr) {
    return -1;
  }
  if (n > 0) {
    std::memcpy(p, st->buf.data() + 2, n);
  }
  *out_payload = p;
  *out_len = n;
  st->buf.erase(0, 2 + n);
  return 1;
}

char* framed_encode(void* /*state*/, const char* payload, std::size_t len, std::size_t* out_len) {
  if (len > 65535) {
    return nullptr;
  }
  const std::size_t total = 2 + len;
  char* p = static_cast<char*>(std::malloc(total));
  if (p == nullptr) {
    return nullptr;
  }
  p[0] = static_cast<char>((len >> 8) & 0xFF);
  p[1] = static_cast<char>(len & 0xFF);
  if (len > 0) {
    std::memcpy(p + 2, payload, len);
  }
  *out_len = total;
  return p;
}

const netio_codec_v1 kFramedCodec = {
    sizeof(netio_codec_v1), "test_framed", framed_new_state,
    framed_free_state,      framed_decode, framed_encode,
};

std::atomic<int> g_sink_calls{0};
void test_log_sink(int /*level*/, const char* /*msg*/, std::size_t /*len*/, void* /*ctx*/) {
  g_sink_calls.fetch_add(1);
}

std::size_t test_export_snapshot(char* buf, std::size_t cap, void* /*ctx*/) {
  static const char kText[] = "test_plugin_metric 42\n";
  const std::size_t full = sizeof(kText) - 1;
  const std::size_t w = full < cap ? full : cap;
  std::memcpy(buf, kText, w);
  return full;  // 返回完整长度：cap 不足时宿主扩容重试
}

netio_error_t plugin_init(const netio_host_api_v1* host, std::size_t host_size) {
  if (host == nullptr || host_size < sizeof(netio_host_api_v1)) {
    return NETIO_ERR_ABI_MISMATCH;
  }
  if (host->register_codec(&kFramedCodec) != NETIO_OK) {
    return NETIO_ERR_PLUGIN;
  }
  if (host->register_exporter("test_export", &test_export_snapshot, nullptr) != NETIO_OK) {
    return NETIO_ERR_PLUGIN;
  }
  if (host->register_log_sink(&test_log_sink, nullptr) != NETIO_OK) {
    return NETIO_ERR_PLUGIN;
  }
  return NETIO_OK;
}

std::atomic<bool> g_shutdown_called{false};
void plugin_shutdown() {
  g_shutdown_called.store(true);
}

netio_plugin_manifest_v1 query_manifest() {
  netio_plugin_manifest_v1 m{};
  m.struct_size = sizeof(m);
  m.abi_version = NETIO_PLUGIN_ABI_VERSION;
  m.name = "test_plugin";
  m.version = "1.0.0";
  m.vendor = "netio-tests";
  m.capabilities = NETIO_CAP_CODEC | NETIO_CAP_EXPORTER | NETIO_CAP_LOG_SINK;
  m.requires_host_api_size = sizeof(netio_host_api_v1);
  return m;
}

netio_plugin_manifest_v1 query_manifest_bad_abi() {
  netio_plugin_manifest_v1 m = query_manifest();
  m.name = "bad_abi_plugin";
  m.abi_version = 99;
  return m;
}

netio_plugin_manifest_v1 query_manifest_failing() {
  netio_plugin_manifest_v1 m = query_manifest();
  m.name = "failing_plugin";
  return m;
}

netio_error_t failing_init(const netio_host_api_v1* host, std::size_t /*host_size*/) {
  // 先成功注册 codec 再失败：宿主应回滚注册
  if (host->register_codec(&kFramedCodec) != NETIO_OK) {
    return NETIO_ERR_PLUGIN;
  }
  return NETIO_ERR_PLUGIN;
}

class PluginRegistryTest : public ::testing::Test {
 protected:
  void SetUp() override { PluginRegistry::Instance().UnloadAll(); }
  void TearDown() override { PluginRegistry::Instance().UnloadAll(); }
};

TEST_F(PluginRegistryTest, FullLifecycleLoadUseUnload) {
  PluginRegistry& reg = PluginRegistry::Instance();
  g_shutdown_called.store(false);
  g_sink_calls.store(0);

  const auto info = reg.Load(&query_manifest, &plugin_init, &plugin_shutdown);
  ASSERT_TRUE(info.ok()) << ToString(info.error().code);
  EXPECT_EQ(info.value().name, "test_plugin");
  EXPECT_EQ(info.value().version, "1.0.0");
  EXPECT_EQ(info.value().capabilities,
            static_cast<std::uint32_t>(NETIO_CAP_CODEC | NETIO_CAP_EXPORTER | NETIO_CAP_LOG_SINK));
  EXPECT_EQ(reg.size(), 1u);
  ASSERT_EQ(reg.plugins().size(), 1u);
  EXPECT_EQ(reg.plugins()[0].name, "test_plugin");

  // 插件 codec 注册到 ProtocolRegistry 并通过 Codec 通用契约
  auto codec = ProtocolRegistry::Instance().Create("test_framed");
  ASSERT_TRUE(codec.ok());
  contract::RunCodecRoundTripContract(*codec.value(), "hello-plugin");
  contract::RunCodecRoundTripContract(*codec.value(), std::string(300, 'x'));

  // 导出器
  const std::string exports = reg.CollectExports();
  EXPECT_NE(exports.find("test_plugin_metric 42"), std::string::npos);

  // 日志 sink
  reg.Log(1, "hello-plugin-log");
  EXPECT_GE(g_sink_calls.load(), 1);

  // now_ns 单调
  const netio_host_api_v1* const host = reg.host_api();
  ASSERT_NE(host, nullptr);
  const std::uint64_t a = host->now_ns();
  const std::uint64_t b = host->now_ns();
  EXPECT_LE(a, b);

  // netio_plugin_loaded 指标已接线
  EXPECT_NE(MetricsRegistry::Instance().ExportPrometheus().find("netio_plugin_loaded 1"),
            std::string::npos);

  // 卸载：shutdown 调用、协议注销、指标归零
  reg.UnloadAll();
  EXPECT_TRUE(g_shutdown_called.load());
  EXPECT_EQ(reg.size(), 0u);
  EXPECT_FALSE(ProtocolRegistry::Instance().Contains("test_framed"));
  EXPECT_NE(MetricsRegistry::Instance().ExportPrometheus().find("netio_plugin_loaded 0"),
            std::string::npos);

  // 幂等：再次 UnloadAll 无副作用
  reg.UnloadAll();
  EXPECT_EQ(reg.size(), 0u);
}

TEST_F(PluginRegistryTest, DuplicateNameRejected) {
  PluginRegistry& reg = PluginRegistry::Instance();
  ASSERT_TRUE(reg.Load(&query_manifest, &plugin_init, &plugin_shutdown).ok());
  const auto dup = reg.Load(&query_manifest, &plugin_init, &plugin_shutdown);
  ASSERT_FALSE(dup.ok());
  EXPECT_EQ(dup.error().code, ErrorCode::kInvalidState);
  EXPECT_EQ(reg.size(), 1u);
}

TEST_F(PluginRegistryTest, AbiMismatchRejected) {
  PluginRegistry& reg = PluginRegistry::Instance();
  const auto r = reg.Load(&query_manifest_bad_abi, &plugin_init, &plugin_shutdown);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kAbiMismatch);
  EXPECT_EQ(reg.size(), 0u);
}

TEST_F(PluginRegistryTest, LoadRejectsNullSymbols) {
  PluginRegistry& reg = PluginRegistry::Instance();
  const auto r = reg.Load(nullptr, &plugin_init, nullptr);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST_F(PluginRegistryTest, InitFailureReturnsPluginErrorAndRollsBackCodec) {
  PluginRegistry& reg = PluginRegistry::Instance();
  const auto r = reg.Load(&query_manifest_failing, &failing_init, nullptr);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kPluginError);
  EXPECT_EQ(reg.size(), 0u);
  // init 中已注册的 codec 被回滚
  EXPECT_FALSE(ProtocolRegistry::Instance().Contains("test_framed"));
}

TEST_F(PluginRegistryTest, DynamicLoadUnsupportedWhenDisabled) {
#if defined(NETIO_ENABLE_DYN_PLUGIN) && NETIO_ENABLE_DYN_PLUGIN
  GTEST_SKIP() << "dynamic plugin enabled in this build";
#else
  const auto r = PluginRegistry::Instance().LoadSharedLibrary("/tmp/no_such_plugin.so");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kUnsupported);
#endif
}

}  // namespace
}  // namespace netio

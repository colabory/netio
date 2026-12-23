// 自定义协议示例插件（T071）：通过 C ABI 注册 "magic_frame" 协议（4 字节魔数 + 2 字节大端长度 +
// 载荷）， 再以 NetServer::Builder().Protocol("magic_frame") 启动回显服务——核心层 0 改动。
// 用法：netio_custom_codec_plugin [--listen 0.0.0.0:9000]
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "netio/plugin/plugin_registry.h"
#include "netio/sdk/net_server.h"

using namespace netio;

namespace {

constexpr char kMagic[4] = {'N', 'I', 'O', 'F'};

struct FrameState {
  std::string buf;
};

void* frame_new_state() {
  return new FrameState();
}
void frame_free_state(void* s) {
  delete static_cast<FrameState*>(s);
}

// 追加输入；解出一帧返回 1 并写出 malloc 载荷；数据不足 0；错误 -1。
int frame_decode(void* s, const char* data, std::size_t len, char** out_payload,
                 std::size_t* out_len) {
  auto* st = static_cast<FrameState*>(s);
  if (data != nullptr && len > 0) {
    st->buf.append(data, len);
  }
  if (st->buf.size() < 6) {
    return 0;
  }
  // 魔数校验：一次性错误，避免静默错流
  if (std::memcmp(st->buf.data(), kMagic, 4) != 0) {
    return -1;
  }
  const auto len_hi = static_cast<unsigned char>(st->buf[4]);
  const auto len_lo = static_cast<unsigned char>(st->buf[5]);
  const std::size_t n = (static_cast<std::size_t>(len_hi) << 8) | len_lo;
  if (st->buf.size() < 6 + n) {
    return 0;
  }
  char* p = static_cast<char*>(std::malloc(n == 0 ? 1 : n));
  if (p == nullptr) {
    return -1;
  }
  if (n > 0) {
    std::memcpy(p, st->buf.data() + 6, n);
  }
  *out_payload = p;
  *out_len = n;
  st->buf.erase(0, 6 + n);
  return 1;
}

char* frame_encode(void* /*state*/, const char* payload, std::size_t len, std::size_t* out_len) {
  if (len > 65535) {
    return nullptr;
  }
  const std::size_t total = 6 + len;
  char* p = static_cast<char*>(std::malloc(total));
  if (p == nullptr) {
    return nullptr;
  }
  std::memcpy(p, kMagic, 4);
  p[4] = static_cast<char>((len >> 8) & 0xFF);
  p[5] = static_cast<char>(len & 0xFF);
  if (len > 0) {
    std::memcpy(p + 6, payload, len);
  }
  *out_len = total;
  return p;
}

const netio_codec_v1 kMagicCodec = {
    sizeof(netio_codec_v1), "magic_frame", frame_new_state,
    frame_free_state,       frame_decode,  frame_encode,
};

netio_error_t PluginInit(const netio_host_api_v1* host, std::size_t host_size) {
  if (host == nullptr || host_size < sizeof(netio_host_api_v1)) {
    return NETIO_ERR_ABI_MISMATCH;
  }
  return host->register_codec(&kMagicCodec);
}

netio_plugin_manifest_v1 QueryManifest() {
  netio_plugin_manifest_v1 m{};
  m.struct_size = sizeof(m);
  m.abi_version = NETIO_PLUGIN_ABI_VERSION;
  m.name = "example_custom_codec_plugin";
  m.version = "1.0.0";
  m.vendor = "netio-examples";
  m.capabilities = NETIO_CAP_CODEC;
  m.requires_host_api_size = sizeof(netio_host_api_v1);
  return m;
}

}  // namespace

int main(int argc, char** argv) {
  std::string addr = "0.0.0.0:9000";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    }
  }

  const auto loaded = PluginRegistry::Instance().Load(&QueryManifest, &PluginInit, nullptr);
  if (!loaded.ok()) {
    std::fprintf(stderr, "netio_custom_codec_plugin: plugin load failed: %.*s\n",
                 static_cast<int>(ToString(loaded.error().code).size()),
                 ToString(loaded.error().code).data());
    return 1;
  }

  // 核心层未做任何修改：仅通过协议名选择插件注册的协议
  auto server = NetServer::Builder()
                    .Listen(addr)
                    .IoThreads(2)
                    .Protocol("magic_frame")
                    .OnMessage([](Connection* conn, MessagePtr msg) -> Error {
                      auto* b = dynamic_cast<ByteMessage*>(msg.get());
                      if (b == nullptr) {
                        return Error{};
                      }
                      return SendMessage(conn, std::make_unique<ByteMessage>(b->payload));
                    })
                    .Build();
  const Result<void> started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_custom_codec_plugin: server start failed\n");
    return 1;
  }
  std::printf("netio_custom_codec_plugin: listening on %s (protocol=magic_frame)\n",
              server->listen_addr().c_str());
  std::fflush(stdout);

  server->Wait();
  PluginRegistry::Instance().UnloadAll();
  std::printf("netio_custom_codec_plugin: shutdown complete\n");
  return 0;
}

// 动态加载测试插件（T072 相关）：导出三个约定 C 符号，注册 "dyn_framed" 协议（2 字节大端长度 +
// 载荷）。
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "netio/plugin/plugin.h"

namespace {

struct State {
  std::string buf;
};

void* DynNewState() {
  return new State();
}
void DynFreeState(void* s) {
  delete static_cast<State*>(s);
}

int DynDecode(void* s, const char* data, std::size_t len, char** out_payload,
              std::size_t* out_len) {
  auto* st = static_cast<State*>(s);
  if (data != nullptr && len > 0) {
    st->buf.append(data, len);
  }
  if (st->buf.size() < 2) {
    return 0;
  }
  const auto hi = static_cast<unsigned char>(st->buf[0]);
  const auto lo = static_cast<unsigned char>(st->buf[1]);
  const std::size_t n = (static_cast<std::size_t>(hi) << 8) | lo;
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

char* DynEncode(void* /*state*/, const char* payload, std::size_t len, std::size_t* out_len) {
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

const netio_codec_v1 kDynCodec = {
    sizeof(netio_codec_v1), "dyn_framed", DynNewState, DynFreeState, DynDecode, DynEncode,
};

}  // namespace

extern "C" {

// 先声明再定义（-Wmissing-declarations）
netio_plugin_manifest_v1 netio_plugin_query_manifest(void);
netio_error_t netio_plugin_init(const netio_host_api_v1* host, std::size_t host_size);
void netio_plugin_shutdown(void);

netio_plugin_manifest_v1 netio_plugin_query_manifest(void) {
  netio_plugin_manifest_v1 m{};
  m.struct_size = sizeof(m);
  m.abi_version = NETIO_PLUGIN_ABI_VERSION;
  m.name = "test_dyn_plugin";
  m.version = "1.0.0";
  m.vendor = "netio-tests";
  m.capabilities = NETIO_CAP_CODEC;
  m.requires_host_api_size = sizeof(netio_host_api_v1);
  return m;
}

netio_error_t netio_plugin_init(const netio_host_api_v1* host, std::size_t host_size) {
  if (host == nullptr || host_size < sizeof(netio_host_api_v1)) {
    return NETIO_ERR_ABI_MISMATCH;
  }
  return host->register_codec(&kDynCodec);
}

void netio_plugin_shutdown(void) {}

}  // extern "C"

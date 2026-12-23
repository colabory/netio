// T049 RPC libFuzzer 目标：RpcRouter::Handle 与响解码/错误码解码。
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "netio/rpc/rpc_router.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace netio;
  // 进程级路由器（RpcRouter 不可拷贝/移动，使用堆对象）。
  static RpcRouter* const router = [] {
    auto* r = new RpcRouter();
    (void)r->Register("echo",
                      [](std::string_view b) -> Result<std::string> { return std::string(b); });
    return r;
  }();
  const std::string_view payload(reinterpret_cast<const char*>(data), size);
  std::string out;
  if (router->Handle(payload, &out).ok()) {
    const auto resp = DecodeRpcResponse(std::string_view(out).substr(8));
    if (resp.ok() && resp.value().status != 0) {
      (void)DecodeRpcErrorCode(resp.value().body);
    }
  }
  return 0;
}

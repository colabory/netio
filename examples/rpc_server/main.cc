// NetIO RPC 示例（T213/T215）：RpcRouter + ThreadPool 执行器 + 拦截器 + 指标 + 优雅关闭。
// 用法：netio_rpc_server [--listen 127.0.0.1:9200] [--workers 4]
// 方法：add("2,3") -> "5"；echo(body) -> body；fail() -> kInvalidArgument
// 客户端可用 NetClient + RpcClient（参考 docs/protocols.md §2.6）：
//   rpc.Call("add", "2,3", cb, std::chrono::milliseconds(3000));
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "netio/obs/metrics.h"
#include "netio/rpc/rpc_router.h"
#include "netio/runtime/thread_pool.h"
#include "netio/sdk/net_server.h"

int main(int argc, char** argv) {
  using namespace netio;

  std::string addr = "127.0.0.1:9200";
  std::size_t workers = 4;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      addr = argv[++i];
    } else if (std::strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
      workers = static_cast<std::size_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (std::strcmp(argv[i], "--help") == 0) {
      std::printf("usage: netio_rpc_server [--listen ip:port] [--workers N]\n");
      return 0;
    }
  }

  MetricsRegistry registry;
  // 在创建 ThreadPool 之前阻塞 SIGINT/SIGTERM，使 worker 线程继承阻塞掩码（信号由
  // NetServer 信号线程 sigwait 接收）；否则进程级 SIGTERM 可能直接终止进程。
  NetServer::BlockSignalMaskInCurrentThread();
  ThreadPool pool(workers == 0 ? 1 : workers, ThreadPool::kDefaultQueueCapacity, &registry);
  RpcRouterOptions opt;
  opt.executor = &pool;  // 同步 handler 在 worker 线程执行，完成后回 loop 回复（不阻塞 IO 线程）
  opt.max_inflight_per_method = 1024;
  RpcRouter router(opt, &registry);

  (void)router.Register("add", [](std::string_view body) -> Result<std::string> {
    const std::size_t comma = body.find(',');
    if (comma == std::string_view::npos) {
      return Error{ErrorCode::kInvalidArgument, 0, "expected a,b"};
    }
    const int a = std::atoi(std::string(body.substr(0, comma)).c_str());
    const int b = std::atoi(std::string(body.substr(comma + 1)).c_str());
    return std::to_string(a + b);
  });
  (void)router.Register(
      "echo", [](std::string_view body) -> Result<std::string> { return std::string(body); });
  (void)router.Register("fail", [](std::string_view) -> Result<std::string> {
    return Error{ErrorCode::kInvalidArgument, 0, "intentional failure"};
  });
  // 拦截器：拒绝空方法调用（示例）
  (void)router.AddInterceptor([](std::string_view method, std::string_view,
                                 const RpcRouter::Next& next) -> Result<std::string> {
    if (method == "fail") {
      // 短路：不执行处理器直接返回错误（客户端可还原 ErrorCode）
      return Error{ErrorCode::kUnsupported, 0, "fail is disabled by interceptor"};
    }
    return next();
  });

  auto server = NetServer::Builder()
                    .Listen(addr)
                    .IoThreads(2)
                    .MessageTimeout(std::chrono::milliseconds(5000))
                    .Protocol("length_field")
                    .On(router.AsAppHandler())
                    .Build();
  const Result<void> started = server->Start();
  if (!started.ok()) {
    std::fprintf(stderr, "netio_rpc_server: start failed\n");
    return 1;
  }
  std::printf("netio_rpc_server listening on %s (workers=%zu)\n", server->listen_addr().c_str(),
              pool.worker_count());
  std::fflush(stdout);
  server->Wait();  // SIGINT / SIGTERM 触发优雅关闭
  pool.Shutdown();  // 先排空执行器，再结束进程（保证异步回复不晚于服务端关闭）
  std::printf("netio_rpc_server: shutdown complete\n");
  return 0;
}

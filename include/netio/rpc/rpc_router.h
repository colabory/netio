// NetIO public API: netio/rpc/rpc_router.h (T205/T209/T213)
// 轻量 RPC 层：基于 LengthField 帧 + 统一 Handler（RpcRouter::AsAppHandler）+ NetClient::Request。
//
// 线协议（LengthField 帧载荷内，整数大端）：
//   NetClient::Request 自动前置 8 字节 request_id：  [id8][rpc request]
//   请求：  [u32 method_len][method][u32 body_len][body]
//   响应：  [id8][u8 status(0=ok,1=error,2=stream chunk)][u32 body_len][body]
//           status=1 时 body = [u32 error_code][detail]（兼容旧客户端：旧实现仅把 body 当文本）。
//           status=2 为非终止流分块（T2xx 流式 RPC），流以 status=0（空 body）或 status=1 结束。
// 服务端 RpcRouter 原样回带 id8，NetClient 据此关联并剥离后交给 RpcClient 解析。
//
// 设施：载荷/方法上限、全局与每方法并发上限（过载返回 kResourceExhausted）、远端 ErrorCode 透传、
// 指标 netio_rpc_calls_total{method,status} / netio_rpc_latency_seconds（T209）；
// 执行器（ThreadPool，避免慢 handler 阻塞 IO 线程 + 自动回 loop 回复）、异步注册（RegisterAsync）、
// 拦截器链（T213）。
// 边界：无 IDL/代码生成/protobuf；异步 handler 不经过拦截器；使用执行器/异步回复时须在
//       NetServer::GracefulShutdown 之前 Shutdown() 执行器（排空工作线程）。
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "netio/base/error.h"
#include "netio/net/connection.h"
#include "netio/protocol/codec.h"
#include "netio/runtime/thread_pool.h"
#include "netio/sdk/app_handler.h"
#include "netio/sdk/net_client.h"

namespace netio {

class MetricsRegistry;
class Counter;
class Histogram;

struct RpcRequest {
  std::string method;
  std::string body;
};

// 响应状态字节（T2xx 流式 RPC：2 为非终止分块，流以 0/1 结束）。
constexpr std::uint8_t kRpcStatusOk = 0;
constexpr std::uint8_t kRpcStatusError = 1;
constexpr std::uint8_t kRpcStatusStreamChunk = 2;

struct RpcResponse {
  std::uint8_t status = 0;  // 0 = ok, 1 = error, 2 = stream chunk
  std::string body;
};

struct RpcRouterOptions {
  std::size_t max_method_bytes = 128;  // 方法名上限（超出 → 响应错误 kInvalidArgument）
  std::size_t max_body_bytes = 1u << 20;  // 请求体上限（超出 → 响应错误 kFrameTooLarge）
  std::size_t max_inflight = 0;  // 全局并发执行上限；0 = 不限（超出 → kResourceExhausted）
  std::size_t max_inflight_per_method = 0;  // 每方法并发上限；0 = 不限（超出 → kResourceExhausted）
  ThreadPool* executor = nullptr;  // 同步 handler 执行器；非空时在 worker 线程执行并异步回复
};

// 静态编解码（不含 8 字节 request_id 前缀；前缀由 NetClient::Request / RpcRouter 处理）。
std::string EncodeRpcRequest(const RpcRequest& req);
Result<RpcRequest> DecodeRpcRequest(std::string_view payload);
std::string EncodeRpcResponse(std::uint8_t status, std::string_view body);
Result<RpcResponse> DecodeRpcResponse(std::string_view payload);

// 错误响应体（status=1）：[u32 error_code BE][detail 文本]。
std::string EncodeRpcErrorBody(ErrorCode code, std::string_view detail);
// 从错误响应体还原 ErrorCode；body 不足 4 字节返回 kProtocolError。
Result<ErrorCode> DecodeRpcErrorCode(std::string_view error_body);

// 流式响应写入器（T2xx）：服务端流式方法把结果拆成多个分块逐个发送（status=2），
// 最后以 Finish()（status=0）或 Fail()（status=1，带错误码）结束。
// 线程安全：可在任意线程 / 回调返回后调用；内部经连接 loop 线程 FIFO 投递，保持调用顺序。
// 生命周期：handler 必须规划 Finish/Fail（或允许在最后一个 writer 副本析构时自动以
// kInvalidState 结束，避免客户端永久悬挂）；跨线程写入者须在 NetServer::GracefulShutdown 前结束。
class RpcStreamWriter {
 public:
  RpcStreamWriter() = default;

  // 仍可写入（持有连接且未结束）。
  bool valid() const noexcept;
  // 发送一个非终止分块（空块忽略，仍返回 true）；已结束/投递失败返回 false。
  bool Send(std::string_view chunk);
  // 正常结束流（status=0，空 body）；仅首次调用生效，返回 true。
  bool Finish();
  // 以错误结束流（status=1 + [error_code][detail]）；仅首次调用生效，返回 true。
  bool Fail(ErrorCode code, std::string_view detail = {});

 private:
  friend class RpcRouter;
  struct State;
  explicit RpcStreamWriter(std::shared_ptr<State> state) : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

class RpcRouter {
 public:
  // 方法处理器：入参为请求体，返回响应体（同步）。
  using Handler = std::function<Result<std::string>(std::string_view)>;
  // 异步处理器：在调用线程（IO 线程）发起异步工作，完成后调用 reply(result)（可在任意线程）。
  using AsyncHandler =
      std::function<void(std::string_view body, std::function<void(Result<std::string>)> reply)>;
  // 流式处理器（T2xx）：通过 writer 发送多个分块并最终 Finish/Fail（可同步或跨线程）。
  using StreamHandler = std::function<void(std::string_view body, RpcStreamWriter writer)>;
  // 拦截器链（T213）：包装同步处理器执行；可短路（不调 next 直接返回）或修改结果。
  // 注册顺序 = 由外到内（先注册的最先执行）。不适用于异步处理器。
  using Next = std::function<Result<std::string>()>;
  using Interceptor = std::function<Result<std::string>(std::string_view method,
                                                        std::string_view body, const Next& next)>;

  RpcRouter();
  // metrics 非空时接线 netio_rpc_calls_total / netio_rpc_latency_seconds（须长于 RpcRouter）。
  explicit RpcRouter(RpcRouterOptions opt, MetricsRegistry* metrics = nullptr);
  RpcRouter(const RpcRouter&) = delete;
  RpcRouter& operator=(const RpcRouter&) = delete;

  const RpcRouterOptions& options() const noexcept { return opt_; }

  // 注册方法：空方法名 / 空 handler → kInvalidArgument；重复注册 → kInvalidState。
  Result<void> Register(std::string method, Handler handler);
  Result<void> RegisterAsync(std::string method, AsyncHandler handler);
  // 注册流式方法：只能经 AsAppHandler/AsFrameHandler 派发（同步 Handle 返回 kUnsupported）。
  // 并发上限/指标/拦截器：并发槽由 writer 终态释放；拦截器不适用于流式方法。
  Result<void> RegisterStream(std::string method, StreamHandler handler);
  bool Unregister(std::string_view method);
  bool Has(std::string_view method) const;
  std::size_t size() const;

  // 追加拦截器（空 → kInvalidArgument）。
  Result<void> AddInterceptor(Interceptor interceptor);

  // 同步处理一次请求载荷（含 8 字节 id 前缀）：成功时 *out_response = id8 +
  // EncodeRpcResponse(...)。 无视
  // executor，在当前线程内联执行（供单测/同步场景）；异步注册的方法返回 kUnsupported 错误响应。
  // 载荷过短/格式非法返回 kProtocolError（连接应断开）；其余错误（超限/过载/未知方法/处理器失败）
  // 以 status=1 + [error_code][detail] 响应，连接保持可用。
  Error Handle(std::string_view request_payload, std::string* out_response) const;

  // 统一 Handler 入口：NetServer::Builder().Protocol("length_field").On(router.AsAppHandler())。
  // 支持同步 handler、执行器派发（executor 非空时 worker 执行 + 回 loop 回复）与异步 handler。
  AppHandler AsAppHandler() const;
  // 兼容低层入口（OnMessage 签名），内部走与 AsAppHandler 相同的派发逻辑。
  std::function<Error(Connection*, MessagePtr)> AsFrameHandler() const;

 private:
  struct Entry {
    Handler handler;
    AsyncHandler async_handler;
    StreamHandler stream_handler;
    std::shared_ptr<std::atomic<std::size_t>> inflight;  // 每方法并发计数（Entry 拷贝共享）
    Counter* ok = nullptr;
    Counter* error = nullptr;
    Counter* overload = nullptr;
  };

  // 统一派发：解码 → 上限/路由/并发检查 → 执行（内联/执行器/异步）→ 回复（ctx.Reply /
  // ReplyAsync）。
  Error Dispatch(RequestContext& ctx, std::string_view request_payload) const;
  Result<void> RegisterEntry(std::string method, Entry entry);

  RpcRouterOptions opt_;
  MetricsRegistry* metrics_ = nullptr;
  Counter* unknown_method_ = nullptr;
  Counter* invalid_request_ = nullptr;
  Histogram* latency_ = nullptr;
  mutable std::atomic<std::size_t> inflight_{0};
  mutable std::mutex mu_;
  std::unordered_map<std::string, Entry> handlers_;
  std::vector<Interceptor> interceptors_;
};

// 强类型处理器适配（T221）：decode 把请求体还原为 Req（失败返回 Error → 错误响应），
// encode 把 Resp 序列化为响应体。序列化格式由用户提供（JSON / protobuf / 自定义均可）。
//   router.Register("add", MakeRpcHandler<AddReq, AddResp>(decode, handler, encode));
template <typename Req, typename Resp>
RpcRouter::Handler MakeRpcHandler(std::function<Result<Req>(std::string_view)> decode,
                                  std::function<Result<Resp>(const Req&)> handler,
                                  std::function<std::string(const Resp&)> encode) {
  return [decode = std::move(decode), handler = std::move(handler),
          encode = std::move(encode)](std::string_view body) -> Result<std::string> {
    const Result<Req> req = decode(body);
    if (!req.ok()) {
      return req.error();
    }
    const Result<Resp> resp = handler(req.value());
    if (!resp.ok()) {
      return resp.error();
    }
    return encode(resp.value());
  };
}

class RpcClient {
 public:
  using Callback = std::function<void(Result<std::string>)>;

  explicit RpcClient(NetClient& client);

  // 调用远端方法；响应、远端错误（还原服务端 ErrorCode）、超时、断开均恰好回调一次。
  // 未连接返回 kConnectionClosed（不调用 cb）；空回调返回 kInvalidArgument。
  Error Call(const std::string& method, const std::string& body, Callback cb,
             std::chrono::milliseconds timeout);

  // 流式调用（T2xx）：对端 RegisterStream 方法逐块返回（status=2）：
  //  - 每个分块按到达顺序回调 on_chunk(chunk)；
  //  - 流正常结束（status=0）回调 on_done(Error{}) 恰好一次；
  //  - 远端错误（status=1，还原服务端 ErrorCode；detail 同 Call 为固定静态文本）/ 超时 / 断开回调
  //  on_done(Error)
  //    恰好一次（之后不再有 on_chunk）；
  //  - 对端为普通单响应方法也兼容（无分块，on_done(Ok) 一次；错误同普通 Call）。
  // timeout 为整个流的总超时（>0 生效）；未连接返回 kConnectionClosed（不调用回调）。
  using ChunkCallback = std::function<void(std::string_view chunk)>;
  using DoneCallback = std::function<void(Error)>;
  Error CallStream(const std::string& method, const std::string& body, ChunkCallback on_chunk,
                   DoneCallback on_done, std::chrono::milliseconds timeout);

 private:
  NetClient& client_;
};

// RPC 连接池（T225）：N 个独立 NetClient 连接上的 RpcClient，按轮询分发 Call。
// 每条连接由 NetClient 自动指数退避重连（默认无限重试）；Start() 最多等待 connect_wait
// 后返回（未就绪连接后台继续重连）。Call 跳过未连接连接；全部未连接时返回 kConnectionClosed。
// 边界：请求级重试/幂等由应用负责；Start/Stop 不可与 Call 并发调用（Stop 前排空调用方线程）。
class RpcClientPool {
 public:
  struct Options {
    std::string addr;             // "ip:port"（必填）
    std::size_t connections = 4;  // 连接数（0 按 1 处理）
    std::string protocol = "length_field";
    std::chrono::milliseconds connect_wait{5000};  // Start() 等待连接就绪的上限
    // 传输工厂（可选，同 NetClient::Options::transport_factory，如 TLS）
    std::function<std::unique_ptr<Transport>(EventLoop* loop, Socket sock)> transport_factory;
    // 编解码器工厂（可选，同 NetClient::Options::codec_factory）
    std::function<std::unique_ptr<Codec>()> codec_factory;
  };

  explicit RpcClientPool(Options opt);
  ~RpcClientPool();  // Stop()
  RpcClientPool(const RpcClientPool&) = delete;
  RpcClientPool& operator=(const RpcClientPool&) = delete;

  // 创建 N 个连接并启动（非阻塞）；addr 为空返回 kInvalidArgument。
  Result<void> Start();
  // 断开所有连接并回收客户端线程。
  void Stop();

  std::size_t size() const noexcept { return rpcs_.size(); }
  std::size_t connected_count() const noexcept;

  // 轮询选择已连接的下一个连接发起调用（跳过未连接的）。空回调返回 kInvalidArgument；
  // 无可用连接返回 kConnectionClosed（不回调）。
  Error Call(const std::string& method, const std::string& body, RpcClient::Callback cb,
             std::chrono::milliseconds timeout);

 private:
  Options opt_;
  std::vector<std::unique_ptr<NetClient>> clients_;
  std::vector<std::unique_ptr<RpcClient>> rpcs_;
  std::atomic<std::size_t> next_{0};
  bool started_ = false;
};

}  // namespace netio

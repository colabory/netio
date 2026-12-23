# NetIO 协议族与统一 Handler（T201–T231）

NetIO 提供 6 类协议的接入能力：**TCP**（基础底座）、**UDP**、**TLS**（可选模块）、**HTTP/1.1**、**WebSocket（RFC6455）**、**RPC**。
所有协议共享同一应用处理器签名，业务代码不必按协议写多套回调风格。

## 1. 支持矩阵

| 协议 | 状态 | 编解码/传输入口 | 统一 Handler 入口 | 边界 |
|---|---|---|---|---|
| TCP | 内置（`length_field` / `line` / 插件/自定义 codec） | `NetServer::Builder().Protocol(...)` / `SetCodecFactory(...)` | `Builder::On(AppHandler)`、`NetClient::SetHandler(AppHandler)` | — |
| UDP | 已提供（Linux `recvmmsg` 批量接收 + `sendmmsg` 批量发送 + `MSG_TRUNC` 截断检测 + BufferPool 承载载荷） | `net/udp_endpoint.h`（低层）、`sdk/udp_server.h`（单 loop `UdpServer` / 多 loop SO_REUSEPORT `UdpServerGroup`） | `UdpServer::Start(AppHandler)`、`UdpServerGroup::Start(AppHandler)` | 无重传/拥塞控制；无 multicast/broadcast 专用 API；消息对象本身仍为一次堆分配（载荷 ≤256B 内联零分配、更大经 BufferPool） |
| TLS | 可选模块（`-DNETIO_WITH_TLS=ON`，OpenSSL 3）：SNI / ALPN / mTLS（T219）+ 证书热加载 / 会话复用（T230） | `TlsContext` + `TlsTransport` 装饰器 | `Builder::TransportFactory(...)`、`NetClient::Options::transport_factory`、`On(AppHandler)` | `SendFile` 返回 `kUnsupported`；HTTPS 客户端不内置（`HttpClient` 仅 `http://`，可自行经 TLS 工厂叠加）；示例 `examples/tls_echo` |
| HTTP/1.1 | 已提供（服务端 codec + 路由 `HttpRouter` + chunked 流式响应 + 客户端 codec + 应用级 `HttpClient` 重试/重定向 T229；HEAD 语义 T224） | `protocol/http_codec.h` → `HttpServerCodec` / `HttpClientCodec`；`sdk/http_router.h`；`sdk/http_client.h` → `HttpClient` | 服务端：`Builder::Protocol("http").On(...)`；客户端：`NetClient(Protocol "http_client")` + `SendMessage`，或同步 `HttpClient::Execute/Get/Post` | 不支持压缩/HTTP2；`HttpClient` 仅 `http://`（https 返回 `kUnsupported`）、无连接池/keep-alive 复用、每次尝试独立连接 |
| WebSocket | 已提供（RFC6455 服务端 + 客户端 codec + 子协议协商 + permessage-deflate 可选 + 完整双向 close 握手 T222/T223） | `protocol/websocket_codec.h` → `WebSocketServerCodec` / `WebSocketClientCodec` | 服务端：`Protocol("websocket")` + `MakeWebSocketHandler`；客户端：`NetClient(Protocol "websocket_client")` + `SendMessage(WsClientHandshakeRequest/WsMessage)` | permessage-deflate 需 `-DNETIO_WITH_ZLIB=ON`（核心默认零外部依赖）；不校验 Sec-WebSocket-Extensions 的其他扩展 |
| RPC | 已提供（`netio_rpc`：执行器/异步注册/拦截器/强类型适配/连接池 `RpcClientPool` T225/流式 RPC T228） | `rpc/rpc_router.h` → `RpcRouter` / `RpcClient` / `RpcClientPool` / `RpcStreamWriter` | `RpcRouter::AsAppHandler()` + `RpcClient::Call` / `CallStream`(+Pool) | 无 IDL/代码生成/protobuf（序列化由用户提供）；无压缩；连接池无请求级重试/幂等（由应用负责）；异步/流式 handler 不经过拦截器 |

HTTP/WebSocket/TLS 可自由组合：例如 `SetCodecFactory(WebSocketServerCodec)` + `TransportFactory(TLS)` 即为 WSS；`SetCodecFactory(HttpServerCodec)` + TLS 即为 HTTPS。协议名 `ctx.protocol()` 取自连接绑定 codec 的 `name()`（`"length_field"` / `"http"` / `"websocket"` / 自定义 codec 名 / `"udp"`）。

## 2. 统一 Handler 层

```cpp
#include "netio/sdk/app_handler.h"

using AppHandler = std::function<Error(RequestContext&, MessagePtr)>;
```

### `RequestContext`（一次回调期间有效）

| 方法 | 说明 |
|---|---|
| `Connection* connection()` | 面向连接协议（TCP/TLS/HTTP/WS/RPC）的连接句柄；UDP 为 `nullptr` |
| `bool has_peer()` / `const sockaddr_in& peer()` | UDP 数据报的来源地址 |
| `std::string_view protocol()` | 协议名（连接 codec 名 / `"udp"`） |
| `bool keep_alive()` | HTTP 请求是否允许保持连接（非 HTTP 恒 `true`） |
| `Error Reply(MessagePtr)` | 协议感知回复：经所属协议编码器发送（`ByteMessage` / `HttpResponseMessage` / `WsMessage`；UDP 接受 `ByteMessage` 或 `BufferMessage`，发回 `peer()`） |
| `void Close()` | 排空写队列后关闭连接（HTTP 语义一致）；UDP no-op |

框架自动处理的协议控制细节：
- **WebSocket**：`WsUpgradeMessage` 由统一层自动回复 101（`WsAcceptResponse`），业务只收到 `WsMessage`；
- **HTTP**：`Reply(HttpResponseMessage)` 自动把响应 `keep_alive` 对齐当前请求语义并写入 `Connection` 头；请求为 `Connection: close` 时回复写出后自动 `GracefulClose()`；
- **UDP**：每个数据报包装为 `BufferMessage`（`Buffer` 承载载荷：≤256B 内联零堆分配，更大经 `BufferPool`），`ctx.Reply(ByteMessage)` / `ctx.Reply(BufferMessage)` 自动发回来源地址；
- **协议错误响应**（T206/T207）：解码失败时服务端先写出协议级错误再优雅关闭——HTTP 返回 `400`/`413`/`501`，WebSocket 握手期返回 `400`/`426`（版本不支持），握手后发 Close 帧（`1002` 协议错误 / `1007` 非法 UTF-8 / `1009` 帧过大）；无该能力的协议（LengthField 等）保持直接断开；
- **半条消息超时**（T206）：`NetServer::Builder::MessageTimeout(ms)` 在解码器持有未成帧字节时计时（HTTP 慢速攻击 / WebSocket 握手或分片卡顿 / 任意协议半帧），超时以 `CloseReason::kIdleTimeout` 关闭；
- **协议名注册**（T212）：`http` / `websocket` 已注册为 `ProtocolRegistry` 内置协议，可在 Builder/配置中直接 `Protocol("http")` / `Protocol("websocket")`；
- **优雅关闭通知**（T207）：`GracefulShutdown` 时各连接先写出 `Codec::CloseNotifyMessage()`（WebSocket 为 Close `1001` going away 帧）再 `GracefulClose`。

低层入口（`OnMessage` / `SetOnMessage` / `UdpEndpoint::Start(RecvCallback)`）保持原有语义，可与统一入口二选一（`On`/`OnMessage` 后设生效）。

### 2.1 统一服务端（TCP）

```cpp
auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:9000")
    .IoThreads(2)
    .Protocol("length_field")
    .On([](netio::RequestContext& ctx, netio::MessagePtr msg) -> netio::Error {
      auto* b = dynamic_cast<netio::ByteMessage*>(msg.get());
      if (b == nullptr) return netio::Error{};
      // ctx.protocol() == "length_field"
      return ctx.Reply(std::make_unique<netio::ByteMessage>(b->payload));
    })
    .Build();
```

### 2.1b HTTP 客户端（T216）

`HttpClientCodec`（协议名 `"http_client"`）出站编码 `HttpRequestMessage`（自动 `Host`/`Content-Length`/`Connection`），入站把响应解码为 `HttpResponseMessage`（支持 Content-Length 与 chunked 响应体，忽略 1xx 中间响应，204/304 无体；无 CL/TE 的响应按空体处理）。

```cpp
netio::NetClient::Options opt;
opt.addr = "127.0.0.1:8080";
opt.protocol = "http_client";
netio::NetClient client(opt);
client.SetHandler([](netio::RequestContext&, netio::MessagePtr msg) -> netio::Error {
  if (auto* m = dynamic_cast<netio::HttpResponseMessage*>(msg.get())) {
    // m->response.status / body / headers / keep_alive
  }
  return netio::Error{};
});
client.Connect();
netio::HttpRequest req;
req.method = "POST";
req.target = "/echo";
req.body = "abc";
client.SendMessage(std::make_unique<netio::HttpRequestMessage>(std::move(req)));
```

`NetClient::SendMessage(MessagePtr)` 为通用消息发送入口（经连接 Pipeline 编码，异步语义同 `Send`）。
HEAD 语义（T224）：两端 codec 通过请求方法 FIFO 共享判定——服务端编码 HEAD 响应时保留 `Content-Length` 头但省略响应体（流式响应同样无体）；客户端解码 HEAD 响应时按无体处理（即使带 `Content-Length`），后续响应流不错位；`HttpRouter` 在未显式注册 HEAD 路由时自动回退到同路径 GET 处理器。边界：连接复用由上层负责（同步应用级客户端见 2.1c）。

### 2.1c 应用级 HTTP 客户端（T229）：重试与重定向

`sdk/http_client.h` 在 `HttpClientCodec` + `NetClient` 之上提供同步请求执行：`HttpClient::Execute/Get/Post` → `Result<HttpClientResult{response, final_url, redirects, retries, total_retries}>`。

```cpp
#include "netio/sdk/http_client.h"
netio::HttpClient::Options opt;
opt.request_timeout = std::chrono::milliseconds(3000);  // 单次尝试（连接+发送+响应）总超时
opt.max_retries = 2;            // 传输级失败重试（默认仅幂等方法：GET/HEAD/PUT/DELETE/OPTIONS）
opt.retry_non_idempotent = false;  // POST/PATCH 等需显式开启
opt.max_redirects = 5;          // 301/302/303/307/308 跟随上限（0 = 不跟随）
netio::HttpClient client(opt);
auto r = client.Get("http://127.0.0.1:8080/hello");
if (r.ok()) { /* r.value().response.status / body；r.value().final_url / redirects */ }
```

- URL：`ParseHttpUrl`（仅 `http://host[:port][/path?query]`；https 返回 `kUnsupported`，IPv6/userinfo 不支持）；`ResolveHttpUrl` 解析 Location（绝对 / 协议相对 `//host/path` / 绝对路径 / `?query` / 相对路径含 `.`/`..` 归一化）。
- 重试：仅传输级失败（连接失败 / 超时 / 连接在响应前关闭 / 发送失败）；非幂等方法默认不重试；退避 `n × retry_backoff`。
- 重定向：303 一律改 GET 并清空 body；301/302 对 POST 改 GET（浏览器惯例）；307/308 保持方法与 body；达到 `max_redirects` 或缺少 Location 时返回该 3xx 响应本身。
- 边界：同步阻塞 API（不可在 IO 线程调用）；每次尝试新建连接（无连接池/keep-alive 复用）；不支持 https（需调用方自行叠加 TLS 传输）。
- 测试：`unit.http_url`（URL/相对解析）、`it.http_client_app`（相对/绝对重定向、循环上限、303/307、GET 幂等重试、POST 默认不重试/开启可重试、超时、自定义头、URL 错误）。

### 2.2 HTTP/1.1

```cpp
#include "netio/protocol/http_codec.h"
#include "netio/sdk/app_handler.h"

auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:8080")
    .SetCodecFactory([] { return std::make_unique<netio::HttpServerCodec>(); })
    .On(netio::MakeHttpHandler([](const netio::HttpRequest& req) -> netio::Result<netio::HttpResponse> {
      if (req.method == "GET" && req.target == "/hello") {
        return netio::HttpResponse::Ok("world");
      }
      if (req.method == "POST" && req.target == "/echo") {
        auto resp = netio::HttpResponse::Ok(req.body);
        resp.SetHeader("X-Protocol", "http/1.1");  // 头键统一小写输出
        return resp;
      }
      return netio::HttpResponse::Status(404, "not found");
    }))
    .Build();
```

`HttpRequest`：`method/target/version/headers(小写键)/body/keep_alive`，`Header(name)` 大小写不敏感。
`HttpResponse`：`status/reason/headers/body/keep_alive`，`Ok()` / `Status(code, body)` / `SetHeader()`。
keep-alive 规则：HTTP/1.1 默认保持（`Connection: close` 关闭）；HTTP/1.0 默认关闭（`Connection: keep-alive` 保持）。管线化请求由 `Pipeline` 排空循环逐个交付。
请求体定界：`Content-Length` 或 `Transfer-Encoding: chunked`（支持多块、`;ext` 扩展、trailer 跳过；chunked 存在时忽略 Content-Length）；其它传输编码 → `kFatal(kUnsupported)` → 服务端回 `501` 后关闭。
解析错误 → 服务端回 `400`（畸形请求）/ `413`（头或体超限）/ `501`（不支持的传输编码）后优雅关闭；建议配合 `MessageTimeout` 防 slowloris。

### 2.2b WebSocket 客户端与子协议协商（T217）

`WebSocketClientCodec`（协议名 `"websocket_client"`，每连接实例，随机生成 16 字节 `Sec-WebSocket-Key`，可用 `Options::client_key` 固定以便测试）：

- 出站 `WsClientHandshakeRequest(host, target[, subprotocols])` → GET 升级请求；`WsMessage` → 客户端**掩码**帧（每帧掩码 = 连接随机种子 XOR 帧计数）；`CloseNotifyMessage()` = 掩码 Close 1000。
- 入站：解析 101 响应并校验 Upgrade/Connection/`Sec-WebSocket-Accept`（不匹配 → `kFatal`）；`Sec-WebSocket-Protocol` 必须是客户端提议过的值（否则握手失败）；101 被静默消费，随后数据帧直接以 `WsMessage` 交付；服务端帧被掩码 → `kFatal`；握手后错误经 `ErrorResponse` 发送掩码 Close 帧（1002/1007/1009）。
- 服务端子协议协商：`WebSocketServerCodec::Options::subprotocol` 非空且客户端 `Sec-WebSocket-Protocol` 列表包含它 → `WsUpgradeMessage::subprotocol` 携带选中值，统一层自动回复的 101 带 `Sec-WebSocket-Protocol` 头。

```cpp
netio::NetClient::Options opt;
opt.addr = "127.0.0.1:8081";
opt.protocol = "websocket_client";
opt.codec_factory = [] {
  netio::WebSocketClientCodec::Options copt;
  copt.subprotocols = {"chat.v1"};
  return std::make_unique<netio::WebSocketClientCodec>(copt);
};
netio::NetClient client(opt);
client.SetHandler([](netio::RequestContext&, netio::MessagePtr msg) -> netio::Error {
  if (auto* ws = dynamic_cast<netio::WsMessage*>(msg.get())) { /* 数据帧 / close */ }
  return netio::Error{};
});
client.Connect();
client.SendMessage(std::make_unique<netio::WsClientHandshakeRequest>(
    "127.0.0.1", "/ws", std::vector<std::string>{"chat.v1"}));
client.SendMessage(std::make_unique<netio::WsMessage>(netio::WsOpcode::kText, "hello"));
```

`NetClient::Options::codec_factory`（T217）用于提供带自定义 Options 的客户端 codec。

permessage-deflate（T222，需 `-DNETIO_WITH_ZLIB=ON`）：服务端 `Options::enable_permessage_deflate` + 客户端 `Options::enable_permessage_deflate` 双向开启且在握手时协商（响应头 `Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; client_no_context_takeover`，无上下文接管：每条消息独立 raw deflate，尾部 `00 00 FF FF` 按 RFC7697 处理）。仅数据帧参与压缩（RSV1 置位；载荷 ≥24 字节且压缩后更小才压缩；控制帧永不压缩）；分片消息在重组后整体解压。未编译 zlib 时该选项无效、不协商压缩，收到 RSV1 帧按协议错误处理。客户端若收到未提议的扩展回显 → 握手失败。

完整双向关闭握手（T223）：`MakeWebSocketHandler` 收到对端 Close 时回 Close 后关闭；服务端 `GracefulShutdown` 向各 WS 连接发送 Close `1001` 后**不再立即半关闭**，而是等待对端 Close 回复/EOF（解码器静默消费对端 Close 回复），最长等待 `Builder::CloseHandshakeTimeout(ms)`（默认 500ms，0 = 不等待），超时后强制关闭（`CloseReason::kShutdown`）。

### 2.3 WebSocket

```cpp
#include "netio/protocol/websocket_codec.h"

auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:8081")
    .SetCodecFactory([] { return std::make_unique<netio::WebSocketServerCodec>(); })
    .On(netio::MakeWebSocketHandler([](netio::RequestContext& ctx, const netio::WsMessage& ws) {
      // 握手 101、ping→pong、close→close+断开 已由框架处理；这里只处理数据帧
      return ctx.Reply(std::make_unique<netio::WsMessage>(ws.opcode, ws.payload));
    }))
    .Build();
```

`WebSocketAcceptKey(key)` 公开（RFC6455 向量：`dGhlIHNhbXBsZSBub25jZQ==` → `s3pPLMBiTxaQ9kYGzzhZRbK+xOo=`）。支持文本/二进制分片合并、控制帧 ≤125 字节校验。
校验与关闭语义（T207）：
- 握手必须携带 `Sec-WebSocket-Version: 13`，否则服务端回 `426 Upgrade Required`（带 `Sec-WebSocket-Version: 13`）并关闭；
- 文本消息（含分片合并后）与 Close 原因严格 UTF-8 校验（非法 → Close `1007`）；Close 帧载荷长度（禁止 1 字节）与状态码（仅 1000–1003、1007–1014、3000–4999）校验（非法 → Close `1002`）；
- 客户端未掩码帧、保留位非 0、未知 opcode、违规续帧 → Close `1002`；超长帧（默认 4MiB）→ Close `1009`；
- 收到对端 Close 时 `MakeWebSocketHandler` 回 Close 后关闭；服务端 `GracefulShutdown` 发送 Close `1001`。未实现“服务端先发 Close 后等待对端 Close 帧”的完整双向 close 握手。

### 2.4 UDP

```cpp
#include "netio/sdk/udp_server.h"

netio::EventLoop loop;
netio::UdpServer udp(&loop, "0.0.0.0:9100");
udp.Start([](netio::RequestContext& ctx, netio::MessagePtr msg) -> netio::Error {
  auto* b = dynamic_cast<netio::BufferMessage*>(msg.get());  // 载荷由 Buffer/BufferPool 承载
  if (b == nullptr || !ctx.has_peer()) return netio::Error{};
  const auto view = b->payload();
  return ctx.Reply(std::make_unique<netio::ByteMessage>("echo:" + std::string(view)));
});
// loop.Run() ...（Start/Stop/SendTo 须在所属 loop 线程调用）
```

低层 `UdpEndpoint`（`net/udp_endpoint.h`）提供 `Start(RecvCallback)`（裸 `BufferView`，回调期有效）、`SendTo`、`SetReusePort`、`datagrams_received()/datagrams_dropped()`；构造时传入 `MetricsRegistry*` 即接线 `netio_udp_datagrams_received_total/sent_total/dropped_total`。

批量接收（T218，Linux `recvmmsg`）：`UdpEndpoint::Options{batch_size=8, datagram_slot_size=65535}`（构造传入）在 `Start()` 时一次性预分配 `batch_size × slot_size` 的 arena 与 mmsghdr/iovec；每轮可读多条数据报；大于槽位的数据报被内核标记 `MSG_TRUNC` → 丢弃并计入 `dropped`（不触发回调）。
批量发送（T226，Linux `sendmmsg`）：`UdpEndpoint::SendBatch(peers, data, count)` 一次系统调用链发送多条数据报（每次最多 64 条分块），返回实际发送条数（发送缓冲满时可能小于 count，剩余项由调用方重试）；计入 `netio_udp_datagrams_sent_total`。

多核扩展（T208）：`UdpServerGroup` 持有自有 `EventLoopGroup`，每个 loop 一个 `SO_REUSEPORT` `UdpEndpoint`（端口 0 由首个端点确定后其余复用），内核按 4 元组哈希分发；handler 在多个 loop 线程并发执行，须线程安全。

```cpp
netio::MetricsRegistry registry;
netio::UdpServerGroup group("0.0.0.0:9100", /*io_threads=*/4, &registry);
group.Start([](netio::RequestContext& ctx, netio::MessagePtr msg) -> netio::Error {
  auto* b = dynamic_cast<netio::ByteMessage*>(msg.get());
  return b ? ctx.Reply(std::make_unique<netio::ByteMessage>("echo:" + b->payload))
           : netio::Error{};
});
// ... group.Stop() 停止并回收内部 loop 线程
```

### 2.4b HTTP 路由与流式响应（T212）

`HttpRouter`（`sdk/http_router.h`）按 method + 路径模式分发，处理器签名 `(RequestContext&, const HttpRequest&, const HttpPathParams&)`：

```cpp
netio::MetricsRegistry registry;
netio::HttpRouter router(&registry);  // 接线 netio_http_requests_total{method,status} + duration
router.Get("/users/:id", [](netio::RequestContext&, const netio::HttpRequest& req,
                            const netio::HttpPathParams& params) -> netio::Result<netio::HttpResponse> {
  const auto query = netio::ParseQueryString(req.query());   // "+"→空格、%XX 解码
  return netio::HttpResponse::Ok("user=" + params.at("id"));
});
router.Get("/stream", [](netio::RequestContext& ctx, const netio::HttpRequest&,
                         const netio::HttpPathParams&) -> netio::Result<netio::HttpResponse> {
  auto stream = ctx.MakeHttpStream();            // chunked 流式响应
  if (!stream.Begin(netio::HttpResponse::Ok())) return netio::Error{};
  stream.Write("data: 1

");
  stream.End();                                  // keep_alive=false 时排空后关闭
  return netio::HttpAlreadyReplied();            // 告知路由：已自行回复
});
auto server = netio::NetServer::Builder().Protocol("http").On(router.AsAppHandler()).Build();
```

- 模式：`:name` 捕获单段，`*`（仅末段）捕获剩余路径（键 `"*"`）；按注册顺序匹配。
- 未命中：路径命中但方法不符 → `405` + `Allow`；完全未命中 → `SetNotFound` 或默认 `404`。
- 处理器返回 `HttpResponse` 自动回复（keep-alive/关闭收尾、计入指标）；返回错误 → `500`；返回 `HttpAlreadyReplied()`（status 0）表示已用 `MakeHttpStream()` / `ReplyAsync()` 自行回复，指标 `status="stream"`。
- 流式编码消息：`HttpStreamStart`（自动 `Transfer-Encoding: chunked`，忽略 Content-Length）/ `HttpStreamChunk` / `HttpStreamEnd`（`0

`），经统一 Pipeline 编码发送，顺序由连接 loop 的 Post FIFO 保证。
- `MakeHttpHandler(fn, registry)` 同样接线 HTTP 指标；`MakeWebSocketHandler(fn, registry)` 接线 `netio_ws_messages_total{type}`。

### 2.4c 异步回复与服务端推送（T210/T211）

- `RequestContext::ReplyAsync(MessagePtr)`：可在任意线程 / 回调返回后调用（上下文按值拷贝到工作线程即可），内部投递回连接 loop 线程编码发送，HTTP keep-alive/关闭语义与 `Reply` 一致；UDP 上下文不支持（返回 false）。
- `ConnectionHandle`（`sdk/connection_handle.h`）：`RequestContext::connection_handle()` 可得的安全句柄（弱引用），支持跨线程 `Post(fn(Connection&))` / `Send(MessagePtr)` / `Close()`——WebSocket 主动推送、服务端主动下发等场景。连接关闭/销毁后 `valid()` 为 false，操作返回 false。
- 每连接业务上下文：`Connection::SetUserContext<T>() / GetUserContext<T>()`（与框架 Pipeline 槽位隔离）；推荐在 `NetServer::Builder::OnConnect([](Connection& c){ c.SetUserContext(...); })` 初始化。
- **生命周期约定**：使用 `ReplyAsync` / `ConnectionHandle` / `HttpStreamWriter` 的工作线程、线程池、定时器必须在 `NetServer::GracefulShutdown()` 之前停止或排空（例如先 `pool.Shutdown()` 再 `server->GracefulShutdown()`）。

### 2.5 TLS 接入 SDK（传输工厂）

```cpp
#include "netio/tls/tls_context.h"
#include "netio/tls/tls_transport.h"

auto server_ctx = netio::TlsContext::CreateServer({"server.crt", "server.key"}).value();

auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:8443")
    .Protocol("length_field")
    .TransportFactory([server_ctx](netio::EventLoop* loop, netio::Socket sock) -> std::unique_ptr<netio::Transport> {
      auto tcp = std::make_unique<netio::TcpTransport>(loop, std::move(sock));
      auto tls = netio::TlsTransport::Create(server_ctx, std::move(tcp), /*is_server=*/true);
      return tls.ok() ? std::move(tls.value()) : nullptr;  // nullptr = 拒绝该连接
    })
    .On(handler)
    .Build();
```

客户端对称：`NetClient::Options::transport_factory` 用 `TlsContext::CreateClient({verify_peer, ca_file})` + `TlsTransport::Create(..., /*is_server=*/false)`。传输工厂为 nullptr 时使用默认 `TcpTransport`。
- SNI / ALPN / mTLS（T219）：`TlsContext::Options` 新增 `server_name`（客户端 SNI + 证书主机名校验目标）、`alpn_protocols`（客户端提议列表 / 服务端按自身顺序选首个交集）、`require_client_cert`（服务端 mTLS：`SSL_VERIFY_PEER|FAIL_IF_NO_PEER_CERT`，CA 来自 `ca_file` 或默认路径）。握手后可查 `TlsTransport::selected_alpn()`；无交集时不协商 ALPN 继续握手。测试覆盖：ALPN 服务端偏好选择、无交集、SNI 主机名通过/失败（夹具证书 `sni_cert.pem`，SAN=`netio.test`）、mTLS 正确/不受信客户端证书。
- 证书热加载与会话复用（T230）：
  - `TlsContext::ReloadCertificates(cert_file, key_file)`：以新证书/密钥重建 `SSL_CTX` 并原子切换——新连接使用新证书，已建立/进行中的连接继续使用旧上下文（旧 `SSL_CTX` 保留至 `TlsContext` 析构）；沿用创建时的 mTLS/ALPN 等选项；加载或私钥校验失败返回错误且旧配置保持不变。
  - 会话复用：`TlsContext::Options::enable_session_reuse`（默认 true）。服务端启用会话缓存 + 会话票据（TLS1.3 默认 2 张票据，`enable_session_reuse=false` 时显式 `SSL_CTX_set_num_tickets(0)` 不发票据）；客户端按 `server_name` 缓存可复用会话（TLS1.2 握手完成即存入；TLS1.3 在 NewSessionTicket 到达时经 new-session 回调存入），下次握手自动 `SSL_set_session` 恢复。`TlsTransport::session_reused()` 查询本次是否复用；`TlsContext::cached_session_count()` 观测缓存数量。
  - 注意：`TlsTransport::Close()` 在握手完成后会尽力 `SSL_shutdown` 发送 close_notify——不发送有序关闭会使 OpenSSL 将本次 TLS1.3 会话票据标记为不可复用。
  - 测试（`unit.tls_transport`）：会话复用跨连接（第二次握手 `session_reused()==true` 且数据往返正常）、关闭开关（客户端或服务端）不复用也不缓存、证书热加载（新连接换证书、旧连接继续可用、非法加载保持旧配置）。
- SDK 工厂级 mTLS/ALPN（T231）：`it.net_server_tls` 新增用例覆盖经 `TransportFactory` 的 mTLS（服务端 `require_client_cert` + CA；有效客户端证书回显成功；不受信证书被拒绝且无回显）与 ALPN（服务端偏好 `netio-v1` 胜出并由捕获的 `TlsTransport::selected_alpn()` 验证）；示例 `examples/tls_echo/`（`netio_tls_echo_server` / `netio_tls_echo_client`，支持 `--mtls --ca`、`--alpn`、`--ca --server-name`、`--insecure`、`--cert --key`）。

### 2.6 RPC

```cpp
#include "netio/rpc/rpc_router.h"

netio::RpcRouter router;
router.Register("add", [](std::string_view body) -> netio::Result<std::string> {
  // body 为任意字节；示例 "2,3"
  const auto comma = body.find(',');
  return std::to_string(std::stoi(std::string(body.substr(0, comma))) +
                        std::stoi(std::string(body.substr(comma + 1))));
});
// 服务端：与普通 TCP 服务端完全一样，只是 On 换成 router.AsAppHandler()
auto server = netio::NetServer::Builder()
    .Listen("0.0.0.0:9200")
    .Protocol("length_field")
    .On(router.AsAppHandler())
    .Build();

// 客户端：
netio::NetClient::Options opt;
opt.addr = "127.0.0.1:9200";
netio::NetClient client(opt);
client.Connect();
netio::RpcClient rpc(client);
rpc.Call("add", "2,3",
         [](netio::Result<std::string> r) { /* r.value() == "5" */ },
         std::chrono::milliseconds(3000));
```

线协议（LengthField 帧载荷内，整数大端）：

```
请求： [id8][u32 method_len][method][u32 body_len][body]
响应： [id8][u8 status(0=ok,1=error,2=stream chunk)][u32 body_len][body]
       status=1 时 body = [u32 error_code BE][detail 文本]
       status=2 为非终止流分块；流以 status=0（空 body）或 status=1 结束（T228）
```

`id8` 由 `NetClient::Request` 自动生成，`RpcRouter` 原样回带、`NetClient` 匹配后剥离。

完善设施（T209）：
- **错误码透传**：`status=1` 的响应体固定以 4 字节 `ErrorCode` 开头（`EncodeRpcErrorBody/DecodeRpcErrorCode`）；`RpcClient` 精确还原服务端错误码（如处理器返回 `kInvalidArgument`、未知方法 `kInvalidArgument`、过载 `kResourceExhausted`）；旧式非结构化错误体回退 `kProtocolError`；
- **上限与过载**：`RpcRouterOptions{max_method_bytes=128, max_body_bytes=1MiB, max_inflight=0}`；方法/体超限与并发超限均以错误响应返回、连接保持可用（超限响应不执行处理器）；
- **指标**：`RpcRouter(options, &registry)` 接线 `netio_rpc_calls_total{method,status}`（status ∈ `ok`/`error`/`overload`；未知方法 `method="<unknown>"`）与 `netio_rpc_latency_seconds`；
- **执行器与异步注册**（T213）：`RpcRouterOptions::executor = &pool` 时，同步 handler 在 `ThreadPool` worker 线程执行、完成后自动经 `ReplyAsync` 回 loop 线程回复（不阻塞 IO 线程）；`RegisterAsync(method, [](body, reply){ ... reply(result); })` 用于自管异步流程（可在任意线程调用 reply）；`Handle()` 同步 API 无视执行器、且对仅异步注册的方法返回 `kUnsupported` 错误响应；
- **拦截器链**（T213）：`AddInterceptor([](method, body, next) -> Result<std::string>{ ... })`，注册顺序由外到内，可短路（不调 `next` 直接返回错误，客户端可还原 ErrorCode）或改写结果；不适用于异步 handler；
- **每方法并发上限**（T213）：`max_inflight_per_method`（超出返回 `kResourceExhausted`，互不影响其它方法）；
- **超时闭环**（T214）：客户端 `kTimeout` 后 `NetClient` 记住该 request id（有界 4096），晚到响应被静默丢弃，不再落入 `on_message`/`SetHandler` 推送回调；连接仍可继续使用；`RpcClient::Call` 每次恰好回调一次。
- **强类型处理器**（T221）：`MakeRpcHandler<Req, Resp>(decode, handler, encode)` —— 编解码由用户提供（JSON/protobuf/自定义），decode 失败返回处理器级错误响应（不执行 handler）。
- **连接池**（T225）：`RpcClientPool`（`Options{addr, connections=4, protocol, connect_wait, transport_factory, codec_factory}`）——管理 N 个独立 `NetClient`/`RpcClient`，`Start()` 启动并最多等待 `connect_wait`，`Call` 按轮询分发并跳过未连接连接（全部未连接返回 `kConnectionClosed`），`Stop()` 回收。每连接独立自动重连。边界：请求级重试/幂等由应用负责；`Start/Stop` 不可与 `Call` 并发；无 IDL/压缩。

### 2.6b 流式 RPC（T228）

同一请求 id 可返回多个响应帧：`status=2` 为非终止分块，最后以 `status=0`（OK，空 body）或 `status=1`（错误，带 ErrorCode）结束。

```cpp
// 服务端：RegisterStream（writer 线程安全，可在任意线程 Send/Finish/Fail；
// 若 handler 丢弃 writer 未结束，最后一个副本析构时自动以 kInvalidState 结束避免客户端悬挂）
router.RegisterStream("count", [](std::string_view body, netio::RpcStreamWriter writer) {
  for (int i = 0; i < std::stoi(std::string(body)); ++i) {
    writer.Send("chunk-" + std::to_string(i));
  }
  writer.Finish();  // 或 writer.Fail(ErrorCode::kInvalidArgument, "boom")
});

// 客户端：CallStream（on_chunk 逐块；on_done 恰好一次：Ok / 远端错误码 / 超时 / 断开）
rpc.CallStream("count", "5",
    [](std::string_view chunk) { /* 每个分块 */ },
    [](netio::Error e) { /* 终态 */ },
    std::chrono::milliseconds(3000));
```

- 底层：`Session::RequestStream/HandleResponseOrChunk` 与 `NetClient::RequestStream(msg, is_final, cb, timeout)` （终态谓词由应用提供；非终态响应保留 pending 并逐块回调；超时为整个流的总超时，块到达不重置）。
- 并发/指标：流式方法沿用 `max_inflight` / `max_inflight_per_method`，并发槽在 writer 终态释放；`netio_rpc_calls_total` / `netio_rpc_latency_seconds` 在终态记录（成功/错误）。同步 `RpcRouter::Handle` 对流式方法返回 `kUnsupported` 错误响应。
- 兼容：`RpcClient::CallStream` 也可调用普通单响应方法（无分块，`on_done(Ok)` 一次）；未知方法以 `kInvalidArgument` 结束。
- 边界：拦截器不适用于流式方法；`on_done` 错误中的 detail 文本为固定静态文本（与 `Call` 一致，`Error::detail` 不承载动态串）；跨线程写入者须在 `NetServer::GracefulShutdown` 前排空。
- 测试：`unit.session`（流式分块/终态/超时/FailAll）、`unit.rpc_router`（注册校验/Handle 不支持/状态码 2 编解码）、`it.rpc_stream`（分块顺序、远端错误流、handler 放弃 writer 自动终态、未知方法、普通方法兼容、两条并发流、总超时）。

## 3. 客户端统一入口

`NetClient::SetHandler(AppHandler)`：未被 `Request` 响应关联命中的入站消息交给统一处理器（推送、WebSocket 帧、自定义协议等），`RequestContext::Reply` 在客户端连接上同样可用。

## 4. 相关测试

| 测试套件 | 覆盖 |
|---|---|
| `unit.udp_endpoint` / `it.udp_unified` / `it.udp_group` | UdpEndpoint 收发/错误；UdpServer + AppHandler 回显 + UDP 指标；UdpServerGroup 多 loop SO_REUSEPORT |
| `it.http_router` / `it.async_reply` | 路由参数/通配/405/404/指标、chunked 流式响应、查询解析；OnConnect 用户上下文、ReplyAsync 跨线程回复、ConnectionHandle 推送（TCP + WebSocket） |
| `it.http_client` / `it.websocket_client` | NetClient 客户端 codec 端到端：HTTP GET/POST/chunked 响应/Connection: close；WS 握手+文本回显+子协议+close |
| `unit.protocol_fuzz_smoke` | HTTP/WS 客户端与服务端 codec + RPC 编解码/路由的确定性畸形流 fuzz（3000 轮 × 各解码器；缓冲上界与状态不变量断言） |
| `it.net_server_tls`（仅 `NETIO_WITH_TLS=ON`） | NetServer TLS 工厂 + On(AppHandler)；NetClient TLS 工厂 Send/Request/断开；SDK 工厂级 mTLS（有效/不受信客户端证书）与 ALPN 协商 |
| `unit.http_codec` / `it.http_server` | HTTP 解析/编码/keep-alive/管线化/chunked/错误边界/错误响应映射/查询与流式编码；端到端 keep-alive、POST 回显、Connection: close、400 响应、chunked POST、MessageTimeout 慢请求关闭 |
| `unit.websocket_codec` / `it.websocket_echo` | AcceptKey 向量、握手、掩码帧、分片、控制帧、版本 426、UTF-8 1007、close 校验/错误 Close 帧/1001 关闭通知、客户端 codec（握手/Accept 校验/掩码帧/服务端帧禁掩码/子协议协商）；端到端握手/回显/ping-pong/close/426/1007/优雅关闭 1001 |
| `unit.rpc_router` / `it.rpc` | 编解码与路由错误、上限/过载/指标/拦截器/每方法并发/异步注册校验；NetServer + NetClient + RpcClient 端到端（错误码还原、指标、执行器+异步+拦截器+晚到响应丢弃） |
| `it.rpc_stream` | 流式 RPC 端到端：分块顺序 + 终态 Ok 一次、远端错误流、writer 擅自放弃自动 kInvalidState 终态、未知方法、普通方法兼容、同连接并发两条流、总超时 |
| `unit.http_url` / `it.http_client_app` | `HttpUrl` 解析与相对解析；`HttpClient` 同步执行：相对/绝对重定向、循环上限、303→GET、307 保留 POST、幂等 GET 重试、非幂等默认不重试/开启可重试、响应超时、自定义头、URL 错误 |
| `it.unified_handler` | **同一个 AppHandler** 在 TCP / RPC（自定义 codec 名）/ HTTP / WebSocket / UDP 五条路径按 `ctx.protocol()` 应答 |

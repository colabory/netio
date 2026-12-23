// NetIO 指标名称单一来源（T060）。与 plan.md §10 清单保持一致；
// tools/gen_metrics.py 据此校验接线覆盖：每新增指标必须在此声明并在核心代码中使用。
#pragma once

#include <string_view>

namespace netio {
namespace metrics {

inline constexpr char kConnectionsCurrent[] = "netio_connections_current";
inline constexpr char kConnectionsOpenedTotal[] = "netio_connections_opened_total";
inline constexpr char kConnectionsClosedTotal[] = "netio_connections_closed_total";
inline constexpr char kBytesReadTotal[] = "netio_bytes_read_total";
inline constexpr char kBytesWrittenTotal[] = "netio_bytes_written_total";
inline constexpr char kMessagesInTotal[] = "netio_messages_in_total";
inline constexpr char kMessagesOutTotal[] = "netio_messages_out_total";
inline constexpr char kWriteQueueBytes[] = "netio_write_queue_bytes";
inline constexpr char kWriteQueueDepth[] = "netio_write_queue_depth";
inline constexpr char kBackpressureEventsTotal[] = "netio_backpressure_events_total";
inline constexpr char kSlowClientEventsTotal[] = "netio_slow_client_events_total";
inline constexpr char kLoopLatencySeconds[] = "netio_loop_latency_seconds";
inline constexpr char kLoopStallTotal[] = "netio_loop_stall_total";
inline constexpr char kTimerPending[] = "netio_timer_pending";
inline constexpr char kDecodeErrorsTotal[] = "netio_decode_errors_total";
inline constexpr char kErrorsTotal[] = "netio_errors_total";
inline constexpr char kThreadPoolQueueDepth[] = "netio_threadpool_queue_depth";
inline constexpr char kThreadPoolRejectedTotal[] = "netio_threadpool_rejected_total";
inline constexpr char kAcceptErrorsTotal[] = "netio_accept_errors_total";
inline constexpr char kMemoryBufferPoolBytes[] = "netio_memory_buffer_pool_bytes";
inline constexpr char kPluginLoaded[] = "netio_plugin_loaded";
inline constexpr char kShutdownDurationSeconds[] = "netio_shutdown_duration_seconds";
// 协议族（T206–T209）：UDP 与 RPC
inline constexpr char kUdpDatagramsReceivedTotal[] = "netio_udp_datagrams_received_total";
inline constexpr char kUdpDatagramsSentTotal[] = "netio_udp_datagrams_sent_total";
inline constexpr char kUdpDatagramsDroppedTotal[] = "netio_udp_datagrams_dropped_total";
inline constexpr char kRpcCallsTotal[] = "netio_rpc_calls_total";
inline constexpr char kRpcLatencySeconds[] = "netio_rpc_latency_seconds";
// 协议族 P1（T210–T211）：HTTP 路由/适配与 WebSocket 适配
inline constexpr char kHttpRequestsTotal[] = "netio_http_requests_total";
inline constexpr char kHttpRequestDurationSeconds[] = "netio_http_request_duration_seconds";
inline constexpr char kWsMessagesTotal[] = "netio_ws_messages_total";

// 全量清单（供导出器/校验脚本/文档使用）。
inline constexpr std::string_view kAllMetricNames[] = {
    kConnectionsCurrent,
    kConnectionsOpenedTotal,
    kConnectionsClosedTotal,
    kBytesReadTotal,
    kBytesWrittenTotal,
    kMessagesInTotal,
    kMessagesOutTotal,
    kWriteQueueBytes,
    kWriteQueueDepth,
    kBackpressureEventsTotal,
    kSlowClientEventsTotal,
    kLoopLatencySeconds,
    kLoopStallTotal,
    kTimerPending,
    kDecodeErrorsTotal,
    kErrorsTotal,
    kThreadPoolQueueDepth,
    kThreadPoolRejectedTotal,
    kAcceptErrorsTotal,
    kMemoryBufferPoolBytes,
    kPluginLoaded,
    kShutdownDurationSeconds,
    kUdpDatagramsReceivedTotal,
    kUdpDatagramsSentTotal,
    kUdpDatagramsDroppedTotal,
    kRpcCallsTotal,
    kRpcLatencySeconds,
    kHttpRequestsTotal,
    kHttpRequestDurationSeconds,
    kWsMessagesTotal,
};

}  // namespace metrics
}  // namespace netio

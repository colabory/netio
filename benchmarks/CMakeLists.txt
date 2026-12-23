add_executable(bench_echo bench_echo.cc)
target_link_libraries(bench_echo PRIVATE netio_sdk netio_options)

add_executable(bench_threadpool bench_threadpool.cc)
target_link_libraries(bench_threadpool PRIVATE netio_runtime netio_options)

add_executable(bench_timer bench_timer.cc)
target_link_libraries(bench_timer PRIVATE netio_core netio_options)

add_executable(bench_loop_pingpong bench_loop_pingpong.cc)
target_link_libraries(bench_loop_pingpong PRIVATE netio_core netio_options)

add_executable(bench_memory bench_memory.cc)
target_link_libraries(bench_memory PRIVATE netio_sdk netio_options)

add_executable(bench_metrics_overhead bench_metrics_overhead.cc)
target_link_libraries(bench_metrics_overhead PRIVATE netio_core netio_obs netio_options)

# T094 背压策略对比（WriteQueue 四策略 + Connection 级慢读者行为）
add_executable(bench_backpressure bench_backpressure.cc)
target_link_libraries(bench_backpressure PRIVATE netio_net netio_obs netio_options)

# 协议编解码吞吐（LengthField/HTTP/WebSocket/RPC + 可选 permessage-deflate）
add_executable(bench_protocol_codec bench_protocol_codec.cc)
target_link_libraries(bench_protocol_codec PRIVATE netio_protocol netio_rpc netio_options)

# UDP 吞吐（统一 Handler 回显 + SendBatch）
add_executable(bench_udp bench_udp.cc)
target_link_libraries(bench_udp PRIVATE netio_sdk netio_options)

# T091 epoll vs io_uring 后端对比（pingpong + 单 loop TCP 回显）
add_executable(bench_io_uring bench_io_uring.cc)
target_link_libraries(bench_io_uring PRIVATE netio_net netio_options)

# T095 大规模 soak：N 并发连接保持 + RSS/fd/回显延迟周期采样
add_executable(bench_soak bench_soak.cc)
target_link_libraries(bench_soak PRIVATE netio_sdk netio_protocol netio_options)

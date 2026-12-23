cmake_minimum_required(VERSION 3.24)

project(netio VERSION 1.0.0 LANGUAGES CXX
        DESCRIPTION "High-performance C++ network programming framework")

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(NETIO_BUILD_TESTS    "Build unit/integration tests" ON)
option(NETIO_BUILD_EXAMPLES "Build examples"               ON)
option(NETIO_BUILD_BENCHMARKS "Build benchmarks"           OFF)
option(NETIO_ENABLE_FUZZ    "Build libFuzzer targets"      OFF)
option(NETIO_ENABLE_DYN_PLUGIN "Enable dlopen plugin loading" OFF)
option(NETIO_WITH_FMT       "Use external fmt if available" OFF)
option(NETIO_WITH_SPDLOG    "Use external spdlog if available" OFF)
option(NETIO_ENABLE_SANITIZERS "Enable ASAN+UBSAN"         OFF)
option(NETIO_ENABLE_TSAN    "Enable TSAN"                  OFF)
option(NETIO_ENABLE_ASSERTS "Enable debug assertions"      ON)
option(NETIO_WERROR         "Treat warnings as errors"     OFF)
option(NETIO_WITH_ZLIB      "Enable WebSocket permessage-deflate via optional zlib (T222)" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# Common compile options
# ---------------------------------------------------------------------------
add_library(netio_options INTERFACE)
# 仅 BUILD_INTERFACE 生效：安装/导出后不对消费者传播告警、sanitizer 与内部宏。
target_compile_options(netio_options INTERFACE
  "$<BUILD_INTERFACE:$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Wpedantic;-Wshadow;-Wnon-virtual-dtor;-Wold-style-cast;-Wcast-align;-Wunused;-Woverloaded-virtual;-Wconversion;-Wsign-conversion;-Wmissing-declarations>>"
  "$<BUILD_INTERFACE:$<$<BOOL:${NETIO_WERROR}>:$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Werror>>>"
  "$<BUILD_INTERFACE:$<$<BOOL:${NETIO_ENABLE_SANITIZERS}>:-fsanitize=address,undefined;-fno-omit-frame-pointer>>"
  "$<BUILD_INTERFACE:$<$<BOOL:${NETIO_ENABLE_TSAN}>:-fsanitize=thread;-fno-omit-frame-pointer>>")
target_compile_definitions(netio_options INTERFACE
  "$<BUILD_INTERFACE:NETIO_ENABLE_ASSERTS=$<BOOL:${NETIO_ENABLE_ASSERTS}>>"
  "$<BUILD_INTERFACE:NETIO_ENABLE_DYN_PLUGIN=$<BOOL:${NETIO_ENABLE_DYN_PLUGIN}>>")
target_link_options(netio_options INTERFACE
  "$<BUILD_INTERFACE:$<$<BOOL:${NETIO_ENABLE_SANITIZERS}>:-fsanitize=address,undefined>>"
  "$<BUILD_INTERFACE:$<$<BOOL:${NETIO_ENABLE_TSAN}>:-fsanitize=thread>>")

# ---------------------------------------------------------------------------
# Modules (dependency direction: base <- memory <- core <- net <- protocol
# <- runtime <- obs/plugin <- sdk). Add targets as tasks progress.
# ---------------------------------------------------------------------------
add_library(netio_base STATIC
  src/base/error.cc
  src/base/clock.cc
  src/base/config.cc)
add_library(netio::base ALIAS netio_base)
target_include_directories(netio_base PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
# netio_options 仅作为构建期选项（告警/sanitizer/断言定义），PRIVATE 链接避免向安装包消费者传播。
target_link_libraries(netio_base PRIVATE netio_options)

add_library(netio_memory STATIC
  src/memory/buffer_view.cc
  src/memory/buffer_pool.cc
  src/memory/buffer.cc)
add_library(netio::memory ALIAS netio_memory)
target_link_libraries(netio_memory PUBLIC netio_base netio_obs PRIVATE netio_options)

add_library(netio_core STATIC
  src/core/timer.cc
  src/core/timer_wheel.cc)
if(UNIX)
  target_sources(netio_core PRIVATE
    src/core/epoll_poller.cc
    src/core/io_uring_poller.cc
    src/core/channel.cc
    src/core/event_loop.cc
    src/core/event_loop_group.cc)
endif()
add_library(netio::core ALIAS netio_core)
target_link_libraries(netio_core PUBLIC netio_base netio_obs PRIVATE netio_options)

add_library(netio_obs STATIC
  src/obs/metrics.cc
  src/obs/logger.cc
  src/obs/trace.cc)
add_library(netio::obs ALIAS netio_obs)
target_link_libraries(netio_obs PUBLIC netio_base PRIVATE netio_options)

add_library(netio_protocol STATIC
  src/protocol/length_field_codec.cc
  src/protocol/line_codec.cc
  src/protocol/http_codec.cc
  src/protocol/websocket_codec.cc
  src/protocol/protocol_registry.cc
  src/protocol/pipeline.cc
  src/protocol/session.cc)
add_library(netio::protocol ALIAS netio_protocol)
target_link_libraries(netio_protocol PUBLIC netio_base netio_memory netio_core PRIVATE netio_options)
if(NETIO_WITH_ZLIB)
  find_package(ZLIB REQUIRED)
  target_link_libraries(netio_protocol PUBLIC ZLIB::ZLIB)
  target_compile_definitions(netio_protocol PUBLIC NETIO_HAVE_ZLIB=1)
endif()

add_library(netio_runtime STATIC
  src/runtime/thread_pool.cc
  src/runtime/strand.cc
  src/runtime/middleware.cc)
add_library(netio::runtime ALIAS netio_runtime)
target_link_libraries(netio_runtime PUBLIC netio_base netio_core netio_obs netio_protocol PRIVATE netio_options)

add_library(netio_plugin STATIC
  src/plugin/plugin_registry.cc)
add_library(netio::plugin ALIAS netio_plugin)
target_link_libraries(netio_plugin PUBLIC netio_base netio_protocol netio_obs PRIVATE netio_options)

if(UNIX)
  add_library(netio_net STATIC
    src/net/socket.cc
    src/net/tcp_transport.cc
    src/net/acceptor.cc
    src/net/connector.cc
    src/net/write_queue.cc
    src/net/connection.cc
    src/net/udp_endpoint.cc)
  add_library(netio::net ALIAS netio_net)
  target_link_libraries(netio_net PUBLIC netio_base netio_memory netio_core PRIVATE netio_options)

  add_library(netio_sdk STATIC
    src/sdk/net_server.cc
    src/sdk/net_client.cc
    src/sdk/metrics_endpoint.cc
    src/sdk/app_handler.cc
    src/sdk/udp_server.cc
    src/sdk/connection_handle.cc
    src/sdk/http_router.cc
    src/sdk/http_client.cc)
  add_library(netio::sdk ALIAS netio_sdk)
  target_link_libraries(netio_sdk PUBLIC
    netio_base netio_memory netio_core netio_obs netio_protocol netio_runtime netio_net netio_plugin
    PRIVATE netio_options)

  add_library(netio_rpc STATIC
    src/rpc/rpc_router.cc)
  add_library(netio::rpc ALIAS netio_rpc)
  target_link_libraries(netio_rpc PUBLIC netio_base netio_net netio_protocol netio_sdk PRIVATE netio_options)
endif()

# Aggregate target for consumers.
add_library(netio INTERFACE)
add_library(netio::netio ALIAS netio)
target_link_libraries(netio INTERFACE netio_base netio_memory netio_core netio_obs netio_protocol netio_runtime netio_plugin)
if(UNIX)
  target_link_libraries(netio INTERFACE netio_net netio_sdk netio_rpc)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(NETIO_BUILD_TESTS)
  include(CTest)
  find_package(GTest QUIET)
  if(NOT GTest_FOUND)
    include(FetchContent)
    set(NETIO_GTEST_GIT_URL "https://github.com/google/googletest.git"
        CACHE STRING "Git URL for googletest (override for mirrors)")
    FetchContent_Declare(googletest
      GIT_REPOSITORY ${NETIO_GTEST_GIT_URL}
      GIT_TAG v1.14.0
      GIT_SHALLOW TRUE)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    set(NETIO_GTEST_LIBS GTest::gtest_main GTest::gtest)
  else()
    set(NETIO_GTEST_LIBS GTest::gtest_main GTest::gtest)
  endif()

  function(netio_add_unit_test test_name exe_name source)
    add_executable(${exe_name} ${source})
    target_link_libraries(${exe_name} PRIVATE ${ARGN} ${NETIO_GTEST_LIBS} netio_options)
    add_test(NAME ${test_name} COMMAND ${exe_name})
  endfunction()

  netio_add_unit_test(unit.error        netio_error_test        tests/unit/error_test.cc        netio_base)
  netio_add_unit_test(unit.buffer_view  netio_buffer_view_test  tests/unit/buffer_view_test.cc  netio_memory)
  netio_add_unit_test(unit.buffer_pool  netio_buffer_pool_test  tests/unit/buffer_pool_test.cc  netio_memory)
  netio_add_unit_test(unit.buffer       netio_buffer_test       tests/unit/buffer_test.cc       netio_memory)
  netio_add_unit_test(unit.object_pool  netio_object_pool_test  tests/unit/object_pool_test.cc  netio_memory)
  netio_add_unit_test(unit.clock        netio_clock_test        tests/unit/clock_test.cc        netio_base)
  netio_add_unit_test(unit.timer        netio_timer_test        tests/unit/timer_test.cc        netio_core)
  target_include_directories(netio_timer_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  # T022 分层时间轮：与 TimerScheduler 共用定时器契约（tests/contract/timer_contract.h）
  netio_add_unit_test(unit.timer_wheel netio_timer_wheel_test tests/unit/timer_wheel_test.cc netio_core)
  target_include_directories(netio_timer_wheel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)

  add_executable(netio_mock_poller_test tests/unit/mock_poller_test.cc)
  target_include_directories(netio_mock_poller_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
  target_link_libraries(netio_mock_poller_test PRIVATE netio_core ${NETIO_GTEST_LIBS} netio_options)
  add_test(NAME unit.mock_poller COMMAND netio_mock_poller_test)

  if(UNIX)
    netio_add_unit_test(unit.socket     netio_socket_test       tests/unit/socket_test.cc       netio_net)
    netio_add_unit_test(unit.channel    netio_channel_test      tests/unit/channel_test.cc      netio_core)
    netio_add_unit_test(unit.event_loop netio_event_loop_test   tests/unit/event_loop_test.cc   netio_core)
    target_include_directories(netio_channel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
    target_include_directories(netio_event_loop_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    netio_add_unit_test(unit.epoll_poller netio_epoll_poller_test tests/unit/epoll_poller_test.cc netio_core)
    target_include_directories(netio_epoll_poller_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)

    # T091 io_uring 就绪复用后端（可选后端，默认关闭；与 epoll 共用 Poller 契约测试矩阵）
    netio_add_unit_test(unit.io_uring_poller netio_io_uring_poller_test
      tests/unit/io_uring_poller_test.cc netio_core)
    target_include_directories(netio_io_uring_poller_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)

    netio_add_unit_test(unit.event_loop_group netio_event_loop_group_test tests/unit/event_loop_group_test.cc netio_core)

    netio_add_unit_test(unit.tcp_transport netio_tcp_transport_test tests/unit/tcp_transport_test.cc netio_net)
    target_include_directories(netio_tcp_transport_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    netio_add_unit_test(unit.acceptor  netio_acceptor_test  tests/unit/acceptor_test.cc  netio_net)

    netio_add_unit_test(unit.connector netio_connector_test tests/unit/connector_test.cc netio_net)

    netio_add_unit_test(unit.write_queue netio_write_queue_test tests/unit/write_queue_test.cc netio_net)

    # T050 剩余 / T094 配套：热路径零分配断言（全局 operator new 计数）
    netio_add_unit_test(unit.hot_path_alloc netio_hot_path_alloc_test tests/unit/hot_path_alloc_test.cc
      netio_net netio_obs netio_memory)

    # T2xx：BufferMessage（BufferPool 承载载荷）单元测试
    netio_add_unit_test(unit.buffer_message netio_buffer_message_test tests/unit/buffer_message_test.cc
      netio_protocol)

    netio_add_unit_test(unit.connection netio_connection_test tests/unit/connection_test.cc netio_net)
    target_include_directories(netio_connection_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
  endif()

  netio_add_unit_test(unit.metrics      netio_metrics_test      tests/unit/metrics_test.cc      netio_obs)

  netio_add_unit_test(unit.length_field_codec netio_length_field_codec_test tests/unit/length_field_codec_test.cc netio_protocol)
  target_include_directories(netio_length_field_codec_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  netio_add_unit_test(unit.line_codec netio_line_codec_test tests/unit/line_codec_test.cc netio_protocol)
  target_include_directories(netio_line_codec_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  netio_add_unit_test(unit.protocol_registry netio_protocol_registry_test tests/unit/protocol_registry_test.cc netio_protocol)
  netio_add_unit_test(unit.pipeline netio_pipeline_test tests/unit/pipeline_test.cc netio_protocol)
  netio_add_unit_test(unit.codec_fuzz_smoke netio_codec_fuzz_smoke_test tests/unit/codec_fuzz_smoke_test.cc netio_protocol)

  if(UNIX)
    netio_add_unit_test(it.echo netio_echo_integration_test tests/integration/echo_test.cc netio_net)
    netio_add_unit_test(it.pipeline_echo netio_pipeline_echo_test tests/integration/pipeline_echo_test.cc netio_net netio_protocol)
    netio_add_unit_test(it.graceful_shutdown netio_graceful_shutdown_test tests/integration/graceful_shutdown_test.cc netio_net)
    netio_add_unit_test(fault.slow_client netio_slow_client_test tests/fault/slow_client_test.cc netio_net)
    netio_add_unit_test(fault.connection_storm netio_connection_storm_test tests/fault/connection_storm_test.cc netio_sdk)
    netio_add_unit_test(soak.lifecycle netio_soak_test tests/soak/soak_test.cc netio_sdk)
    netio_add_unit_test(unit.session netio_session_test tests/unit/session_test.cc netio_protocol)
    target_include_directories(netio_session_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    netio_add_unit_test(unit.thread_pool netio_thread_pool_test tests/unit/thread_pool_test.cc netio_runtime)
    netio_add_unit_test(unit.strand netio_strand_test tests/unit/strand_test.cc netio_runtime)
    target_include_directories(netio_strand_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    netio_add_unit_test(it.thread_model netio_thread_model_test tests/integration/thread_model_test.cc netio_net)
    target_include_directories(netio_thread_model_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    netio_add_unit_test(unit.metrics_wiring netio_metrics_wiring_test tests/unit/metrics_wiring_test.cc netio_net netio_runtime netio_obs)
    target_include_directories(netio_metrics_wiring_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)

    # C++20 协程适配层（T075/T076）：独立 C++20 目标
    add_executable(netio_coroutine_test tests/unit/coroutine_test.cc)
    target_compile_features(netio_coroutine_test PRIVATE cxx_std_20)
    target_link_libraries(netio_coroutine_test PRIVATE netio_core netio_protocol ${NETIO_GTEST_LIBS} netio_options)
    target_include_directories(netio_coroutine_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
    add_test(NAME unit.coroutine COMMAND netio_coroutine_test)

    netio_add_unit_test(it.net_server netio_net_server_test tests/integration/net_server_test.cc netio_sdk)
    netio_add_unit_test(it.net_client netio_net_client_test tests/integration/net_client_test.cc netio_sdk)

    netio_add_unit_test(unit.plugin_registry netio_plugin_registry_test tests/unit/plugin_registry_test.cc netio_plugin)
    target_include_directories(netio_plugin_registry_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)

    add_executable(netio_dynamic_plugin_test tests/unit/dynamic_plugin_test.cc)
    target_link_libraries(netio_dynamic_plugin_test PRIVATE netio_plugin ${NETIO_GTEST_LIBS} netio_options)
    if(NETIO_ENABLE_DYN_PLUGIN)
      add_subdirectory(tests/dyn_plugin)
      add_dependencies(netio_dynamic_plugin_test netio_test_dyn_plugin)
      target_compile_definitions(netio_dynamic_plugin_test PRIVATE
        NETIO_TEST_DYN_PLUGIN_PATH="$<TARGET_FILE:netio_test_dyn_plugin>")
    endif()
    add_test(NAME unit.dynamic_plugin COMMAND netio_dynamic_plugin_test)

    netio_add_unit_test(it.metrics_endpoint netio_metrics_endpoint_test tests/integration/metrics_endpoint_test.cc netio_sdk)

    netio_add_unit_test(it.client_server netio_client_server_test tests/integration/client_server_test.cc netio_sdk)

    # 协议族补全（T201–T205）：UDP / HTTP/1.1 / WebSocket / RPC + 统一 Handler
    netio_add_unit_test(unit.udp_endpoint netio_udp_endpoint_test tests/unit/udp_endpoint_test.cc netio_net)
    netio_add_unit_test(unit.http_codec netio_http_codec_test tests/unit/http_codec_test.cc netio_protocol)
    netio_add_unit_test(unit.websocket_codec netio_websocket_codec_test tests/unit/websocket_codec_test.cc netio_protocol)
    netio_add_unit_test(unit.rpc_router netio_rpc_router_test tests/unit/rpc_router_test.cc netio_rpc)
    netio_add_unit_test(it.http_server netio_http_server_test tests/integration/http_server_test.cc netio_sdk)
    netio_add_unit_test(it.websocket_echo netio_websocket_echo_test tests/integration/websocket_echo_test.cc netio_sdk)
    netio_add_unit_test(it.rpc netio_rpc_test tests/integration/rpc_test.cc netio_rpc)
    netio_add_unit_test(it.rpc_stream netio_rpc_stream_test tests/integration/rpc_stream_test.cc netio_rpc)
    netio_add_unit_test(it.udp_unified netio_udp_unified_test tests/integration/udp_unified_test.cc netio_sdk)
    netio_add_unit_test(it.udp_group netio_udp_group_test tests/integration/udp_group_test.cc netio_sdk)
    netio_add_unit_test(it.unified_handler netio_unified_handler_test tests/integration/unified_handler_test.cc netio_sdk)

    # 协议族 P1（T210–T214）：HTTP 路由/流式、异步回复/连接上下文、RPC 执行器/拦截器
    netio_add_unit_test(it.http_router netio_http_router_test tests/integration/http_router_test.cc netio_sdk)
    netio_add_unit_test(it.async_reply netio_async_reply_test tests/integration/async_reply_test.cc netio_sdk)

    # 协议族 P2（T216–T220）：HTTP 客户端 / WebSocket 客户端 / 畸形流 fuzz
    netio_add_unit_test(it.http_client netio_http_client_test tests/integration/http_client_test.cc netio_sdk)
    netio_add_unit_test(unit.http_url netio_http_url_test tests/unit/http_url_test.cc netio_sdk)
    netio_add_unit_test(it.http_client_app netio_http_client_app_test tests/integration/http_client_app_test.cc netio_sdk)
    netio_add_unit_test(it.websocket_client netio_websocket_client_test tests/integration/websocket_client_test.cc netio_sdk)
    netio_add_unit_test(unit.protocol_fuzz_smoke netio_protocol_fuzz_smoke_test tests/unit/protocol_fuzz_smoke_test.cc netio_protocol netio_rpc)
  endif()

  netio_add_unit_test(unit.trace netio_trace_test tests/unit/trace_test.cc netio_obs)

  netio_add_unit_test(unit.async_logger netio_async_logger_test tests/unit/async_logger_test.cc netio_obs)
  netio_add_unit_test(unit.config       netio_config_test       tests/unit/config_test.cc       netio_base)

  if(UNIX)
    netio_add_unit_test(unit.middleware netio_middleware_test tests/unit/middleware_test.cc netio_runtime)
  endif()
  netio_add_unit_test(unit.typed_codec netio_typed_codec_test tests/unit/typed_codec_test.cc netio_protocol)
endif()

# ---------------------------------------------------------------------------
# Examples (added as tasks progress)
# ---------------------------------------------------------------------------
if(NETIO_BUILD_EXAMPLES)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/echo/CMakeLists.txt)
    add_subdirectory(examples/echo)
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/prometheus_exporter/CMakeLists.txt)
    add_subdirectory(examples/prometheus_exporter)
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/production_template/CMakeLists.txt)
    add_subdirectory(examples/production_template)
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/custom_codec_plugin/CMakeLists.txt)
    add_subdirectory(examples/custom_codec_plugin)
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/http_server/CMakeLists.txt)
    add_subdirectory(examples/http_server)
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/rpc_server/CMakeLists.txt)
    add_subdirectory(examples/rpc_server)
  endif()
endif()

# ---------------------------------------------------------------------------
# Benchmarks / fuzz (placeholders wired as tasks progress)
# ---------------------------------------------------------------------------
if(NETIO_BUILD_BENCHMARKS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/CMakeLists.txt)
  add_subdirectory(benchmarks)
endif()
if(NETIO_ENABLE_FUZZ AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/CMakeLists.txt)
  add_subdirectory(tests/fuzz)
endif()

# ---------------------------------------------------------------------------
# ABI / semver (ADR-0007)
# ---------------------------------------------------------------------------
set(NETIO_ABI_VERSION 1)

# ---------------------------------------------------------------------------
# Optional TLS decorator module (T104)：OpenSSL 依赖仅在本可选目标内（核心零依赖不变）
# ---------------------------------------------------------------------------
option(NETIO_WITH_TLS "Build optional TLS transport decorator (requires OpenSSL)" OFF)
if(NETIO_WITH_TLS AND UNIX)
  find_package(OpenSSL REQUIRED)
  add_library(netio_tls STATIC
    src/tls/tls_context.cc
    src/tls/tls_transport.cc)
  add_library(netio::tls ALIAS netio_tls)
  target_link_libraries(netio_tls PUBLIC netio_net
    PRIVATE netio_options OpenSSL::SSL OpenSSL::Crypto)
  target_link_libraries(netio INTERFACE netio_tls)
  if(NETIO_BUILD_TESTS)
    add_executable(netio_tls_transport_test tests/unit/tls_transport_test.cc)
    target_link_libraries(netio_tls_transport_test PRIVATE
      netio_tls netio_protocol ${NETIO_GTEST_LIBS} netio_options)
    target_include_directories(netio_tls_transport_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
    target_compile_definitions(netio_tls_transport_test PRIVATE
      NETIO_TEST_TLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/support/tls")
    add_test(NAME unit.tls_transport COMMAND netio_tls_transport_test)

    add_executable(netio_net_server_tls_test tests/integration/net_server_tls_test.cc)
    target_link_libraries(netio_net_server_tls_test PRIVATE
      netio_tls netio_sdk ${NETIO_GTEST_LIBS} netio_options)
    target_compile_definitions(netio_net_server_tls_test PRIVATE
      NETIO_TEST_TLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/support/tls")
    add_test(NAME it.net_server_tls COMMAND netio_net_server_tls_test)
  endif()
  if(NETIO_BUILD_BENCHMARKS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_tls.cc)
    add_executable(bench_tls benchmarks/bench_tls.cc)
    target_link_libraries(bench_tls PRIVATE netio_tls netio_protocol netio_options)
    target_compile_definitions(bench_tls PRIVATE
      NETIO_BENCH_TLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/support/tls")
  endif()
  if(NETIO_BUILD_EXAMPLES AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/tls_echo/CMakeLists.txt)
    add_subdirectory(examples/tls_echo)
  endif()
endif()

# ---------------------------------------------------------------------------
# Install / CMake package export (T109)
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# INTERFACE 目标（netio_options / netio 聚合）仅导出，不安装产物。
install(TARGETS netio_options netio EXPORT netioTargets)

set(NETIO_INSTALL_TARGETS
  netio_base netio_memory netio_core netio_obs netio_protocol netio_runtime
  netio_plugin)
if(UNIX)
  list(APPEND NETIO_INSTALL_TARGETS netio_net netio_sdk netio_rpc)
endif()
if(TARGET netio_tls)
  list(APPEND NETIO_INSTALL_TARGETS netio_tls)
endif()

install(TARGETS ${NETIO_INSTALL_TARGETS}
  EXPORT netioTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(DIRECTORY include/netio DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE ${CMAKE_CURRENT_SOURCE_DIR}/NOTICE
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/netio)

install(EXPORT netioTargets
  FILE netioTargets.cmake
  NAMESPACE netio::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/netio)

configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/netioConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/netioConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/netio)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/netioConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/netioConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/netioConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/netio)

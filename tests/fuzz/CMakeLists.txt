# libFuzzer 目标（T049）：仅 Clang + -DNETIO_ENABLE_FUZZ=ON 时构建（fuzz 预设）。
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "NETIO_ENABLE_FUZZ=ON requires Clang (libFuzzer): use the fuzz preset or -DCMAKE_CXX_COMPILER=clang++")
endif()

foreach(netio_fuzz_target http websocket rpc)
  add_executable(fuzz_${netio_fuzz_target} fuzz_${netio_fuzz_target}.cc)
  target_link_libraries(fuzz_${netio_fuzz_target} PRIVATE netio_protocol netio_rpc netio_options)
  target_link_options(fuzz_${netio_fuzz_target} PRIVATE -fsanitize=fuzzer)
endforeach()

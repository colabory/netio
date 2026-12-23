if(TARGET netio_rpc)
  add_executable(netio_rpc_server main.cc)
  target_link_libraries(netio_rpc_server PRIVATE netio_rpc netio_options)
endif()

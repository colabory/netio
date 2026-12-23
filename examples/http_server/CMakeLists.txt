if(TARGET netio_sdk)
  add_executable(netio_http_server main.cc)
  target_link_libraries(netio_http_server PRIVATE netio_sdk netio_options)
endif()

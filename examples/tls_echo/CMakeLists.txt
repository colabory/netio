if(TARGET netio_tls AND TARGET netio_sdk)
  add_executable(netio_tls_echo_server server.cc)
  target_link_libraries(netio_tls_echo_server PRIVATE netio_tls netio_sdk netio_options)

  add_executable(netio_tls_echo_client client.cc)
  target_link_libraries(netio_tls_echo_client PRIVATE netio_tls netio_sdk netio_options)
endif()

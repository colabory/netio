if(TARGET netio_sdk)
  add_executable(netio_prometheus_exporter main.cc)
  target_link_libraries(netio_prometheus_exporter PRIVATE netio_sdk netio_plugin netio_options)
endif()

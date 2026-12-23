if(TARGET netio_sdk)
  add_executable(netio_production_template main.cc)
  target_link_libraries(netio_production_template PRIVATE netio_sdk netio_options)
endif()

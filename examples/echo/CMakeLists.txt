if(TARGET netio_sdk)
  add_executable(netio_echo main.cc)
  target_link_libraries(netio_echo PRIVATE netio_sdk netio_options)
endif()

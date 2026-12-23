if(TARGET netio_sdk)
  add_executable(netio_custom_codec_plugin main.cc)
  target_link_libraries(netio_custom_codec_plugin PRIVATE netio_sdk netio_plugin netio_options)
endif()

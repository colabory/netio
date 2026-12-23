add_library(netio_test_dyn_plugin SHARED test_plugin.cc)
target_include_directories(netio_test_dyn_plugin PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(netio_test_dyn_plugin PRIVATE cxx_std_17)
# 继承项目选项（sanitizer / 告警）：与宿主同构，避免 ASAN 主程序加载未插桩 .so
target_link_libraries(netio_test_dyn_plugin PRIVATE netio_options)

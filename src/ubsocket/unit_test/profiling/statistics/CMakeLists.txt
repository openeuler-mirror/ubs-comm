# csrc/profiling/statistics 的测试(镜像源码目录布局), target 名与文件移动前保持一致

add_executable(ubsocket_stat_test ubsocket_stat_test.cpp)
target_sources(ubsocket_stat_test PRIVATE ubsocket_stat_export_worker_test.cpp)
add_test(NAME ubsocket_stat_test COMMAND ubsocket_stat_test)
set_target_properties(ubsocket_stat_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_stat_test PRIVATE cxx_std_17)
target_link_libraries(ubsocket_stat_test PRIVATE ubsocket_static GTest::gtest_main pthread ${CMAKE_DL_LIBS})

# 轻量+mockcpp 形态: 链 ubsocket_static 复用其符号, 再补 -fno-access-control 以便测试直改
# LibcApi/UrmaApi 的私有静态成员(LOADED/xxx_ptr)。
function(add_profiling_mock_test test_name)
    add_executable(${test_name} "")
    add_test(NAME ${test_name} COMMAND ${test_name})
    set_target_properties(${test_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
    target_compile_features(${test_name} PRIVATE cxx_std_17)
    target_compile_options(${test_name} PRIVATE -fno-access-control)
    target_include_directories(${test_name} PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/profiling
        ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics
    )
    target_link_libraries(${test_name} PRIVATE
        ubsocket_static mockcpp GTest::gtest_main pthread ${CMAKE_DL_LIBS}
    )
    target_sources(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/${test_name}.cpp)
endfunction()

add_profiling_mock_test(ubsocket_stat_counters_test)
add_profiling_mock_test(ubsocket_stat_collector_test)
add_profiling_mock_test(ubsocket_cli_server_test)

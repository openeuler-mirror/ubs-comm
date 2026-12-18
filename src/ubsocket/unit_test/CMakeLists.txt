add_subdirectory(common)
add_subdirectory(cli)
add_subdirectory(core/socket)
add_subdirectory(core/urma)
add_subdirectory(iobuf/allocator)
add_subdirectory(iobuf/block_cache)
add_subdirectory(iobuf/expand_allocator)
add_subdirectory(iobuf/static_allocator)
add_subdirectory(iobuf/shrink_allocator)
add_subdirectory(profiling)
add_subdirectory(tools/golden)

# 顶层入口文件（csrc/ubsocket.cpp）专用测试：ubsocket_init/ubsocket_init_options 的 POSIX 出口
add_executable(ubsocket_test "")
add_test(NAME ubsocket_test COMMAND ubsocket_test)
set_target_properties(ubsocket_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_test PRIVATE UBSOCKET_UNIT_TEST)
target_include_directories(ubsocket_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/core/urma
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(ubsocket_test PRIVATE
        ubsocket_static mockcpp GTest::gtest_main pthread ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_test PRIVATE
        ubsocket_test.cpp
)

# ConnDispatcher::Cancel 白盒用例（未知 fd 不向任一 reactor 投递/唤醒），独立于 core/socket 目录
add_executable(ubsocket_conn_reactor_whitebox_test "")
add_test(NAME ubsocket_conn_reactor_whitebox_test COMMAND ubsocket_conn_reactor_whitebox_test)
set_target_properties(ubsocket_conn_reactor_whitebox_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_conn_reactor_whitebox_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_conn_reactor_whitebox_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_conn_reactor_whitebox_test PRIVATE -w -fno-access-control)
target_include_directories(ubsocket_conn_reactor_whitebox_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/core/urma
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(ubsocket_conn_reactor_whitebox_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(ubsocket_conn_reactor_whitebox_test PRIVATE
        ubsocket_conn_reactor_whitebox_test.cpp
)


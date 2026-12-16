add_executable(ubsocket_trace_test "")
add_test(NAME ubsocket_trace_test COMMAND ubsocket_trace_test)
set_target_properties(ubsocket_trace_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_trace_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_trace_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_trace_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_trace_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc
    ${UBSOCKET_BASE_DIR}/csrc/common
    ${UBSOCKET_BASE_DIR}/csrc/core
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/trace
    ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(ubsocket_trace_test
    PRIVATE
        ubsocket_static
        GTest::gtest_main
        pthread
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_trace_test
 PRIVATE
      ubsocket_trace_test.cpp
)

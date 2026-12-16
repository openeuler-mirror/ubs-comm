add_executable(ubsocket_prof_tracer_ext_test "")
add_test(NAME ubsocket_prof_tracer_ext_test COMMAND ubsocket_prof_tracer_ext_test)
set_target_properties(ubsocket_prof_tracer_ext_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")

target_compile_features(ubsocket_prof_tracer_ext_test
  PRIVATE
    cxx_std_17
)

target_compile_definitions(ubsocket_prof_tracer_ext_test
  PRIVATE
    UBSOCKET_UNIT_TEST
)

target_compile_options(ubsocket_prof_tracer_ext_test PRIVATE -fno-access-control)

target_include_directories(ubsocket_prof_tracer_ext_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)

target_link_libraries(ubsocket_prof_tracer_ext_test
    PRIVATE
        GTest::gtest_main
        mockcpp
        ${CMAKE_DL_LIBS}
)

target_sources(ubsocket_prof_tracer_ext_test
 PRIVATE
      ubsocket_prof_tracer_ext_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/ubsocket_prof.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics/stat_counters.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/common/ubsocket_global_setting.cpp
      ${UBSOCKET_BASE_DIR}/csrc/under_api/urma/dl_urma_api.cpp
)

add_executable(ubsocket_prof_tracepoint_combiner_ext_test "")
add_test(NAME ubsocket_prof_tracepoint_combiner_ext_test COMMAND ubsocket_prof_tracepoint_combiner_ext_test)
set_target_properties(ubsocket_prof_tracepoint_combiner_ext_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_prof_tracepoint_combiner_ext_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_prof_tracepoint_combiner_ext_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_prof_tracepoint_combiner_ext_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_prof_tracepoint_combiner_ext_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)
target_link_libraries(ubsocket_prof_tracepoint_combiner_ext_test
    PRIVATE
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_prof_tracepoint_combiner_ext_test
 PRIVATE
      ubsocket_prof_tracepoint_combiner_ext_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
)

add_executable(ubsocket_prof_tracepoint_dumper_ext_test "")
add_test(NAME ubsocket_prof_tracepoint_dumper_ext_test COMMAND ubsocket_prof_tracepoint_dumper_ext_test)
set_target_properties(ubsocket_prof_tracepoint_dumper_ext_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_prof_tracepoint_dumper_ext_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_prof_tracepoint_dumper_ext_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_prof_tracepoint_dumper_ext_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_prof_tracepoint_dumper_ext_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)
target_link_libraries(ubsocket_prof_tracepoint_dumper_ext_test
    PRIVATE
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_prof_tracepoint_dumper_ext_test
 PRIVATE
      ubsocket_prof_tracepoint_dumper_ext_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/ubsocket_prof.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics/stat_counters.cpp
      ${UBSOCKET_BASE_DIR}/csrc/common/ubsocket_global_setting.cpp
      ${UBSOCKET_BASE_DIR}/csrc/under_api/urma/dl_urma_api.cpp
)

add_executable(ubsocket_prof_tracepoint_combiner_test "")
add_test(NAME ubsocket_prof_tracepoint_combiner_test COMMAND ubsocket_prof_tracepoint_combiner_test)
set_target_properties(ubsocket_prof_tracepoint_combiner_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_prof_tracepoint_combiner_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_prof_tracepoint_combiner_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_prof_tracepoint_combiner_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_prof_tracepoint_combiner_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)
target_link_libraries(ubsocket_prof_tracepoint_combiner_test
    PRIVATE
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_prof_tracepoint_combiner_test
 PRIVATE
      ubsocket_prof_tracepoint_combiner_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
)

add_executable(ubsocket_prof_tracepoint_dumper_test "")
add_test(NAME ubsocket_prof_tracepoint_dumper_test COMMAND ubsocket_prof_tracepoint_dumper_test)
set_target_properties(ubsocket_prof_tracepoint_dumper_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_prof_tracepoint_dumper_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_prof_tracepoint_dumper_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_prof_tracepoint_dumper_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_prof_tracepoint_dumper_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)
target_link_libraries(ubsocket_prof_tracepoint_dumper_test
    PRIVATE
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_prof_tracepoint_dumper_test
 PRIVATE
      ubsocket_prof_tracepoint_dumper_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/ubsocket_prof.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics/stat_counters.cpp
      ${UBSOCKET_BASE_DIR}/csrc/common/ubsocket_global_setting.cpp
      ${UBSOCKET_BASE_DIR}/csrc/under_api/urma/dl_urma_api.cpp
)

add_executable(ubsocket_prof_tracer_test "")
add_test(NAME ubsocket_prof_tracer_test COMMAND ubsocket_prof_tracer_test)
set_target_properties(ubsocket_prof_tracer_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubsocket_prof_tracer_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_prof_tracer_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_prof_tracer_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_prof_tracer_test
  PRIVATE
    ${UBSOCKET_BASE_DIR}/csrc/profiling
    ${UBSOCKET_BASE_DIR}/csrc/profiling/impl
)
target_link_libraries(ubsocket_prof_tracer_test
    PRIVATE
        GTest::gtest_main
        mockcpp
        ${CMAKE_DL_LIBS}
)
target_sources(ubsocket_prof_tracer_test
 PRIVATE
      ubsocket_prof_tracer_test.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/ubsocket_prof.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics/stat_counters.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp
      ${UBSOCKET_BASE_DIR}/csrc/common/ubsocket_global_setting.cpp
      ${UBSOCKET_BASE_DIR}/csrc/under_api/urma/dl_urma_api.cpp
)

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")
add_compile_options(-fno-access-control)

set(ALLOCATOR_INCLUDE_DIRS
    ${UBSOCKET_BASE_DIR}/csrc
    ${UBSOCKET_BASE_DIR}/csrc/common
    ${UBSOCKET_BASE_DIR}/csrc/iobuf
)

add_executable(allocator_test "")
add_test(NAME allocator_test COMMAND allocator_test)
set_target_properties(allocator_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(allocator_test PRIVATE cxx_std_17)

target_compile_definitions(allocator_test PRIVATE UBSOCKET_UNIT_TEST)

target_include_directories(allocator_test PRIVATE ${ALLOCATOR_INCLUDE_DIRS})

target_link_libraries(allocator_test PRIVATE
    ubsocket_static
    boundscheck
    GTest::gtest_main
    pthread
)

target_sources(allocator_test PRIVATE
        allocator_test.cpp
)

add_executable(memory_shrink_tc_test "")
set_target_properties(memory_shrink_tc_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(memory_shrink_tc_test PRIVATE cxx_std_17)
target_compile_definitions(memory_shrink_tc_test PRIVATE UBSOCKET_UNIT_TEST)
target_include_directories(memory_shrink_tc_test PRIVATE
    ${ALLOCATOR_INCLUDE_DIRS}
    ${UBSOCKET_BASE_DIR}/csrc/core
    ${UBSOCKET_BASE_DIR}/csrc/core/urma
    ${UBSOCKET_BASE_DIR}/csrc/under_api
    ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
    ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(memory_shrink_tc_test PRIVATE
    ubsocket_static
    boundscheck
    mockcpp
    GTest::gtest_main
    pthread
)
target_sources(memory_shrink_tc_test PRIVATE
    memory_shrink_tc_test.cpp
)

# Supply the same-named entry points expected by the existing report script.
# CTest still runs each case separately, with the original timeout and filter.
function(add_memory_shrink_report_entry test_case test_suite)
    if(UNIX)
        set(entry "${PROJECT_BINARY_DIR}/${test_case}")
        file(WRITE "${entry}" "#!/bin/sh\nexec \"${PROJECT_BINARY_DIR}/memory_shrink_tc_test\" --gtest_filter=${test_suite}.${test_case} \"$@\"\n")
        execute_process(COMMAND chmod 755 "${entry}" RESULT_VARIABLE chmod_result)
        if(NOT chmod_result EQUAL 0)
            message(FATAL_ERROR "Failed to make test entry executable: ${entry}")
        endif()
    endif()
endfunction()

foreach(TEST_CASE IN ITEMS
        TC_brpc_func_Init_001
        TC_brpc_func_Init_002
        TC_brpc_func_Init_003
        TC_brpc_func_Init_003_ParseDiagnostics
        TC_brpc_func_Init_003_ParseBoundaryDiagnostics
        TC_brpc_func_Init_004
        TC_brpc_func_Init_005
        TC_brpc_func_Init_006
        TC_brpc_func_Init_007
        TC_brpc_func_Init_008
        TC_brpc_func_TC_shrink_006
        TC_brpc_func_Init_009
        TC_brpc_func_Init_010
        StartupFixtureRestoresProcessState
        StartupRegistrationFailureRollsBackSegments
        RetireAndUninitUnregisterEachSegmentOnce)
    add_test(NAME ${TEST_CASE} COMMAND memory_shrink_tc_test --gtest_filter=UrmaPoolStartupTest.${TEST_CASE})
    add_memory_shrink_report_entry(${TEST_CASE} UrmaPoolStartupTest)
    set_tests_properties(${TEST_CASE} PROPERTIES TIMEOUT 1 FAIL_REGULAR_EXPRESSION "Running 0 tests")
endforeach()

foreach(TEST_CASE IN ITEMS
        TC_brpc_func_TC_alloc_001 TC_brpc_func_TC_alloc_003 TC_brpc_func_TC_alloc_004
        TC_brpc_func_TC_alloc_005 TC_brpc_func_TC_alloc_006 TC_brpc_func_TC_alloc_007
        TC_brpc_func_TC_alloc_008 TC_brpc_func_TC_alloc_009 TC_brpc_func_TC_alloc_010
        TC_brpc_func_TC_alloc_012 TC_brpc_func_TC_alloc_013 TC_brpc_func_TC_alloc_013_PartialProgressResetsRetries
        TC_brpc_func_TC_free_001 TC_brpc_func_TC_free_002 TC_brpc_func_TC_free_003
        TC_brpc_func_TC_free_004 TC_brpc_func_TC_free_005 TC_brpc_func_TC_free_006
        TC_brpc_func_TC_shrink_001 TC_brpc_func_TC_shrink_002 TC_brpc_func_TC_shrink_003
        TC_brpc_func_TC_shrink_004 TC_brpc_func_TC_shrink_005 TC_brpc_func_TC_shrink_007
        TC_brpc_func_TC_shrink_008 TC_brpc_func_TC_shrink_010)
    add_test(NAME ${TEST_CASE} COMMAND memory_shrink_tc_test --gtest_filter=MemoryShrinkTcTest.${TEST_CASE})
    add_memory_shrink_report_entry(${TEST_CASE} MemoryShrinkTcTest)
    set_tests_properties(${TEST_CASE} PROPERTIES TIMEOUT 1 FAIL_REGULAR_EXPRESSION "Running 0 tests")
endforeach()

foreach(TEST_CASE IN ITEMS
        TC_brpc_func_Direct_alloc_001 TC_brpc_func_Direct_alloc_002
        TC_brpc_func_Direct_alloc_003 TC_brpc_func_Direct_alloc_004
        TC_brpc_func_Direct_alloc_005 TC_brpc_func_Direct_alloc_006
        TC_brpc_func_Direct_free_001 TC_brpc_func_Direct_free_002 TC_brpc_func_Direct_free_003
        TC_brpc_func_Direct_shrink_001 TC_brpc_func_Direct_shrink_002
        TC_brpc_func_Direct_shrink_003 TC_brpc_func_Direct_shrink_004 TC_brpc_func_Direct_shrink_005
        TC_brpc_func_Pool_001 TC_brpc_func_Pool_002 TC_brpc_func_Pool_003
        TC_brpc_func_Pool_004 TC_brpc_func_Pool_005 TC_brpc_func_Pool_006)
    add_test(NAME ${TEST_CASE} COMMAND memory_shrink_tc_test --gtest_filter=MemoryShrinkTcTest.${TEST_CASE})
    add_memory_shrink_report_entry(${TEST_CASE} MemoryShrinkTcTest)
    set_tests_properties(${TEST_CASE} PROPERTIES TIMEOUT 1 FAIL_REGULAR_EXPRESSION "Running 0 tests")
endforeach()

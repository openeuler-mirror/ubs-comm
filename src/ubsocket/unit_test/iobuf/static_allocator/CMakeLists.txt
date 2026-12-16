set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")

set(STATIC_ALLOC_INCLUDE_DIRS
    ${UBSOCKET_BASE_DIR}/csrc
    ${UBSOCKET_BASE_DIR}/csrc/common
    ${UBSOCKET_BASE_DIR}/csrc/iobuf
    ${UBSOCKET_BASE_DIR}/include
)

add_executable(ubsocket_alloc_static_fixed_size_hash_test "")
add_test(NAME ubsocket_alloc_static_fixed_size_hash_test COMMAND ubsocket_alloc_static_fixed_size_hash_test)
set_target_properties(ubsocket_alloc_static_fixed_size_hash_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_alloc_static_fixed_size_hash_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_alloc_static_fixed_size_hash_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_alloc_static_fixed_size_hash_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_alloc_static_fixed_size_hash_test PRIVATE ${STATIC_ALLOC_INCLUDE_DIRS})

target_link_libraries(ubsocket_alloc_static_fixed_size_hash_test PRIVATE
    ubsocket_static
    boundscheck
    mockcpp
    GTest::gtest_main
    pthread
)

target_sources(ubsocket_alloc_static_fixed_size_hash_test PRIVATE
    ubsocket_alloc_static_fixed_size_hash_test.cpp
)

add_executable(ubsocket_alloc_static_fixed_size_test "")
add_test(NAME ubsocket_alloc_static_fixed_size_test COMMAND ubsocket_alloc_static_fixed_size_test)
set_target_properties(ubsocket_alloc_static_fixed_size_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_alloc_static_fixed_size_test PRIVATE cxx_std_17)
target_compile_definitions(ubsocket_alloc_static_fixed_size_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(ubsocket_alloc_static_fixed_size_test PRIVATE -fno-access-control)
target_include_directories(ubsocket_alloc_static_fixed_size_test PRIVATE ${STATIC_ALLOC_INCLUDE_DIRS})

target_link_libraries(ubsocket_alloc_static_fixed_size_test PRIVATE
    ubsocket_static
    boundscheck
    GTest::gtest_main
    pthread
)

target_sources(ubsocket_alloc_static_fixed_size_test PRIVATE
    ubsocket_alloc_static_fixed_size_test.cpp
)

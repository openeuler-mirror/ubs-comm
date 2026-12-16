set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")
add_compile_options(-fno-access-control)

set(SHRINK_ALLOCATOR_INCLUDE_DIRS
    ${UBSOCKET_BASE_DIR}/csrc
    ${UBSOCKET_BASE_DIR}/csrc/common
    ${UBSOCKET_BASE_DIR}/csrc/iobuf
)

add_executable(shrink_allocator_test "")
add_test(NAME shrink_allocator_test COMMAND shrink_allocator_test)
set_target_properties(shrink_allocator_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(shrink_allocator_test PRIVATE cxx_std_17)

target_compile_definitions(shrink_allocator_test PRIVATE UBSOCKET_UNIT_TEST)

target_include_directories(shrink_allocator_test PRIVATE ${SHRINK_ALLOCATOR_INCLUDE_DIRS})

target_link_libraries(shrink_allocator_test PRIVATE
    ubsocket_static
    GTest::gtest_main
    pthread
)

target_sources(shrink_allocator_test PRIVATE
    shrink_allocator_test.cpp
)

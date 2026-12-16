add_executable(ubsocket_signal_handler_test "")
add_test(NAME ubsocket_signal_handler_test COMMAND ubsocket_signal_handler_test)
set_target_properties(ubsocket_signal_handler_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_signal_handler_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_signal_handler_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_signal_handler_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/csrc
		)

target_link_libraries(ubsocket_signal_handler_test
		PRIVATE
		ubsocket_static
		boundscheck
		mockcpp
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_signal_handler_test
		PRIVATE
		ubsocket_signal_handler_test.cpp
		)

add_executable(ubsocket_epoll_test "")
add_test(NAME ubsocket_epoll_test COMMAND ubsocket_epoll_test)
set_target_properties(ubsocket_epoll_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_epoll_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_epoll_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_compile_options(ubsocket_epoll_test
		PRIVATE
		-fno-access-control
		)

target_include_directories(ubsocket_epoll_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/csrc/core
		${UBSOCKET_BASE_DIR}/csrc/core/urma
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/include
		)

target_link_libraries(ubsocket_epoll_test
		PRIVATE
		ubsocket_static
		boundscheck
		mockcpp
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_epoll_test
		PRIVATE
		ubsocket_epoll_test.cpp
		)

add_executable(ubsocket_fd_table_test "")
add_test(NAME ubsocket_fd_table_test COMMAND ubsocket_fd_table_test)
set_target_properties(ubsocket_fd_table_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_fd_table_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_fd_table_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_fd_table_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/common
		)

target_link_libraries(ubsocket_fd_table_test
		PRIVATE
		ubsocket_static
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_fd_table_test
		PRIVATE
		ubsocket_fd_table_test.cpp
		)

add_executable(ubsocket_spsc_ring_queue_test "")
add_test(NAME ubsocket_spsc_ring_queue_test COMMAND ubsocket_spsc_ring_queue_test)
set_target_properties(ubsocket_spsc_ring_queue_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_spsc_ring_queue_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_spsc_ring_queue_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_spsc_ring_queue_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		)

target_link_libraries(ubsocket_spsc_ring_queue_test
		PRIVATE
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_spsc_ring_queue_test
		PRIVATE
		ubsocket_spsc_ring_queue_test.cpp
		)

add_executable(ubsocket_ring_buffer_test "")
add_test(NAME ubsocket_ring_buffer_test COMMAND ubsocket_ring_buffer_test)
set_target_properties(ubsocket_ring_buffer_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_ring_buffer_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_ring_buffer_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_ring_buffer_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/csrc/core
		${UBSOCKET_BASE_DIR}/include
		)

target_link_libraries(ubsocket_ring_buffer_test
		PRIVATE
		ubsocket_static
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_ring_buffer_test
		PRIVATE
		ubsocket_ring_buffer_test.cpp
		)

add_executable(ubsocket_thread_pool_test "")
add_test(NAME ubsocket_thread_pool_test COMMAND ubsocket_thread_pool_test)
set_target_properties(ubsocket_thread_pool_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_thread_pool_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_thread_pool_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_thread_pool_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/csrc/core
		${UBSOCKET_BASE_DIR}/include
		)

target_link_libraries(ubsocket_thread_pool_test
		PRIVATE
		ubsocket_static
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_thread_pool_test
		PRIVATE
		ubsocket_thread_pool_test.cpp
		)

add_executable(ubsocket_lock_test "")
add_test(NAME ubsocket_lock_test COMMAND ubsocket_lock_test)
set_target_properties(ubsocket_lock_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_lock_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_lock_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_lock_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/include
		)

target_link_libraries(ubsocket_lock_test
		PRIVATE
		ubsocket_static
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_lock_test
		PRIVATE
		ubsocket_lock_test.cpp
		)

add_executable(ubsocket_global_setting_test "")
add_test(NAME ubsocket_global_setting_test COMMAND ubsocket_global_setting_test)
set_target_properties(ubsocket_global_setting_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_global_setting_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_global_setting_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_global_setting_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/include
		)

target_link_libraries(ubsocket_global_setting_test
		PRIVATE
		ubsocket_static
		boundscheck
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_global_setting_test
		PRIVATE
		ubsocket_global_setting_test.cpp
		)

add_executable(ubsocket_obj_pool_test "")
add_test(NAME ubsocket_obj_pool_test COMMAND ubsocket_obj_pool_test)
set_target_properties(ubsocket_obj_pool_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(ubsocket_obj_pool_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(ubsocket_obj_pool_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(ubsocket_obj_pool_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc/common
		${UBSOCKET_BASE_DIR}/csrc
		)

target_link_libraries(ubsocket_obj_pool_test
		PRIVATE
		ubsocket_static
		mockcpp
		GTest::gtest_main
		pthread
		)
target_sources(ubsocket_obj_pool_test
		PRIVATE
		ubsocket_obj_pool_test.cpp
		)

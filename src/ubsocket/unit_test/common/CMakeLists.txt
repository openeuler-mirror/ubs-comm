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

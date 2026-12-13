add_executable(cli_args_parser_test "")
add_test(NAME cli_args_parser_test COMMAND cli_args_parser_test)
set_target_properties(cli_args_parser_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(cli_args_parser_test
		PRIVATE
		cxx_std_17
		)

target_compile_definitions(cli_args_parser_test
		PRIVATE
		UBSOCKET_UNIT_TEST
		)

target_include_directories(cli_args_parser_test
		PRIVATE
		${UBSOCKET_BASE_DIR}/csrc
		${UBSOCKET_BASE_DIR}/csrc/cli
		${UBSOCKET_BASE_DIR}/csrc/profiling/statistics
		)

target_link_libraries(cli_args_parser_test
		PRIVATE
		GTest::gtest_main
		pthread
		)
target_sources(cli_args_parser_test
		PRIVATE
		cli_args_parser_test.cpp
		${UBSOCKET_BASE_DIR}/csrc/cli/cli_args_parser.cpp
		)

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")
add_compile_options(-fno-access-control)

set(URMA_INCLUDE_DIRS
        ${UBSOCKET_BASE_DIR}/csrc/core/urma
)

function(add_urma_test TARGET_NAME)
    add_executable(${TARGET_NAME} "")
    add_test(NAME ${TARGET_NAME} COMMAND ${TARGET_NAME})
    set_target_properties(${TARGET_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
    target_compile_features(${TARGET_NAME} PRIVATE cxx_std_17)
    target_compile_definitions(${TARGET_NAME} PRIVATE UBSOCKET_UNIT_TEST)
    target_include_directories(${TARGET_NAME} PRIVATE ${URMA_INCLUDE_DIRS})
endfunction()

add_urma_test(urma_errno_converter_test)
target_link_libraries(urma_errno_converter_test PRIVATE GTest::gtest_main)
target_sources(urma_errno_converter_test PRIVATE
        urma_errno_converter_test.cpp
)

add_urma_test(urma_readable_event_queue_test)
target_include_directories(urma_readable_event_queue_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_readable_event_queue_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_readable_event_queue_test PRIVATE
        urma_readable_event_queue_test.cpp
)

add_urma_test(urma_socket_test)
target_include_directories(urma_socket_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_socket_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_socket_test PRIVATE
        urma_socket_test.cpp
)

add_urma_test(urma_acceptor_test)
target_include_directories(urma_acceptor_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_acceptor_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_acceptor_test PRIVATE
        urma_acceptor_test.cpp
)

add_urma_test(urma_connector_test)
target_include_directories(urma_connector_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_connector_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_connector_test PRIVATE
        urma_connector_test.cpp
)

add_urma_test(urma_alive_manager_test)
target_include_directories(urma_alive_manager_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_alive_manager_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_alive_manager_test PRIVATE
        urma_alive_manager_test.cpp
)

add_urma_test(urma_conn_ops_test)
target_include_directories(urma_conn_ops_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_conn_ops_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_conn_ops_test PRIVATE
        urma_conn_ops_test.cpp
)

add_urma_test(urma_exchange_test)
target_include_directories(urma_exchange_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_exchange_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_exchange_test PRIVATE
        urma_exchange_test.cpp
)

add_urma_test(urma_data_rx_test)
target_include_directories(urma_data_rx_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_data_rx_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_data_rx_test PRIVATE
        urma_data_rx_test.cpp
)

add_urma_test(urma_data_tx_test)
target_include_directories(urma_data_tx_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_data_tx_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_data_tx_test PRIVATE
        urma_data_tx_test.cpp
)

add_urma_test(urma_compose_test)
target_include_directories(urma_compose_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_compose_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_compose_test PRIVATE
        urma_compose_test.cpp
)

add_urma_test(urma_event_epoll_test)
target_include_directories(urma_event_epoll_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/include
)
target_link_libraries(urma_event_epoll_test PRIVATE
        ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
)
target_sources(urma_event_epoll_test PRIVATE
        urma_event_epoll_test.cpp
)

function(add_urma_full_test TARGET_NAME SOURCE_FILE)
    add_urma_test(${TARGET_NAME})
    target_include_directories(${TARGET_NAME} PRIVATE
            ${UBSOCKET_BASE_DIR}/csrc
            ${UBSOCKET_BASE_DIR}/csrc/core
            ${UBSOCKET_BASE_DIR}/csrc/common
            ${UBSOCKET_BASE_DIR}/csrc/iobuf
            ${UBSOCKET_BASE_DIR}/csrc/under_api
            ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
            ${UBSOCKET_BASE_DIR}/include
    )
    target_link_libraries(${TARGET_NAME} PRIVATE
            ubsocket_static boundscheck mockcpp GTest::gtest_main pthread
    )
    target_sources(${TARGET_NAME} PRIVATE ${SOURCE_FILE})
endfunction()

add_urma_full_test(urma_context_pool_test urma_context_pool_test.cpp)
add_urma_full_test(urma_jetty_path_pool_test urma_jetty_path_pool_test.cpp)
add_urma_full_test(urma_poller_agg_test urma_poller_agg.cpp)
add_urma_full_test(urma_backend_test urma_backend_test.cpp)
add_urma_full_test(urma_io_buf_pool_test urma_io_buf_pool_test.cpp)
add_urma_full_test(urma_wrapper_test urma_wrapper_test.cpp)
add_urma_full_test(urma_fc_rx_credit_limiter_test urma_fc_rx_credit_limiter_test.cpp)
add_urma_full_test(urma_fc_tx_credit_limiter_test urma_fc_tx_credit_limiter_test.cpp)
add_urma_full_test(urma_fc_tx_credit_test urma_fc_tx_credit_test.cpp)
add_urma_full_test(urma_periodic_manager_test urma_periodic_manager_test.cpp)


add_urma_test(urma_socket_buf_test)
target_include_directories(urma_socket_buf_test PRIVATE
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/common
)
target_link_libraries(urma_socket_buf_test PRIVATE
        ubsocket_static GTest::gtest_main pthread
)
target_sources(urma_socket_buf_test PRIVATE
        urma_socket_buf_test.cpp
)

add_urma_full_test(urma_time_page_test urma_time_page_test.cpp)

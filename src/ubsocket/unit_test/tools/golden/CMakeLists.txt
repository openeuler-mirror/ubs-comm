#
# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
# ubs-comm is licensed under the Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#      http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.
#
add_executable(golden_cmd_connecting_test "")
add_test(NAME golden_cmd_connecting_test COMMAND golden_cmd_connecting_test)
set_tests_properties(golden_cmd_connecting_test PROPERTIES TIMEOUT 60)
set_target_properties(golden_cmd_connecting_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})

target_compile_features(golden_cmd_connecting_test PRIVATE cxx_std_17)
target_compile_definitions(golden_cmd_connecting_test PRIVATE UBSOCKET_UNIT_TEST)
target_compile_options(golden_cmd_connecting_test PRIVATE -fno-access-control)
target_include_directories(golden_cmd_connecting_test PRIVATE
        ${UBSOCKET_BASE_DIR}
        ${UBSOCKET_BASE_DIR}/include
        ${UBSOCKET_BASE_DIR}/csrc
        ${UBSOCKET_BASE_DIR}/csrc/common
        ${UBSOCKET_BASE_DIR}/csrc/core
        ${UBSOCKET_BASE_DIR}/csrc/core/urma
        ${UBSOCKET_BASE_DIR}/csrc/iobuf
        ${UBSOCKET_BASE_DIR}/csrc/under_api
        ${UBSOCKET_BASE_DIR}/csrc/under_api/urma
        ${UBSOCKET_BASE_DIR}/tools/golden
)
target_link_libraries(golden_cmd_connecting_test PRIVATE
        ubsocket_static
        boundscheck
        GTest::gtest_main
        pthread
        ${CMAKE_DL_LIBS}
)
target_link_options(golden_cmd_connecting_test PRIVATE
        -Wl,--wrap=ubsocket_init
        -Wl,--wrap=ubsocket_uninit
        -Wl,--wrap=ubsocket_iobuf_allocate
        -Wl,--wrap=ubsocket_listen
        -Wl,--wrap=ubsocket_accept
        -Wl,--wrap=ubsocket_epoll_ctl
        -Wl,--wrap=ubsocket_getsockopt
)
target_sources(golden_cmd_connecting_test PRIVATE
        golden_cmd_connecting_test.cpp
        ${UBSOCKET_BASE_DIR}/tools/golden/golden_cmd_connecting.cpp
)

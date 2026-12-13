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
# gRPC + URMA 通信测试（LD_PRELOAD 劫持方式）独立构建脚本。
# 本目录不挂进 ubsocket 主构建，需单独 cmake 构建，依赖已安装的 gRPC/protobuf。
#
# 构建（GRPC_ROOT 指向 gRPC 的安装前缀，需同时包含 gRPC 与 protobuf 的 CMake 配置）：
#   cmake -S . -B build -DCMAKE_PREFIX_PATH=<grpc-install-prefix> && cmake --build build -j

cmake_minimum_required(VERSION 3.13)
project(grpc_urma_example C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(GRPC_ROOT "" CACHE PATH "gRPC install prefix (dir containing include/, lib/ and lib/cmake/)")
if (NOT "${GRPC_ROOT}" STREQUAL "")
    list(APPEND CMAKE_PREFIX_PATH "${GRPC_ROOT}")
endif ()

# protobuf（先找，gRPC 的 config 依赖 Protobuf；与 gRPC 一同源码编译出的版本天然一致）
find_package(Protobuf CONFIG REQUIRED)
set(_PROTOBUF_LIBPROTOBUF protobuf::libprotobuf)
set(_PROTOBUF_PROTOC $<TARGET_FILE:protobuf::protoc>)

find_package(gRPC CONFIG REQUIRED)
set(_GRPC_GRPCPP gRPC::grpc++)
set(_GRPC_CPP_PLUGIN_EXECUTABLE $<TARGET_FILE:gRPC::grpc_cpp_plugin>)

# ubsocket 公共头目录：posix_urma/posix_urma_common.h 依赖 include/ubsocket.h（头文件 only，不链接 libubsocket）
get_filename_component(UBSOCKET_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
include_directories(${UBSOCKET_DIR})

# 生成 echo.pb.{h,cc} 与 echo.grpc.pb.{h,cc}
get_filename_component(_ECHO_PROTO ${CMAKE_CURRENT_SOURCE_DIR}/echo.proto ABSOLUTE)
get_filename_component(_ECHO_PROTO_PATH ${_ECHO_PROTO} PATH)
set(_PROTO_SRC "${CMAKE_CURRENT_BINARY_DIR}/echo.pb.cc")
set(_PROTO_HDR "${CMAKE_CURRENT_BINARY_DIR}/echo.pb.h")
set(_GRPC_SRC "${CMAKE_CURRENT_BINARY_DIR}/echo.grpc.pb.cc")
set(_GRPC_HDR "${CMAKE_CURRENT_BINARY_DIR}/echo.grpc.pb.h")
add_custom_command(
    OUTPUT "${_PROTO_SRC}" "${_PROTO_HDR}" "${_GRPC_SRC}" "${_GRPC_HDR}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --grpc_out "${CMAKE_CURRENT_BINARY_DIR}"
         --cpp_out "${CMAKE_CURRENT_BINARY_DIR}"
         -I "${_ECHO_PROTO_PATH}"
         --plugin=protoc-gen-grpc="${_GRPC_CPP_PLUGIN_EXECUTABLE}"
         "${_ECHO_PROTO}"
    DEPENDS "${_ECHO_PROTO}")

include_directories("${CMAKE_CURRENT_BINARY_DIR}")

foreach (_target grpc_urma_server grpc_urma_client)
    add_executable(${_target} ${_target}.cpp ${_PROTO_SRC} ${_GRPC_SRC})
    target_link_libraries(${_target}
        ${_GRPC_GRPCPP}
        ${_PROTOBUF_LIBPROTOBUF})
endforeach ()

# 让可执行文件在自身目录（$ORIGIN）查找依赖 .so，便于把所有产物集中到一个目录直接运行。
set_target_properties(grpc_urma_server grpc_urma_client PROPERTIES
    BUILD_RPATH "\$ORIGIN")

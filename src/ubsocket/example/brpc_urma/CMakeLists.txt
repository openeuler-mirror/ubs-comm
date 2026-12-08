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
# brpc + URMA 通信测试（LD_PRELOAD 劫持方式）独立构建脚本。
# 注意：本目录不挂进 ubsocket 主构建，需单独 cmake 构建（依赖已安装的 brpc/protobuf/gflags）。
#
# 构建：cmake -S . -B build [-DCMAKE_PREFIX_PATH=/path/to/brpc/output] && cmake --build build -j

cmake_minimum_required(VERSION 3.10)
project(brpc_urma_example C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 依赖根目录：三者均为源码自编译时，分别指定其安装/输出前缀
# （指包含 include/、lib/ 的目录；brpc 源码构建可指向其 output 目录）。
set(BRPC_ROOT "" CACHE PATH "brpc install/output prefix (dir containing include/ and lib/)")
set(GFLAGS_ROOT "" CACHE PATH "gflags install prefix")
set(PROTOBUF_ROOT "" CACHE PATH "protobuf install prefix")

# 将自定义前缀注入 CMAKE_PREFIX_PATH，使 find_path/find_library/find_package 都能命中。
foreach (_root IN ITEMS BRPC_ROOT GFLAGS_ROOT PROTOBUF_ROOT)
    if (NOT "${${_root}}" STREQUAL "")
        list(APPEND CMAKE_PREFIX_PATH "${${_root}}")
    endif ()
endforeach ()

# brpc 头文件与库（优先动态库，避免静态库的 leveldb/openssl 等传递依赖）
find_path(BRPC_INCLUDE_PATH NAMES brpc/server.h
    HINTS ${BRPC_ROOT}/include ${BRPC_ROOT}/output/include)
find_library(BRPC_LIB NAMES brpc libbrpc.so libbrpc.a
    HINTS ${BRPC_ROOT}/lib ${BRPC_ROOT}/lib64 ${BRPC_ROOT}/output/lib)
if ((NOT BRPC_INCLUDE_PATH) OR (NOT BRPC_LIB))
    message(FATAL_ERROR "Fail to find brpc. Set -DBRPC_ROOT=<prefix> (dir containing include/ and lib/).")
endif ()
include_directories(${BRPC_INCLUDE_PATH})

# gflags
find_path(GFLAGS_INCLUDE_PATH NAMES gflags/gflags.h
    HINTS ${GFLAGS_ROOT}/include)
find_library(GFLAGS_LIBRARY NAMES gflags libgflags
    HINTS ${GFLAGS_ROOT}/lib ${GFLAGS_ROOT}/lib64)
if ((NOT GFLAGS_INCLUDE_PATH) OR (NOT GFLAGS_LIBRARY))
    message(FATAL_ERROR "Fail to find gflags. Set -DGFLAGS_ROOT=<prefix>.")
endif ()
include_directories(${GFLAGS_INCLUDE_PATH})

# protobuf（PROTOBUF_ROOT 已注入 CMAKE_PREFIX_PATH，自动定位 protoc/头文件/库）
find_package(Protobuf REQUIRED MODULE)
protobuf_generate_cpp(PROTO_SRC PROTO_HEADER echo.proto)
include_directories(${CMAKE_CURRENT_BINARY_DIR})

# abseil：protobuf 22+ 的 CHECK/LOG 宏落到 absl，示例经由 brpc 头文件直接引用 absl 符号，
# 需显式链接（libprotobuf.so 传递依赖的 absl 不会在 --no-copy-dt-needed 下自动补链）。
find_package(absl CONFIG REQUIRED)

# ubsocket 公共头目录：posix_urma/posix_urma_common.h 依赖 include/ubsocket.h（头文件 only，不链接 libubsocket）
get_filename_component(UBSOCKET_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
include_directories(${UBSOCKET_DIR})

set(EXAMPLE_LIBS
    ${BRPC_LIB}
    ${GFLAGS_LIBRARY}
    ${PROTOBUF_LIBRARIES}
    absl::log
    absl::log_internal_check_op
    ${CMAKE_THREAD_LIBS_INIT}
    ${CMAKE_DL_LIBS})

add_executable(brpc_urma_server brpc_urma_server.cpp ${PROTO_SRC})
target_link_libraries(brpc_urma_server ${EXAMPLE_LIBS})

add_executable(brpc_urma_client brpc_urma_client.cpp ${PROTO_SRC})
target_link_libraries(brpc_urma_client ${EXAMPLE_LIBS})

# 让可执行文件在自身目录（$ORIGIN）查找依赖 .so，便于把所有产物集中到一个目录直接运行。
set_target_properties(brpc_urma_server brpc_urma_client PROPERTIES
    BUILD_RPATH "\$ORIGIN")


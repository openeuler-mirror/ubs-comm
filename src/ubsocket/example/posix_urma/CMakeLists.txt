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
# 基于 POSIX 接口 + LD_PRELOAD 透明劫持的 URMA 通信示例。
# 示例二进制「不链接」 libubsocket：POSIX 符号由 LD_PRELOAD=libubsocket.so 劫持，
# 零侵入初始化由 libubsocket 的 constructor 读取 UBS_ALLOWED_PROTOCOL 自动完成。

add_executable(posix_urma_server posix_urma_server.cpp)
target_compile_options(posix_urma_server PRIVATE -g -O0)
target_link_libraries(posix_urma_server PRIVATE ${CMAKE_DL_LIBS})

add_executable(posix_urma_client posix_urma_client.cpp)
target_compile_options(posix_urma_client PRIVATE -g -O0)
target_link_libraries(posix_urma_client PRIVATE ${CMAKE_DL_LIBS})

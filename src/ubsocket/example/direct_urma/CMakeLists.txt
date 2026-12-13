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
# 基于直连 ubsocket_* API 的 URMA 通信示例（不依赖 LD_PRELOAD 劫持）。
# 示例二进制「直接链接」 libubsocket，显式调用 ubsocket_socket/connect/accept/readv/writev 等接口。

add_executable(direct_urma_server direct_urma_server.cpp)
target_compile_options(direct_urma_server PRIVATE -g -O0)
target_link_libraries(direct_urma_server PRIVATE ubsocket_shared)

add_executable(direct_urma_client direct_urma_client.cpp)
target_compile_options(direct_urma_client PRIVATE -g -O0)
target_link_libraries(direct_urma_client PRIVATE ubsocket_shared)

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
# URMA 通信示例集合。
# - direct_urma / posix_urma 挂入 ubsocket 主构建（见各自 CMakeLists.txt）
# - brpc_urma / grpc_urma 为独立构建（依赖 brpc/gRPC 及其 submodule），不挂入主构建

add_subdirectory(direct_urma)
add_subdirectory(posix_urma)

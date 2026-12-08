#!/usr/bin/env bash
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
# 从源码统一构建 gRPC（含其全部 submodule 依赖：protobuf/abseil/c-ares/re2/zlib/boringssl）、
# ubsocket（libubsocket.so）与 grpc_urma 示例，产物统一安装到 OUTPUT_DIR。
#
# 用法：
#   ./build_deps.sh                       # 自动下载 gRPC 源码（含 submodule）并构建
#   ./build_deps.sh <grpc-src-dir>        # 使用已有 gRPC 源码目录（需已含 submodule）
# 或：
#   GRPC_SRC=... [OUTPUT_DIR=...] BUILD_TYPE=Debug ./build_deps.sh
#
# 默认版本（可用 GRPC_URL / GRPC_TAG 覆盖）：
#   grpc  1.60.0   https://github.com/grpc/grpc.git
#
# 产物目录结构：
#   $OUTPUT_DIR/include   头文件（grpc/grpc++/google/protobuf/absl/... 合并）
#   $OUTPUT_DIR/lib|lib64 libgrpc++.so / libgrpc.so / libprotobuf.so / libssl / libcrypto ...
#   $OUTPUT_DIR/bin       grpc_cpp_plugin / protoc
#   $OUTPUT_DIR/run       统一运行目录：示例可执行文件 + 运行所需全部 .so（含 libubsocket.so）
#
# 说明：
#   - gRPC 采用官方推荐的「module 模式」：以 submodule 固定版本构建全部依赖，避免版本错配。
#     因此需要完整 submodule 检出（含 boringssl，构建较重、耗时长、占用内存较大）。
#   - gRPC 源码需为 1.60.0，脚本会自动打上 grpc-1.60.0-urma-posix-hijack.patch。
#   - submodule 默认从 github.com 拉取；若网络受限，可先 clone 到镜像仓库再传入 GRPC_SRC。
#   - 构建工具需具备：gcc/g++、cmake、make、git、perl（boringssl 需要 perl）。
#
# 运行示例（另开两个终端；liburma.so 为厂商后端需自行放入 run/ 或 LD_LIBRARY_PATH）：
#   cd $OUTPUT_DIR/run
#   UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_server 127.0.0.1:8000
#   UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_client 127.0.0.1:8000

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
UBSOCKET_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
PATCH="$SCRIPT_DIR/grpc-1.60.0-urma-posix-hijack.patch"

GRPC_SRC="${GRPC_SRC:-${1:-}}"
OUTPUT_DIR="${OUTPUT_DIR:-$SCRIPT_DIR/deps-output}"

BUILD_TYPE="${BUILD_TYPE:-Release}"
# ubsocket 的 CMake 在 Release 分支启用 -Werror，可能因告警中断构建；因此仅在显式要求 Debug
# 时向其传 CMAKE_BUILD_TYPE，其余保持默认（其 debug 分支无 -Werror）。
UBSOCKET_BUILD_TYPE_ARG=""
if [[ "$BUILD_TYPE" == "Debug" ]]; then
    UBSOCKET_BUILD_TYPE_ARG="-DCMAKE_BUILD_TYPE=Debug"
fi

SRC_DIR="${SRC_DIR:-$SCRIPT_DIR/third_party}"
GRPC_URL="${GRPC_URL:-https://github.com/grpc/grpc.git}"
GRPC_TAG="${GRPC_TAG:-v1.60.0}"

NPROC="$(nproc 2>/dev/null || echo 4)"
BUILD_ROOT="$OUTPUT_DIR/.cmake-build"
mkdir -p "$OUTPUT_DIR"

# 解析 gRPC 源码：显式给出则校验存在；否则下载到 SRC_DIR/grpc（含 submodule，已存在则复用）。
if [[ -n "$GRPC_SRC" ]]; then
    if [[ ! -d "$GRPC_SRC" ]]; then
        echo "ERROR: gRPC 源码目录不存在: $GRPC_SRC" >&2
        exit 1
    fi
else
    GRPC_SRC="$SRC_DIR/grpc"
    if [[ ! -d "$GRPC_SRC" ]]; then
        echo "  downloading grpc @ $GRPC_TAG ..."
        git clone --depth 1 --branch "$GRPC_TAG" "$GRPC_URL" "$GRPC_SRC"
    else
        echo "  reuse existing source: $GRPC_SRC"
    fi
fi

# 拉取 gRPC submodule（protobuf/abseil/c-ares/re2/zlib/boringssl 等）。
# 优先浅克隆加速；若 submodule 固定提交不可浅拉取，则回退为完整拉取。
if [[ ! -f "$GRPC_SRC/third_party/boringssl-with-bazel/CMakeLists.txt" ]]; then
    echo "  fetching grpc submodules ..."
    ( cd "$GRPC_SRC" && \
        git submodule update --init --depth 1 --recursive 2>/dev/null || \
        git submodule update --init --recursive )
fi

echo "== 依赖源码 =="
echo "  grpc:    $GRPC_SRC"
echo "  build:   $BUILD_TYPE"
echo "  output:  $OUTPUT_DIR"

# 配置前清理「源码路径已变化」的旧 build 目录，避免 CMake cache 源路径不匹配报错。
cmake_config() {
    local src="$1" build="$2"; shift 2
    src="$(cd "$src" && pwd)"
    local cache="$build/CMakeCache.txt"
    if [[ -f "$cache" ]]; then
        local cached_src
        cached_src="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$cache")"
        if [[ -n "$cached_src" && "$cached_src" != "$src" ]]; then
            echo "  source changed ($cached_src -> $src), cleaning $build"
            rm -rf "$build"
        fi
    fi
    cmake -S "$src" -B "$build" "$@"
}

# 1. gRPC（module 模式；先打 AF_SMC 适配补丁）
echo "[1/4] building grpc ..."
if (cd "$GRPC_SRC" && git apply --check "$PATCH" >/dev/null 2>&1); then
    (cd "$GRPC_SRC" && git apply "$PATCH")
    echo "  patch applied: $PATCH"
elif (cd "$GRPC_SRC" && git apply --reverse --check "$PATCH" >/dev/null 2>&1); then
    echo "  patch already applied, skip."
else
    echo "ERROR: 无法应用 $PATCH（gRPC 版本不匹配或源码已改动）。" >&2
    echo "       该补丁是 AF_SMC 适配的关键，缺少它 gRPC 只会静默退化为 TCP。" >&2
    echo "       请确认 gRPC 源码为 1.60.0 且未被修改。" >&2
    exit 1
fi

cmake_config "$GRPC_SRC" "$BUILD_ROOT/grpc" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DgRPC_INSTALL=ON \
    -DgRPC_BUILD_TESTS=OFF \
    -DgRPC_BUILD_CSHARP_EXT=OFF \
    -DgRPC_BUILD_GRPC_CPP_PLUGIN=ON \
    -DgRPC_BUILD_GRPC_CSHARP_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_NODE_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_PHP_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_PYTHON_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_RUBY_PLUGIN=OFF \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${GRPC_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/grpc" -j"$NPROC"
cmake --install "$BUILD_ROOT/grpc"

# 2. 构建示例（依赖已安装的 gRPC/protobuf；GRPC_ROOT 注入 CMAKE_PREFIX_PATH）
echo "[2/4] building grpc_urma example ..."
cmake_config "$SCRIPT_DIR" "$SCRIPT_DIR/build" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DGRPC_ROOT="$OUTPUT_DIR"
cmake --build "$SCRIPT_DIR/build" -j"$NPROC"

# 3. 构建 ubsocket（LD_PRELOAD 数据面库 libubsocket.so，运行时 dlopen liburma.so）
echo "[3/4] building ubsocket (libubsocket.so) ..."
cmake_config "$UBSOCKET_DIR" "$UBSOCKET_DIR/build" \
    -DBUILD_URMA_DLOPEN_BACKEND=ON \
    ${UBSOCKET_BUILD_TYPE_ARG:-} \
    ${UBSOCKET_EXTRA_CMAKE_ARGS:-}
cmake --build "$UBSOCKET_DIR/build" --target ubsocket_shared -j"$NPROC"

mkdir -p "$OUTPUT_DIR/bin"
cp -f "$SCRIPT_DIR/build/grpc_urma_server" \
      "$SCRIPT_DIR/build/grpc_urma_client" \
      "$OUTPUT_DIR/bin/" 2>/dev/null || true

# 4. 统一运行目录：示例可执行文件 + 运行所需全部 .so 合并到同一目录
RUN_DIR="$OUTPUT_DIR/run"
rm -rf "$RUN_DIR"
mkdir -p "$RUN_DIR"
cp -f "$OUTPUT_DIR/bin/grpc_urma_server" \
      "$OUTPUT_DIR/bin/grpc_urma_client" \
      "$RUN_DIR/" 2>/dev/null || true
# 依赖 .so 分装在 lib/ 与 lib64/ 下，合并进同一目录（保留软链接）
find "$OUTPUT_DIR/lib" "$OUTPUT_DIR/lib64" -maxdepth 1 \( -type f -o -type l \) -name '*.so*' \
    -exec cp -Pf {} "$RUN_DIR/" \;
# LD_PRELOAD 数据面库 libubsocket.so
if [[ -f "$UBSOCKET_DIR/build/csrc/libubsocket.so" ]]; then
    cp -f "$UBSOCKET_DIR/build/csrc/libubsocket.so" "$RUN_DIR/"
else
    echo "  WARN: 未找到 libubsocket.so: $UBSOCKET_DIR/build/csrc/libubsocket.so"
fi

echo "== 完成 =="
echo "  统一运行目录: $RUN_DIR"
echo "  运行示例（另开两个终端；liburma.so 为厂商后端需自行放入 run/ 或 LD_LIBRARY_PATH）:"
echo "    cd $RUN_DIR"
echo "    UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_server 127.0.0.1:8000"
echo "    UBS_ALLOWED_PROTOCOL=ub_rm_rtp GRPC_UBSOCKET_ENABLE=1 LD_PRELOAD=./libubsocket.so ./grpc_urma_client 127.0.0.1:8000"

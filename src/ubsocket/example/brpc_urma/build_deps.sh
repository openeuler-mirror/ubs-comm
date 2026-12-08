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
# 从源码统一构建 brpc 及其全部依赖（protobuf / gflags / leveldb / zlib / openssl）、
# ubsocket（libubsocket.so）与 brpc_urma 示例，产物统一安装到 OUTPUT_DIR。
# 未显式指定源码路径时，会自动从 atomgit 镜像 clone 对应 tag 到 $SRC_DIR（默认 third_party/）。
#
# 用法：
#   ./build_deps.sh                     # 自动下载默认版本源码并构建
#   ./build_deps.sh <brpc> <protobuf> <gflags> <leveldb> <zlib> <openssl>  # 使用已有源码目录
#   BUILD_TYPE=Debug ./build_deps.sh     # 构建 debug 版本（默认 Release）
# 或：
#   BRPC_SRC=... PROTOBUF_SRC=... GFLAGS_SRC=... LEVELDB_SRC=... ZLIB_SRC=... OPENSSL_SRC=... \
#     [OUTPUT_DIR=...] ./build_deps.sh
#
# 默认版本（可用 *_URL / *_TAG 覆盖）：
#   brpc     1.15.0    https://atomgit.com/GitHub_Trending/brpc/brpc.git
#   protobuf 5.28.3    https://atomgit.com/GitHub_Trending/pr/protobuf.git
#   gflags   2.2.2     https://atomgit.com/gh_mirrors/gf/gflags.git
#   leveldb  1.23      https://atomgit.com/GitHub_Trending/leveldb4/leveldb.git
#   zlib     1.3.1     https://github.com/madler/zlib.git
#   openssl  3.3.2     https://atomgit.com/GitHub_Trending/ope/openssl.git
#
# 产物目录结构：
#   $OUTPUT_DIR/include   头文件（brpc/google/gflags/leveldb/openssl/zlib 合并）
#   $OUTPUT_DIR/lib       libbrpc.so / libprotobuf.so / libgflags / libleveldb / libssl / libz ...
#   $OUTPUT_DIR/bin       protoc 以及 brpc_urma_server / brpc_urma_client
#   $OUTPUT_DIR/run       统一运行目录：示例可执行文件 + 运行所需全部 .so（含 libubsocket.so）
#
# 说明：
#   - brpc 源码需为 1.15.0，脚本会自动打上 brpc-1.15.0-urma-posix-hijack.patch。
#   - 构建工具需具备：gcc/g++、cmake、make、git；openssl 构建额外需要 perl。
#   - protobuf 22+ 依赖 absl，可通过 PROTOBUF_EXTRA_CMAKE_ARGS 传入（如
#     -Dprotobuf_ABSL_PROVIDER=package 并保证 absl 可被 cmake 找到）。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
UBSOCKET_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
PATCH="$SCRIPT_DIR/brpc-1.15.0-urma-posix-hijack.patch"

BRPC_SRC="${BRPC_SRC:-${1:-}}"
PROTOBUF_SRC="${PROTOBUF_SRC:-${2:-}}"
GFLAGS_SRC="${GFLAGS_SRC:-${3:-}}"
LEVELDB_SRC="${LEVELDB_SRC:-${4:-}}"
ZLIB_SRC="${ZLIB_SRC:-${5:-}}"
OPENSSL_SRC="${OPENSSL_SRC:-${6:-}}"
OUTPUT_DIR="${OUTPUT_DIR:-$SCRIPT_DIR/deps-output}"

# 构建类型：BUILD_TYPE=Debug 时编译 debug 版本（默认 Release）。
BUILD_TYPE="${BUILD_TYPE:-Release}"
# ubsocket 的 CMake 在 Release 分支启用 -Werror，可能因告警中断构建；
# 因此仅当显式要求 Debug 时向其传 CMAKE_BUILD_TYPE，其余保持默认（其 debug 分支，无 -Werror）。
UBSOCKET_BUILD_TYPE_ARG=""
if [[ "$BUILD_TYPE" == "Debug" ]]; then
    UBSOCKET_BUILD_TYPE_ARG="-DCMAKE_BUILD_TYPE=Debug"
fi

# 下载配置：未显式指定源码路径时，从以下仓库 clone 对应 tag 到 SRC_DIR。
SRC_DIR="${SRC_DIR:-$SCRIPT_DIR/third_party}"
BRPC_URL="${BRPC_URL:-https://atomgit.com/GitHub_Trending/brpc/brpc.git}"
BRPC_TAG="${BRPC_TAG:-1.15.0}"
PROTOBUF_URL="${PROTOBUF_URL:-https://atomgit.com/GitHub_Trending/pr/protobuf.git}"
PROTOBUF_TAG="${PROTOBUF_TAG:-v5.28.3}"
GFLAGS_URL="${GFLAGS_URL:-https://atomgit.com/gh_mirrors/gf/gflags.git}"
GFLAGS_TAG="${GFLAGS_TAG:-v2.2.2}"
LEVELDB_URL="${LEVELDB_URL:-https://atomgit.com/GitHub_Trending/leveldb4/leveldb.git}"
LEVELDB_TAG="${LEVELDB_TAG:-1.23}"
ZLIB_URL="${ZLIB_URL:-https://github.com/madler/zlib.git}"
ZLIB_TAG="${ZLIB_TAG:-v1.3.1}"
OPENSSL_URL="${OPENSSL_URL:-https://atomgit.com/GitHub_Trending/ope/openssl.git}"
OPENSSL_TAG="${OPENSSL_TAG:-openssl-3.3.2}"

# 解析源码目录：显式给出则校验存在；否则下载到 SRC_DIR/<name>（已存在则复用）。
resolve_src() {
    local name="$1" url="$2" tag="$3" src="${4:-}"
    if [[ -n "$src" ]]; then
        if [[ -d "$src" ]]; then
            RESOLVED_SRC="$src"
            return 0
        fi
        echo "ERROR: 源码目录不存在: $src" >&2
        return 1
    fi
    local dest="$SRC_DIR/$name"
    if [[ ! -d "$dest" ]]; then
        echo "  downloading $name @ $tag ..."
        git clone --depth 1 --branch "$tag" "$url" "$dest"
    else
        echo "  reuse existing source: $dest"
    fi
    RESOLVED_SRC="$dest"
}

resolve_src brpc "$BRPC_URL" "$BRPC_TAG" "$BRPC_SRC"
BRPC_SRC="$RESOLVED_SRC"
resolve_src protobuf "$PROTOBUF_URL" "$PROTOBUF_TAG" "$PROTOBUF_SRC"
PROTOBUF_SRC="$RESOLVED_SRC"
resolve_src gflags "$GFLAGS_URL" "$GFLAGS_TAG" "$GFLAGS_SRC"
GFLAGS_SRC="$RESOLVED_SRC"
resolve_src leveldb "$LEVELDB_URL" "$LEVELDB_TAG" "$LEVELDB_SRC"
LEVELDB_SRC="$RESOLVED_SRC"
resolve_src zlib "$ZLIB_URL" "$ZLIB_TAG" "$ZLIB_SRC"
ZLIB_SRC="$RESOLVED_SRC"
resolve_src openssl "$OPENSSL_URL" "$OPENSSL_TAG" "$OPENSSL_SRC"
OPENSSL_SRC="$RESOLVED_SRC"

# protobuf 28 的 CMake 依赖其 git submodule（third_party/abseil-cpp、third_party/utf8_range），
# 浅克隆不会自动拉取，这里补拉；已存在则跳过。
ensure_protobuf_submodules() {
    local src="$1"
    if [[ -f "$src/third_party/abseil-cpp/CMakeLists.txt" && -f "$src/third_party/utf8_range/CMakeLists.txt" ]]; then
        return 0
    fi
    echo "  fetching protobuf submodules (abseil-cpp, utf8_range) ..."
    ( cd "$src" && git submodule update --init --depth 1 --recursive )
}
ensure_protobuf_submodules "$PROTOBUF_SRC"

NPROC="$(nproc 2>/dev/null || echo 4)"
BUILD_ROOT="$OUTPUT_DIR/.cmake-build"
mkdir -p "$OUTPUT_DIR"

# 配置前清理「源码路径已变化」的旧 build 目录，避免 CMake cache 源路径不匹配报错。
cmake_config() {
    local src="$1" build="$2"; shift 2
    src="$(cd "$src" && pwd)"   # 转绝对路径，与 CMakeCache 中 CMAKE_HOME_DIRECTORY 形式一致
    local cache="$build/CMakeCache.txt"
    if [[ -f "$cache" ]]; then
        local cached_src cached_prefix
        cached_src="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$cache")"
        cached_prefix="$(sed -n 's/^CMAKE_INSTALL_PREFIX:PATH=//p' "$cache")"
        if [[ -n "$cached_src" && "$cached_src" != "$src" ]]; then
            echo "  source changed ($cached_src -> $src), cleaning $build"
            rm -rf "$build"
        elif [[ -n "$cached_prefix" && "$cached_prefix" != "$OUTPUT_DIR" ]]; then
            echo "  output dir changed ($cached_prefix -> $OUTPUT_DIR), cleaning $build"
            rm -rf "$build"
        fi
    fi
    cmake -S "$src" -B "$build" "$@"
}

echo "== 依赖源码 =="
echo "  brpc:      $BRPC_SRC"
echo "  protobuf:  $PROTOBUF_SRC"
echo "  gflags:    $GFLAGS_SRC"
echo "  leveldb:   $LEVELDB_SRC"
echo "  zlib:      $ZLIB_SRC"
echo "  openssl:   $OPENSSL_SRC"
echo "  build:     $BUILD_TYPE"
echo "  output:    $OUTPUT_DIR"

# 1. protobuf（共享库，附带 protoc）
echo "[1/7] building protobuf ..."
cmake_config "$PROTOBUF_SRC" "$BUILD_ROOT/protobuf" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_SHARED_LIBS=ON \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${PROTOBUF_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/protobuf" -j"$NPROC"
cmake --install "$BUILD_ROOT/protobuf"

# 2. gflags
echo "[2/7] building gflags ..."
cmake_config "$GFLAGS_SRC" "$BUILD_ROOT/gflags" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${GFLAGS_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/gflags" -j"$NPROC"
cmake --install "$BUILD_ROOT/gflags"

# 3. leveldb（brpc 的 KV 存储依赖）
echo "[3/7] building leveldb ..."
cmake_config "$LEVELDB_SRC" "$BUILD_ROOT/leveldb" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DLEVELDB_BUILD_TESTS=OFF \
    -DLEVELDB_BUILD_BENCHMARKS=OFF \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${LEVELDB_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/leveldb" -j"$NPROC"
cmake --install "$BUILD_ROOT/leveldb"

# 4. zlib（brpc 经由 protobuf 的 gzip 流传递依赖 zlib）
echo "[4/7] building zlib ..."
cmake_config "$ZLIB_SRC" "$BUILD_ROOT/zlib" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${ZLIB_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/zlib" -j"$NPROC"
cmake --install "$BUILD_ROOT/zlib"

# 5. openssl（brpc 的 SSL 依赖，用其自带 ./config + make 构建）
echo "[5/7] building openssl ..."
( cd "$OPENSSL_SRC" && ./config shared --prefix="$OUTPUT_DIR" --openssldir="$OUTPUT_DIR/ssl" no-tests )
make -C "$OPENSSL_SRC" -j"$NPROC"
make -C "$OPENSSL_SRC" install_sw

# 6. brpc（先打 AF_SMC 适配补丁，再以共享库构建）
echo "[6/7] building brpc ..."
if (cd "$BRPC_SRC" && git apply --check "$PATCH" >/dev/null 2>&1); then
    (cd "$BRPC_SRC" && git apply "$PATCH")
    echo "  patch applied: $PATCH"
else
    echo "  WARN: patch 无法自动应用（非 git 树或已应用）。"
    echo "        请确认 brpc 已带 -ubsocket_enable 适配，否则测试无法走 URMA。"
fi
# brpc 1.15.0 的 CMakeLists.txt 会用内部 CMAKE_CPP_FLAGS 直接覆盖 CMAKE_C_FLAGS/CMAKE_CXX_FLAGS，
# 把下方通过 -DCMAKE_C_FLAGS/-DCMAKE_CXX_FLAGS 注入的 -I$OUTPUT_DIR/include 丢掉，
# 导致找不到 google/protobuf/runtime_version.h、gflags/gflags.h 等头文件。
# 这里改成追加而非覆盖，保留用户注入的编译选项；首次打补丁时顺带清理旧的 brpc 构建缓存，
# 避免残留的 find 结果（指向系统 protobuf/gflags）继续被沿用。
if grep -q 'set(CMAKE_CXX_FLAGS "${CMAKE_CPP_FLAGS} -O2' "$BRPC_SRC/CMakeLists.txt"; then
    sed -i 's|set(CMAKE_CXX_FLAGS "${CMAKE_CPP_FLAGS} -O2|set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CPP_FLAGS} -O2|' "$BRPC_SRC/CMakeLists.txt"
    sed -i 's|set(CMAKE_C_FLAGS "${CMAKE_CPP_FLAGS} -O2|set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_CPP_FLAGS} -O2|' "$BRPC_SRC/CMakeLists.txt"
    echo "  patched brpc CMakeLists.txt to preserve user compile flags"
    rm -rf "$BUILD_ROOT/brpc"
fi
cmake_config "$BRPC_SRC" "$BUILD_ROOT/brpc" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBUILD_SHARED_LIBS=ON \
    -DWITH_DEBUG_SYMBOLS=OFF \
    -DBUILD_UNIT_TESTS=OFF \
    -DBUILD_BRPC_TOOLS=OFF \
    -DCMAKE_PREFIX_PATH="$OUTPUT_DIR" \
    -DCMAKE_INCLUDE_PATH="$OUTPUT_DIR/include" \
    -DCMAKE_LIBRARY_PATH="$OUTPUT_DIR/lib;$OUTPUT_DIR/lib64" \
    -DCMAKE_PROGRAM_PATH="$OUTPUT_DIR/bin" \
    -DOPENSSL_ROOT_DIR="$OUTPUT_DIR" \
    -DCMAKE_C_FLAGS="-I$OUTPUT_DIR/include" \
    -DCMAKE_CXX_FLAGS="-I$OUTPUT_DIR/include" \
    -DCMAKE_SHARED_LINKER_FLAGS="-L$OUTPUT_DIR/lib -L$OUTPUT_DIR/lib64" \
    -DCMAKE_EXE_LINKER_FLAGS="-L$OUTPUT_DIR/lib -L$OUTPUT_DIR/lib64" \
    -DCMAKE_INSTALL_PREFIX="$OUTPUT_DIR" \
    ${BRPC_EXTRA_CMAKE_ARGS:-}
cmake --build "$BUILD_ROOT/brpc" -j"$NPROC"
cmake --install "$BUILD_ROOT/brpc"

# 7. 构建示例
echo "[7/7] building brpc_urma example ..."
cmake_config "$SCRIPT_DIR" "$SCRIPT_DIR/build" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBRPC_ROOT="$OUTPUT_DIR" \
    -DGFLAGS_ROOT="$OUTPUT_DIR" \
    -DPROTOBUF_ROOT="$OUTPUT_DIR"
cmake --build "$SCRIPT_DIR/build" -j"$NPROC"

# 8. 构建 ubsocket（LD_PRELOAD 数据面库 libubsocket.so，运行时 dlopen liburma.so）
echo "[8/8] building ubsocket (libubsocket.so) ..."
cmake_config "$UBSOCKET_DIR" "$UBSOCKET_DIR/build" \
    -DBUILD_URMA_DLOPEN_BACKEND=ON \
    ${UBSOCKET_BUILD_TYPE_ARG:-} \
    ${UBSOCKET_EXTRA_CMAKE_ARGS:-}
cmake --build "$UBSOCKET_DIR/build" --target ubsocket_shared -j"$NPROC"

mkdir -p "$OUTPUT_DIR/bin"
cp -f "$SCRIPT_DIR/build/brpc_urma_server" \
      "$SCRIPT_DIR/build/brpc_urma_client" \
      "$OUTPUT_DIR/bin/"

# 9. 统一运行目录：示例可执行文件 + 运行所需全部 .so 合并到同一目录
RUN_DIR="$OUTPUT_DIR/run"
rm -rf "$RUN_DIR"
mkdir -p "$RUN_DIR"
cp -f "$OUTPUT_DIR/bin/brpc_urma_server" \
      "$OUTPUT_DIR/bin/brpc_urma_client" \
      "$RUN_DIR/"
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
echo "    UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=./libubsocket.so ./brpc_urma_server -ubsocket_enable=true -server=0.0.0.0:8000"
echo "    UBS_ALLOWED_PROTOCOL=ub_rm_rtp LD_PRELOAD=./libubsocket.so ./brpc_urma_client -ubsocket_enable=true -server=127.0.0.1:8000"

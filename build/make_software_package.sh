#!/bin/bash
# ***********************************************************************
# Copyright: (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
# script for packaging hcom.
# Build options can be configured through environment variables.
# (1) HCOM_PRODUCT_NAME(optional) => product name(default BeiMing)
# (2) HCOM_PRODUCT_VERSION(optional) => product version(default 24.4)
# (3) HCOM_COMPONENT_VERSION(optional) => hcom version(default 1.0.3)
# (4) HCOM_PACKAGE_PATH(optional) => software package path(default ${HCOM_ROOT_DIR}/dist)
# (5) HCOM_BUILD_RPM(optional, default is off) => build rpm from a source tarball (requires rpm-build and the BuildRequires installed).(on/off)
# (6) HCOM_RPM_VERSION(optional) => rpm Version, default HCOM_COMPONENT_VERSION
# (7) HCOM_RPM_RELEASE(optional) => rpm Release, default ubs-comm.spec rpm_release
# (8) RPM_TOPDIR(optional) => rpmbuild topdir(default ${HOME}/rpmbuild)
# version: 1.0.0
# change log:
# ***********************************************************************
set -e
(set -o pipefail) 2>/dev/null && set -o pipefail

readonly HCOM_LOG_TAG="[$(basename ${0})]"
readonly CURRENT_SCRIPT_DIR=$(cd $(dirname ${0}) && pwd)
readonly HCOM_ROOT_DIR=$(dirname ${CURRENT_SCRIPT_DIR})
readonly HCOM_INSTALL_DIR="${HCOM_ROOT_DIR}/dist/hcom"
readonly HCOM_INSTALL_TRACER_DIR="${HCOM_ROOT_DIR}/dist/hcom_3rdparty/hcom_tracer"
readonly HCOM_TRACER_TOOL="${HCOM_ROOT_DIR}/test/hcom/tools/hcom_tracer/build/htracer_cli"
readonly HCOM_COMPONENT_NAME="hcom"
readonly HCOM_BUILD_TIME=$(date "+%Y-%m-%d %Z")
readonly HCOM_BUILD_OS_TYPE=$(uname -s)
readonly HCOM_BUILD_OS_ARCH=$(uname -m)

function show_help() {
    echo "Usage: $0 [OPTION]"
    echo "Build the project with specified options."
    echo "Options:"
    echo "    -t, --type TYPE       Set build type. debug/release"
}

# 编译类型通过环境变量 HCOM_BUILD_TYPE 和命令行参数 -t 二选一，如果两者都提供了，
# 则优先使用命令行参数。
HCOM_BUILD_TYPE="release"

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        -t|--type) HCOM_BUILD_TYPE="${2,,}"; shift ;;
        *) echo "Unknown parameter passed: $1"; show_help; exit 1 ;;
    esac
    shift
done

[[ ! -d "${HCOM_INSTALL_DIR}" ]] && echo "${HCOM_LOG_TAG} HCOM install directory(${HCOM_INSTALL_DIR}) does not exist." && exit 1
echo "${HCOM_LOG_TAG} HCOM install directory: ${HCOM_INSTALL_DIR}"

# ****************************************
# make HCOM software package
# ****************************************
[[ -z "${HCOM_PRODUCT_NAME}" ]] && HCOM_PRODUCT_NAME="BeiMing"
[[ -z "${HCOM_PRODUCT_VERSION}" ]] && HCOM_PRODUCT_VERSION="24.4"
[[ -z "${HCOM_COMPONENT_VERSION}" ]] && HCOM_COMPONENT_VERSION="1.0.3"
[[ -z "${HCOM_PACKAGE_PATH}" ]] && HCOM_PACKAGE_PATH="${HCOM_ROOT_DIR}/dist"
[[ -z "${HCOM_BUILD_OS_ARCH}" ]] && HCOM_BUILD_OS_ARCH="aarch64"
# prepare HCOM software package directory
# hcom is published by BoostKit
cd "${HCOM_PACKAGE_PATH}"

if [[ -z "${OS}" || -z "${HCOM_BUILD_OS_ARCH}" ]]; then
    echo "${HCOM_LOG_TAG} env OS or env ARCH is empty!"
    HCOM_PACKAGE_NAME="BoostKit-${HCOM_COMPONENT_NAME}_${HCOM_COMPONENT_VERSION}_${HCOM_BUILD_OS_ARCH}"
else
    HCOM_PACKAGE_NAME="BoostKit-${HCOM_COMPONENT_NAME}_${HCOM_COMPONENT_VERSION}_${OS}_${HCOM_BUILD_OS_ARCH}"
fi

[[ -n "${HCOM_PACKAGE_NAME}" ]] && rm -rf "${HCOM_PACKAGE_NAME}"
mkdir -p "${HCOM_PACKAGE_NAME}"

# drop securec
rm -rf "${HCOM_INSTALL_DIR}/lib/securec"

# copy HCOM build dist
cp -r "${HCOM_INSTALL_DIR}" "${HCOM_PACKAGE_NAME}"

# check whether build tools perf only release type, default is OFF
HCOM_BUILD_TOOLS_PERF=${HCOM_BUILD_TOOLS_PERF:-off}
if [[ "${HCOM_BUILD_TOOLS_PERF,,}" == "on" && "${HCOM_BUILD_TYPE,,}" == "release" ]]; then
    bash "${HCOM_ROOT_DIR}/build/build_tools_perf.sh"
    # copy hcom_perf
    cp "${HCOM_ROOT_DIR}/test/hcom/tools/perf_test/build/hcom_perf" "${HCOM_PACKAGE_NAME}"/hcom/
    echo "${HCOM_LOG_TAG} hcom build tools perf success: ${HCOM_BUILD_TOOLS_PERF}"
fi

# check whether enable htracer_cli, default is off.
#HCOM_BUILD_HTRACER_CLI="${HCOM_BUILD_HTRACER_CLI:-off}"
echo "${HCOM_LOG_TAG} hcom build htracer_cli: ${HCOM_BUILD_HTRACER}"
if [[ "${HCOM_BUILD_HTRACER,,}" == "on" ]]; then
    bash "${HCOM_ROOT_DIR}/build/build_htracer_cli.sh"

    if [ ! -d "$HCOM_INSTALL_TRACER_DIR" ]; then
         mkdir -p "$HCOM_INSTALL_TRACER_DIR"
    fi
    # copy htracer_cli to dist
    cp "${HCOM_TRACER_TOOL}" "${HCOM_INSTALL_TRACER_DIR}"/

    if [ ! -d "${HCOM_PACKAGE_NAME}/hcom/bin" ]; then
         mkdir -p "${HCOM_PACKAGE_NAME}/hcom/bin"
    fi
    # copy htracer_cli software package
    cp -r "${HCOM_TRACER_TOOL}" "${HCOM_PACKAGE_NAME}/hcom/bin"
fi


# generate version info
VERSION_FILE="${HCOM_PACKAGE_PATH}/${HCOM_PACKAGE_NAME}/version.property"
echo "# Copyright: (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.

# product info
product_name=@HCOM_PRODUCT_NAME@
product_version=@HCOM_PRODUCT_VERSION@

# component info
component_name=@HCOM_COMPONENT_NAME@
component_version=@HCOM_COMPONENT_VERSION@

# build info
build_time=@HCOM_BUILD_TIME@
build_ostype=@HCOM_BUILD_OS_TYPE@
build_osarch=@HCOM_BUILD_OS_ARCH@

" > "${VERSION_FILE}"

REQUIRED_VARS=("HCOM_PRODUCT_NAME" "HCOM_PRODUCT_VERSION" "HCOM_COMPONENT_NAME" "HCOM_COMPONENT_VERSION"
    "HCOM_BUILD_TIME" "HCOM_BUILD_OS_TYPE" "HCOM_BUILD_OS_ARCH")
for var in "${REQUIRED_VARS[@]}"; do
    [[ -z "${!var}" ]] && echo "${HCOM_LOG_TAG} missing environment: $var" && exit 1
    sed -i "s/@$var@/${!var}/g" "${VERSION_FILE}"
done
chmod 600 "${VERSION_FILE}"
echo "${HCOM_LOG_TAG} generate HCOM version info done"

# make HCOM software package
tar -czf "${HCOM_PACKAGE_NAME}.tar.gz" "${HCOM_PACKAGE_NAME}" 
echo "${HCOM_LOG_TAG} make HCOM software package done.(${HCOM_PACKAGE_PATH}/${HCOM_PACKAGE_NAME}.tar.gz)"

# check whether enable build rpm, default is off.
if [[ "${HCOM_BUILD_RPM,,}" != "on" ]]; then
    exit 0
fi

if ! command -v rpmbuild >/dev/null 2>&1; then
    echo "${HCOM_LOG_TAG} rpmbuild command not found." >&2
    exit 1
fi

# ubs-comm.spec is a source-build spec: Source0 is a source tarball, %build runs build.sh,
# and %install reads the build tree's dist/ directory. The BoostKit binary package
# generated above cannot be used as the RPM source, so create a source tarball here.
# ubs-comm.spec assumes the rpmbuild tree already exists in the build repository
# because its pipeline prepares it. This script is run directly by users, so create
# the complete tree explicitly (RPM_TOPDIR can override the default).
RPM_TOP_DIR="${RPM_TOPDIR:-${HOME}/rpmbuild}"
RPM_SOURCE_DIR="${RPM_TOP_DIR}/SOURCES"
RPM_SOURCE_TAR="${RPM_SOURCE_DIR}/ubs-comm.tar.gz"
mkdir -p "${RPM_TOP_DIR}/BUILD" \
         "${RPM_TOP_DIR}/BUILDROOT" \
         "${RPM_TOP_DIR}/RPMS" \
         "${RPM_TOP_DIR}/SOURCES" \
         "${RPM_TOP_DIR}/SPECS" \
         "${RPM_TOP_DIR}/SRPMS"

cd "${HCOM_ROOT_DIR}"
rm -f "${RPM_SOURCE_TAR}"
tar --exclude='./.git' \
    --exclude='./.git/*' \
    --exclude='./dist' \
    --exclude='./dist/*' \
    --exclude='./tmp_build_dir' \
    --exclude='./tmp_build_dir/*' \
    --exclude='./out' \
    --exclude='./out/*' \
    --exclude='./Testing' \
    --exclude='./Testing/*' \
    --exclude='./build_qbuf_tool' \
    --exclude='./build_qbuf_tool/*' \
    --exclude='./src/ubsocket/build' \
    --exclude='./src/ubsocket/build/*' \
    --exclude='./src/hcom/umq/build' \
    --exclude='./src/hcom/umq/build/*' \
    --exclude='./test/hcom/tools/*/build' \
    --exclude='./test/hcom/tools/*/build/*' \
    --exclude='./bazel-*' \
    --exclude='./bazel-*/*' \
    --exclude='*.rpm' \
    -czf "${RPM_SOURCE_TAR}" .

# Source0 is %{package_name}.tar.gz and the spec derives %{_builddir}/%{package_name},
# so package_name must stay at its default (ubs-comm); do not pass package_name here.
rpmbuild_args=(--define "_topdir ${RPM_TOP_DIR}" -ba ubs-comm.spec)

RPM_VERSION="${HCOM_RPM_VERSION:-${HCOM_COMPONENT_VERSION}}"
if [[ -n "${RPM_VERSION}" ]]; then
    rpmbuild_args+=(--define "rpm_version ${RPM_VERSION}")
fi

if [[ -n "${HCOM_RPM_RELEASE}" ]]; then
    rpmbuild_args+=(--define "rpm_release ${HCOM_RPM_RELEASE}")
fi

# 根据构建类型添加调试信息选项
if [[ "${HCOM_BUILD_TYPE,,}" == "debug" ]]; then
    rpmbuild_args+=(--define "_build_type debug")
fi

# 添加特定于 Java SDK 的选项
if [[ "${HCOM_BUILD_JAVA_SDK,,}" == "on" ]]; then
    rpmbuild_args+=(--with java_compile)
fi

# 根据是否需要性能工具包决定是否包含 hcom_perf
if [[ "${HCOM_BUILD_TYPE,,}" == "release" && "${HCOM_BUILD_TOOLS_PERF,,}" == "on" ]]; then
    rpmbuild_args+=(--define "_with_hcom_perf 1")
fi

# Pass the options that %build's build.sh reads. HCOM_BUILD_RPM is forced to off
# inside the spec to avoid recursing back into rpmbuild.
HCOM_COMPONENT_VERSION="${HCOM_COMPONENT_VERSION}" \
HCOM_BUILD_TOOLS_PERF="${HCOM_BUILD_TOOLS_PERF:-off}" \
HCOM_BUILD_JAVA_SDK="${HCOM_BUILD_JAVA_SDK:-off}" \
rpmbuild "${rpmbuild_args[@]}"

cp "${RPM_TOP_DIR}/RPMS/${HCOM_BUILD_OS_ARCH}"/ubs-comm-*.rpm "${HCOM_ROOT_DIR}/dist/"
cp "${RPM_TOP_DIR}/SRPMS"/ubs-comm-*.src.rpm "${HCOM_ROOT_DIR}/dist/"
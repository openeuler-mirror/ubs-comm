#!/usr/bin/env bash
###########################################################################
# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
# ubs-comm is licensed under the Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
#
# Bazel workspace status script -- release metadata (build stamping)
#
# Invoked automatically through --workspace_status_command in .bazelrc; do not run it by hand.
# It injects the release commit and the release time into the Bazel workspace status, which
# src/BUILD.bazel:generate_ubs_build_stamp then writes into build_stamp.h, and which
# "golden -v" / ubsocket_version() finally print.
#
# Output format: one "KEY VALUE" pair per line (split on the first space). Bazel files them
# by key:
#   bazel-out/stable-status.txt    -- keys carrying the STABLE_ prefix
#   bazel-out/volatile-status.txt  -- all other keys
#
# Key semantics (whether a key affects the cache, and whether actions rerun):
#   STABLE_*   part of the action key: a changed value reruns the actions that depend on it.
#              Both keys here use STABLE_ so that the build time / commit printed by
#              "golden -v" is the real value of this release; the cost is that the stamp
#              genrule reruns on every release (1 TU rebuilt plus a relink).
#   non STABLE_ not part of the action key: actions do not rerun and may read a stale value.
#
# Without git (for example when releasing from a source tarball) the commit is unknown and
# the build is unaffected.
###########################################################################
set -u

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

commit="unknown"
if command -v git > /dev/null 2>&1; then
    if resolved_commit="$(git -C "${workspace_root}" rev-parse HEAD 2> /dev/null)"; then
        if [ -n "${resolved_commit}" ]; then
            commit="${resolved_commit}"
        fi
    fi
fi

# Record the release time in Asia/Shanghai together with the +0800 offset: it then reads as
# the very moment of the release, with no timezone conversion needed later.
# The fixed TZ makes developer machines and CI machines (possibly running in UTC containers)
# print the same local time; drop the TZ=Asia/Shanghai prefix to follow the build host zone.
# Output looks like 2026-12-01 10:05:02 +0800 (%z is POSIX, no coreutils version dependency).
build_time="$(TZ=Asia/Shanghai date "+%Y-%m-%d %H:%M:%S %z")"

echo "STABLE_GIT_COMMIT ${commit}"
echo "STABLE_BUILD_TIME ${build_time}"

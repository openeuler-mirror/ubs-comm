/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
// Bazel release: src/BUILD.bazel:generate_ubs_build_stamp generates build_stamp.h from
// bazel-out/stable-status.txt, defining UBS_GIT_LAST_COMMIT (bare token) and UBS_BUILD_TIME
// (string literal).
//
// The generated header is deliberately included before this module's own header -- the only
// exception to the "own header first" rule in this file: ubsocket_version.h provides the
// fallbacks through #ifndef and the first definition wins, so a key missing from the status
// script degrades gracefully instead of leaving the bare macro name in the string. The macros
// are expanded only at UBS_LIB_VERSION_FULL (in the function below), so the ordering does not
// change the semantics.
#ifdef UBS_USE_BUILD_STAMP
#include "ubs_build_stamp/build_stamp.h"
#endif

#include "common/ubsocket_version.h"

namespace ock {
namespace ubs {
/**
 * @brief Full version string (including the release time and the commit), used by "golden -v"
 *        and ubsocket_version()
 *
 * Deliberately a TU of its own: this file is the only one that includes the generated
 * build_stamp.h, so a new release timestamp recompiles just this file plus the link instead of
 * the whole library; and being the single definition repository-wide, ubsocket_version() and
 * "golden -v" can never print different strings.
 */
UBS_API const char *BuildVersionFull() noexcept
{
    return UBS_LIB_VERSION_FULL;
}
} // namespace ubs
} // namespace ock

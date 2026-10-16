/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#ifndef UBS_COMM_PKG_POST_H
#define UBS_COMM_PKG_POST_H

#include "common/ubsocket_global_setting.h"
#include "profiling/ubsocket_prof.h"

#include <cstdint>

namespace ock {
namespace ubs {

struct PKGPostData {
    uint64_t start_time = 0;
    uint32_t seg_num = 0;
    uint32_t small_max = 0;
    uint32_t large_loop = 0;
    uint32_t small_loop = 0;
    uint32_t small_coalesce = 0;
    uint32_t post_count = 0;
    uint32_t accepted_count = 0;
    uint64_t time_interval = 0;

    int Format(char *buf, size_t size) const;
};

extern thread_local PKGPostData tl_pkgPostData;

#define PKG_POST_START() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData = PKGPostData{}; \
        tl_pkgPostData.start_time = ubsocket_get_timeNs(); \
    } \
} while (0)

#define PKG_POST_SET_SEG_INFO(segNum, smallMax) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.seg_num = (segNum); \
        tl_pkgPostData.small_max = (smallMax); \
    } \
} while (0)

#define PKG_POST_INC_LARGE_LOOP() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.large_loop++; \
    } \
} while (0)

#define PKG_POST_SET_SMALL_INFO(smallCoalesce) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.small_loop++; \
        tl_pkgPostData.small_coalesce = (smallCoalesce); \
    } \
} while (0)

#define PKG_POST_SET_POST_COUNT(count) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.post_count = (count); \
    } \
} while (0)

#define PKG_POST_SET_ACCEPTED_COUNT(count) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.accepted_count = (count); \
    } \
} while (0)

#define PKG_POST_RECORD(point) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_pkgPostData.time_interval = ubsocket_get_timeNs() - tl_pkgPostData.start_time; \
        StageRecord((point), tl_pkgPostData); \
    } \
} while (0)

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_PKG_POST_H

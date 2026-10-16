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

#include "profiling/stage/ubsocket_pkg_post.h"

#include <cstdio>

namespace ock {
namespace ubs {

thread_local PKGPostData tl_pkgPostData{};

int PKGPostData::Format(char *buf, size_t size) const
{
    constexpr size_t MIN_SIZE = 320;
    if (size < MIN_SIZE) {
        return 0;
    }
    return snprintf(buf, size,
                    "start time=%llu, seg_num=%u, small_max=%u, large_loop=%u, small_loop=%u, "
                    "small_coalesce=%u, post_count=%u, accepted_count=%u, interval time=%llu",
                    static_cast<unsigned long long>(start_time / 1000),
                    seg_num, small_max, large_loop, small_loop, small_coalesce,
                    post_count, accepted_count,
                    static_cast<unsigned long long>(time_interval / 1000));
}

} // namespace ubs
} // namespace ock

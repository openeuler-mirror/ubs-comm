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

#include "profiling/stage/ubsocket_process_event.h"

#include <cstdio>

namespace ock {
namespace ubs {

thread_local ProcessEventData tl_processEventData{};
thread_local uint64_t tl_epollWaitStartNs = 0;

int ProcessEventData::Format(char *buf, size_t size) const
{
    constexpr size_t MIN_SIZE = 448;
    if (size < MIN_SIZE) {
        return 0;
    }
    return snprintf(buf, size,
                    "start time=%llu, epoll_wait_start=%llu, share_jfr_loop_round=%llu, "
                    "tx_and_timer_loop_round=%llu, post_read_loop=%llu, poll_num=%u, "
                    "interval time=%llu, event=%llu",
                    static_cast<unsigned long long>(event_start_time / 1000),
                    static_cast<unsigned long long>(epoll_wait_start_time / 1000),
                    static_cast<unsigned long long>(share_jfr_loop_round),
                    static_cast<unsigned long long>(tx_and_timer_loop_round),
                    static_cast<unsigned long long>(post_read_loop),
                    poll_num,
                    static_cast<unsigned long long>(time_interval / 1000),
                    static_cast<unsigned long long>(epoll_event_type));
}

} // namespace ubs
} // namespace ock

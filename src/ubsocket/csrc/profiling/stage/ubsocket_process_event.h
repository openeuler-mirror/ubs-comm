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
#ifndef UBS_COMM_PROCESS_EVENT_H
#define UBS_COMM_PROCESS_EVENT_H

#include "common/ubsocket_global_setting.h"
#include "profiling/ubsocket_prof.h"

#include <cstdint>

namespace ock {
namespace ubs {

struct ProcessEventData {
    uint64_t event_start_time = 0;
    uint64_t epoll_wait_start_time = 0; /* timestamp of the epoll_wait wakeup that delivered this event */
    uint64_t epoll_event_type = 0;
    uint64_t share_jfr_loop_round = 0;
    uint64_t tx_and_timer_loop_round = 0;
    uint64_t post_read_loop = 0;
    uint32_t poll_num = 0;
    uint64_t time_interval = 0;

    int Format(char *buf, size_t size) const;
};

extern thread_local ProcessEventData tl_processEventData;
extern thread_local uint64_t tl_epollWaitStartNs;

/* Stamp the epoll_wait wakeup timestamp. Called once per epoll_wait batch
 * (before the per-event PROC_EVENT_START); PROC_EVENT_START inherits it so
 * every event of the batch reports the same absolute wakeup time. */
#define PROC_EVENT_EPOLL_WAIT_START() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_epollWaitStartNs = ubsocket_get_timeNs(); \
    } \
} while (0)

#define PROC_EVENT_START(eventType) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_processEventData = ProcessEventData{}; \
        tl_processEventData.event_start_time = ubsocket_get_timeNs(); \
        tl_processEventData.epoll_wait_start_time = tl_epollWaitStartNs; \
        tl_processEventData.epoll_event_type = (eventType); \
    } \
} while (0)

#define PROC_EVENT_INC_SHARE_JFR_ROUND() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_processEventData.share_jfr_loop_round++; \
    } \
} while (0)

#define PROC_EVENT_INC_TX_AND_TIMER_ROUND() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_processEventData.tx_and_timer_loop_round++; \
    } \
} while (0)

#define PROC_EVENT_INC_POST_READ_LOOP() do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED) { \
        tl_processEventData.post_read_loop++; \
    } \
} while (0)

/* PROC_EVENT_RECORD: record only if PROC_EVENT_START was called on this
 * thread. event_start_time == 0 means this thread entered the path without
 * a matching PROC_EVENT_START (e.g. application thread calling PollUmqTx
 * via writev, or a non-runner thread invoking RxPollQuantum), so the
 * time_interval would be meaningless — skip it. */
#define PROC_EVENT_RECORD(point, pollNum) do { \
    if (GlobalSetting::UBS_TMP_LOG_ENABLED && tl_processEventData.event_start_time != 0) { \
        tl_processEventData.time_interval = ubsocket_get_timeNs() - tl_processEventData.event_start_time; \
        tl_processEventData.poll_num = (pollNum); \
        StageRecord((point), tl_processEventData); \
    } \
} while (0)

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_PROCESS_EVENT_H

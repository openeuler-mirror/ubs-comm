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
#ifndef UBS_COMM_STAGE_H
#define UBS_COMM_STAGE_H

#include "profiling/stage/ubsocket_process_event.h"
#include "profiling/stage/ubsocket_pkg_post.h"

namespace ock {
namespace ubs {

enum StagePoint : uint16_t {
    STAGE_POINT_PROC_EVENT_SHARE_JFR = 0,
    STAGE_POINT_PROC_EVENT_TX_AND_TIMER,
    STAGE_POINT_POST_HANDLE_SMALL_LOOP,
    STAGE_POINT_POST_HANDLE_LARGE_LOOP,
    STAGE_POINT_POST_PRE_UMQ_POST,
    STAGE_POINT_POST_AFTER_UMQ_POST,
    STAGE_POINT_COUNT
};

extern const char *const StagePointNames[];

void StageRecord(uint16_t path, const ProcessEventData &data);
void StageRecord(uint16_t point, const PKGPostData &data);
void StageStart();

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_STAGE_H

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

#include "profiling/stage/ubsocket_stage.h"

#include <atomic>
#include <chrono>
#include <pthread.h>
#include <thread>

#include "common/ubsocket_logger.h"

namespace ock {
namespace ubs {

constexpr uint32_t STAGE_POINT_SLOT_COUNT = 10000;

const char *const StagePointNames[] = {
    "ProcEventShareJfr",
    "ProcEventTxAndTimer",
    "PostHandleSmallLoop",
    "PostHandleLargeLoop",
    "PostPreUmqPost",
    "PostAfterUmqPost",
};

struct StagePointSlot {
    StagePoint point{static_cast<StagePoint>(0)};
    union {
        ProcessEventData PEData;
        PKGPostData      PostData;
    } point_data;
};

static StagePointSlot g_StagePointData[STAGE_POINT_SLOT_COUNT] = {};
static std::atomic<uint64_t> g_write_idx{0};
static std::atomic<uint64_t> g_drain_idx{0};
static std::atomic<uint64_t> g_drop_count{0};
/* 保证 dump 线程只启动一次；线程启动后常驻（空闲时休眠），
 * 支持运行期通过 CLI 反复 enable/disable stage profiling */
static std::atomic<bool> g_dump_thread_running{false};

static bool IsPostPoint(uint16_t p)
{
    return p >= STAGE_POINT_POST_HANDLE_SMALL_LOOP && p <= STAGE_POINT_POST_AFTER_UMQ_POST;
}

static void StageDumpThread()
{
    pthread_setname_np(pthread_self(), "ubs_stage_dump");
    constexpr size_t BATCH_BUF_SIZE = 1024;
    constexpr auto DRAIN_INTERVAL = std::chrono::milliseconds(200);
    char line[512];
    char batchBuf[BATCH_BUF_SIZE];
    uint64_t last_drop = 0;
    for (;;) {
        std::this_thread::sleep_for(DRAIN_INTERVAL);
        uint64_t writeIdx = g_write_idx.load(std::memory_order_acquire);
        uint64_t drainIdx = g_drain_idx.load(std::memory_order_acquire);
        if (drainIdx >= writeIdx) {
            /* 线程不退出：disabled 时仅休眠，等待下次 enable 继续落盘 */
            continue;
        }
        uint64_t count = writeIdx - drainIdx;
        int len = 0;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t slot = (drainIdx + i) % STAGE_POINT_SLOT_COUNT;
            const auto &s = g_StagePointData[slot];
            uint16_t p = static_cast<uint16_t>(s.point);
            g_drain_idx.fetch_add(1, std::memory_order_acq_rel);
            if (p >= STAGE_POINT_COUNT) {
                continue;
            }

            int line_len = snprintf(line, sizeof(line), "\n=====point=%s, ", StagePointNames[p]);
            if (IsPostPoint(p)) {
                line_len += s.point_data.PostData.Format(line + line_len, sizeof(line) - line_len);
            } else {
                line_len += s.point_data.PEData.Format(line + line_len, sizeof(line) - line_len);
            }

            if (line_len <= 0 || static_cast<size_t>(line_len) >= BATCH_BUF_SIZE - len) {
                UBS_VLOG_INFO("%.*s", len, batchBuf);
                len = 0;
            }
            len += snprintf(batchBuf + len, BATCH_BUF_SIZE - len, "%.*s", line_len, line);
        }
        if (len > 0) {
            UBS_VLOG_INFO("%.*s", len, batchBuf);
        }

        uint64_t cur_drop = g_drop_count.load(std::memory_order_relaxed);
        if (cur_drop != last_drop) {
            UBS_VLOG_WARN("stage_drop=%llu since last report, total_drop=%llu",
                static_cast<unsigned long long>(cur_drop - last_drop),
                static_cast<unsigned long long>(cur_drop));
            last_drop = cur_drop;
        }
    }
}

void StageStart()
{
    /* 幂等：init 时启动或 CLI enable 时启动都只创建一次 dump 线程 */
    bool expected = false;
    if (!g_dump_thread_running.compare_exchange_strong(expected, true)) {
        return;
    }
    std::thread(StageDumpThread).detach();
}

void StageRecord(uint16_t path, const ProcessEventData &data)
{
    uint64_t writeIdx = g_write_idx.load(std::memory_order_acquire);
    uint64_t drainIdx = g_drain_idx.load(std::memory_order_acquire);
    if (writeIdx - drainIdx >= STAGE_POINT_SLOT_COUNT) {
        g_drop_count.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t slot = writeIdx % STAGE_POINT_SLOT_COUNT;
    g_StagePointData[slot].point = static_cast<StagePoint>(path);
    g_StagePointData[slot].point_data.PEData = data;
    g_write_idx.store(writeIdx + 1, std::memory_order_release);
}

void StageRecord(uint16_t point, const PKGPostData &data)
{
    uint64_t writeIdx = g_write_idx.load(std::memory_order_acquire);
    uint64_t drainIdx = g_drain_idx.load(std::memory_order_acquire);
    if (writeIdx - drainIdx >= STAGE_POINT_SLOT_COUNT) {
        g_drop_count.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t slot = writeIdx % STAGE_POINT_SLOT_COUNT;
    g_StagePointData[slot].point = static_cast<StagePoint>(point);
    g_StagePointData[slot].point_data.PostData = data;
    g_write_idx.store(writeIdx + 1, std::memory_order_release);
}

} // namespace ubs
} // namespace ock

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
#include "urma_resource_reaper.h"

#include <pthread.h>
#include <utility>

#include "common/ubsocket_logger.h"

namespace ock {
namespace ubs {
namespace urma {

UrmaResourceReaper &UrmaResourceReaper::Instance()
{
    /*
     * Intentionally leaked: the reaper may hold tasks referencing the urma api/allocator, whose
     * static destruction order is unspecified. Explicit lifecycle management is done by
     * UrmaBackend::Init()/UnInitInner(); never rely on static destruction to drain the queue.
     */
    static UrmaResourceReaper *instance = new UrmaResourceReaper();
    return *instance;
}

UrmaResourceReaper::~UrmaResourceReaper()
{
    Stop();
}

void UrmaResourceReaper::Start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }
    stopping_ = false;
    thread_ = std::thread(&UrmaResourceReaper::Run, this);
    started_ = true;
    UBS_VLOG_DEBUG("urma resource reaper started");
}

void UrmaResourceReaper::Stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            return;
        }
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    /* RunInThread drains the queue before exiting; this is a defensive sweep for tasks which
     * could only be enqueued by a racing Submit() during the stop window. */
    std::deque<std::function<void()>> leftovers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        leftovers.swap(tasks_);
        started_ = false;
        stopping_ = false;
    }
    for (auto &task : leftovers) {
        if (task) {
            task();
        }
    }
    UBS_VLOG_DEBUG("urma resource reaper stopped");
}

void UrmaResourceReaper::Submit(std::function<void()> task)
{
    if (!task) {
        return;
    }
    bool run_inline = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_ && !stopping_) {
            tasks_.push_back(std::move(task));
        } else {
            /* No worker available: execute inline (outside the lock) to guarantee destruction
             * rather than leak. */
            run_inline = true;
        }
    }
    if (run_inline) {
        task();
        return;
    }
    cv_.notify_one();
}

void UrmaResourceReaper::Run()
{
    (void)pthread_setname_np(pthread_self(), "ubs_reaper");
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stopping_ || !tasks_.empty(); });
            if (tasks_.empty()) {
                if (stopping_) {
                    break;
                }
                continue;
            }
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        if (task) {
            task();
        }
    }
    UBS_VLOG_DEBUG("urma resource reaper thread exiting");
}

} // namespace urma
} // namespace ubs
} // namespace ock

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
#include <algorithm>
#include <exception>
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
    /* Run drains the queue before exiting; this is a defensive sweep for tasks which
     * could only be enqueued by a racing Submit() during the stop window. */
    std::deque<Task> leftovers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        leftovers.swap(tasks_);
        started_ = false;
        stopping_ = false;
    }
    for (auto &task : leftovers) {
        if (task.fn) {
            task.fn();
        }
    }
    UBS_VLOG_DEBUG("urma resource reaper stopped");
}

void UrmaResourceReaper::Submit(std::function<void()> task)
{
    SubmitDelayed(std::move(task), std::chrono::milliseconds::zero());
}

void UrmaResourceReaper::SubmitDelayed(std::function<void()> task, std::chrono::milliseconds delay)
{
    EnqueueOrRun(std::move(task), delay, std::chrono::milliseconds::zero());
}

void UrmaResourceReaper::SubmitPeriodic(std::function<void()> task, std::chrono::milliseconds interval)
{
    EnqueueOrRun(std::move(task), interval, interval);
}

void UrmaResourceReaper::EnqueueOrRun(std::function<void()> task, std::chrono::milliseconds delay,
                                      std::chrono::milliseconds interval)
{
    if (!task) {
        return;
    }
    bool enqueued = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_ && !stopping_) {
            try {
                tasks_.push_back(Task{task, std::chrono::steady_clock::now() + delay, interval});
                enqueued = true;
            } catch (const std::exception &error) {
                /* the task runs inline below instead of being dropped. */
                UBS_VLOG_WARN("Failed to enqueue URMA resource reaper task (%s); executing it inline to avoid "
                              "leaking URMA resources",
                              error.what());
            }
        }
    }
    if (!enqueued) {
        /* run inline to guarantee the task executes rather than leaks.*/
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
                break;
            }

            auto ready = tasks_.begin();
            if (!stopping_) {
                const auto now = std::chrono::steady_clock::now();
                auto nextReady = ready->ready_at;
                for (; ready != tasks_.end() && ready->ready_at > now; ++ready) {
                    nextReady = std::min(nextReady, ready->ready_at);
                }
                if (ready == tasks_.end()) {
                    // Recheck deadlines when a new task arrives.
                    cv_.wait_until(lock, nextReady);
                    continue;
                }
            }
            const auto interval = ready->interval;
            task = std::move(ready->fn);
            tasks_.erase(ready);
            if (!stopping_ && interval > std::chrono::milliseconds::zero()) {
                try {
                    tasks_.push_back(Task{task, std::chrono::steady_clock::now() + interval, interval});
                } catch (const std::exception &error) {
                    UBS_VLOG_ERR("Re-arming a recurring resource reaper task failed (%s); the recurring chain stops "
                                 "until it is scheduled again",
                                 error.what());
                }
            }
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

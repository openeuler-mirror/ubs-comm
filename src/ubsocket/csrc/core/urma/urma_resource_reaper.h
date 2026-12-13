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
#ifndef UBS_COMM_URMA_RESOURCE_REAPER_H
#define UBS_COMM_URMA_RESOURCE_REAPER_H

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace ock {
namespace ubs {
namespace urma {

/*
 * Dedicated reaper for heavyweight URMA resource destruction (jetty/jfr/jfs delete, segment
 * unimport, 256KB direct_release). Connection teardown normally happens on the upper layer's
 * thread (in brpc: a bthread worker). Doing the destroy inline there can occupy a worker for
 * hundreds of milliseconds and starve the epoll/read workers, delaying unrelated connections.
 * The socket destructor therefore detaches its transport resources and submits them here; a
 * single dedicated thread serializes/rate-limits the actual destroy.
 *
 * Lifecycle: Start() in UrmaBackend::Init(), Stop() (drain + join) at the beginning of
 * UrmaBackend::UnInitInner(), while urma api/context/allocator are still alive. Submit() falls
 * back to inline execution when the worker is not running (unit tests / before init / after
 * uninit) so resources are never leaked.
 */
class UrmaResourceReaper {
public:
    static UrmaResourceReaper &Instance();

    void Start();
    void Stop();
    void Submit(std::function<void()> task);
    // Shutdown drains delayed tasks without waiting for their deadlines.
    void SubmitDelayed(std::function<void()> task, std::chrono::milliseconds delay);
    void SubmitPeriodic(std::function<void()> task, std::chrono::milliseconds interval);

private:
    UrmaResourceReaper() = default;
    ~UrmaResourceReaper();
    UrmaResourceReaper(const UrmaResourceReaper &) = delete;
    UrmaResourceReaper &operator=(const UrmaResourceReaper &) = delete;

    void Run();
    void EnqueueOrRun(std::function<void()> task, std::chrono::milliseconds delay,
        std::chrono::milliseconds interval);

    struct Task {
        std::function<void()> fn;
        std::chrono::steady_clock::time_point ready_at;
        std::chrono::milliseconds interval{std::chrono::milliseconds::zero()};
    };

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    std::thread thread_;
    bool started_{false};
    bool stopping_{false};
};

} // namespace urma
} // namespace ubs
} // namespace ock

#endif // UBS_COMM_URMA_RESOURCE_REAPER_H

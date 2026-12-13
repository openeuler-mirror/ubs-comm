/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef UBS_COMM_STAT_EXPORT_WORKER_H
#define UBS_COMM_STAT_EXPORT_WORKER_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace ock {
namespace ubs {

class StatExportWorker final {
public:
    static void Start(uint64_t intervalSeconds, const std::string &outputDir);
    static void Stop();

private:
    StatExportWorker() = default;
    ~StatExportWorker();

    static StatExportWorker &Instance();
    void StopWorker();
    void Run();
    void ExportStatFiles();
    void CreateDirectory(const std::string &path);
    void OutputStat(const std::string &stem, const char *extension, const std::string &text);
    bool AppendStat(const std::string &stem, const char *extension, const std::string &text);
    void ArchiveStatFiles(const std::string &stem, const char *extension);
    void LogFailure(const std::string &error);

    uint64_t interval_seconds_ = 0;
    std::string output_dir_;
    std::atomic<bool> running_{false};
    std::thread event_loop_;
    std::mutex lifecycle_mutex_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::chrono::steady_clock::time_point next_error_log_{};
};

} // namespace ubs
} // namespace ock

#endif // UBS_COMM_STAT_EXPORT_WORKER_H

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

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/ubsocket_logger.h"
#include "common/ubsocket_scope_exit.h"
#include "core/urma/urma_backend.h"
#include "profiling/statistics/stat_export_worker.h"
#include "under_api/dl_libc_api.h"

#include <gtest/gtest.h>

namespace ock {
namespace ubs {
namespace {
std::mutex g_logMutex;
std::vector<std::string> g_errors;

void CaptureError(int level, const char *message, const char *, int)
{
    if (level == LEVEL_ERR) {
        std::lock_guard<std::mutex> guard(g_logMutex);
        g_errors.emplace_back(message);
    }
}

class TestStatExportWorker : public testing::Test {
protected:
    void SetUp() override
    {
        char directory[] = "/tmp/ubstat-export-test-XXXXXX";
        ASSERT_NE(mkdtemp(directory), nullptr);
        directory_ = directory;
        LibcApi::Load();
        g_errors.clear();
        Logger::Instance().SetExternalLogFunction(CaptureError);
    }

    void TearDown() override
    {
        StatExportWorker::Stop();
        Logger::Instance().SetExternalLogFunction(nullptr);
        DIR *dir = opendir(directory_.c_str());
        if (dir != nullptr) {
            while (const auto *entry = readdir(dir)) {
                const std::string name(entry->d_name);
                if (name != "." && name != "..") {
                    const auto path = directory_ + '/' + name;
                    if (unlink(path.c_str()) != 0) {
                        rmdir(path.c_str());
                    }
                }
            }
            closedir(dir);
        }
        rmdir(directory_.c_str());
    }

    bool WriteFile(const std::string &name, const std::string &data)
    {
        std::ofstream out(directory_ + '/' + name, std::ios::binary);
        out.write(data.data(), data.size());
        out.close();
        return !out.fail();
    }

    std::string ReadFile(const std::string &name)
    {
        std::ifstream in(directory_ + '/' + name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    bool Exists(const std::string &name)
    {
        return access((directory_ + '/' + name).c_str(), F_OK) == 0;
    }

    bool WaitFor(const std::function<bool()> &ready)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    std::string directory_;
};

TEST_F(TestStatExportWorker, Export_RecoversStaleCompressionTemporaryFiles)
{
    const std::string first = "ubsocket_stats.txt.20261117-000001";
    const std::string second = "ubsocket_stats.txt.20261117-000002";
    ASSERT_TRUE(WriteFile(first + ".pending", "first sample\n"));
    ASSERT_TRUE(WriteFile(first + ".gz.tmp", "partial gzip"));
    ASSERT_TRUE(WriteFile(second + ".pending", "second sample\n"));
    StatExportWorker::Start(1, directory_);
    ASSERT_TRUE(
        WaitFor([&] { return Exists(first + ".gz") && Exists(second + ".gz") && !Exists(second + ".pending"); }));
    StatExportWorker::Stop();
    EXPECT_FALSE(Exists(first + ".pending"));
    EXPECT_FALSE(Exists(first + ".gz.tmp"));
    EXPECT_FALSE(ReadFile(first + ".gz").empty());
}

TEST_F(TestStatExportWorker, Export_PublishedArchivesCountOnceDuringRecovery)
{
    const unsigned char emptyGzip[] = {0x1f, 0x8b, 0x08, 0, 0, 0, 0, 0, 0x02, 0x03, 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const std::string compressed(static_cast<const char *>(static_cast<const void *>(emptyGzip)), sizeof(emptyGzip));
    std::vector<std::string> names;
    for (int index = 1; index <= 3; ++index) {
        const auto name = "ubsocket_stats.txt.20261117-00000" + std::to_string(index);
        ASSERT_TRUE(WriteFile(name + ".pending", ""));
        ASSERT_TRUE(WriteFile(name + ".gz", compressed));
        names.push_back(name);
    }
    StatExportWorker::Start(1, directory_);
    ASSERT_TRUE(WaitFor([&] { return !Exists(names.back() + ".pending"); }));
    StatExportWorker::Stop();
    for (const auto &name : names) {
        EXPECT_FALSE(Exists(name + ".pending"));
        EXPECT_EQ(ReadFile(name + ".gz"), compressed);
    }
}

TEST_F(TestStatExportWorker, Export_RollsBackAnInterruptedAppend)
{
    const std::string committed = "committed snapshot\n";
    ASSERT_TRUE(WriteFile("ubsocket_stats.txt", committed + "partial snapshot"));
    struct stat info {};
    ASSERT_EQ(stat((directory_ + "/ubsocket_stats.txt").c_str(), &info), 0);
    struct AppendState {
        dev_t device;
        ino_t inode;
        off_t offset;
    } state{info.st_dev, info.st_ino, static_cast<off_t>(committed.size())};
    const std::string saved(static_cast<const char *>(static_cast<const void *>(&state)), sizeof(state));
    ASSERT_TRUE(WriteFile(".ubsocket_stats.lock", saved));
    StatExportWorker::Start(1, directory_);
    ASSERT_TRUE(
        WaitFor([&] { return ReadFile("ubsocket_stats.txt").find("CLI URMA STATISTICS") != std::string::npos; }));
    StatExportWorker::Stop();
    const auto data = ReadFile("ubsocket_stats.txt");
    EXPECT_EQ(data.substr(0, committed.size()), committed);
    EXPECT_EQ(data.find("partial snapshot"), std::string::npos);
    EXPECT_NE(data.find("iobuf: N/A\n"), std::string::npos);
    EXPECT_TRUE(ReadFile(".ubsocket_stats.lock").empty());
}

TEST_F(TestStatExportWorker, Export_ShrinkPoolAppendsStatAndDfxAsOneGroup)
{
    auto &backend = urma::UrmaBackend::Instance();
    const auto previousMode = urma::UrmaSetting::UBS_BUF_SHRINK_MODE;
    const auto previousPool = backend.io_buff_pool_;
    const bool wasInited = backend.inited_;
    auto restore = MakeScopeExit([&] {
        StatExportWorker::Stop();
        backend.inited_ = wasInited;
        backend.io_buff_pool_ = previousPool;
        urma::UrmaSetting::UBS_BUF_SHRINK_MODE = previousMode;
    });

    urma::UrmaSetting::UBS_BUF_SHRINK_MODE = urma::BufShrinkMode::ENABLED;
    auto pool = MakeRef<urma::UrmaIoBufferPool>();
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 100;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    ASSERT_EQ(UBS_OK, pool->init(options, MakeRef<urma::UrmaContextPool>()));
    backend.io_buff_pool_ = pool;
    backend.inited_ = true;

    StatExportWorker::Start(1, directory_);
    const auto endMarker = "[dfx] ================= iobuf pool dfx dump END =================\n";
    ASSERT_TRUE(WaitFor([&] { return ReadFile("ubsocket_stats.txt").find(endMarker) != std::string::npos; }));
    StatExportWorker::Stop();
    const auto text = ReadFile("ubsocket_stats.txt");
    const auto stat = text.find("CLI URMA STATISTICS");
    ASSERT_NE(stat, std::string::npos);
    const auto begin = text.find("[dfx] ================= iobuf pool dfx dump BEGIN =================\n", stat);
    ASSERT_NE(begin, std::string::npos);
    EXPECT_NE(text.find(endMarker, begin), std::string::npos);
    EXPECT_EQ(text.find("CLI URMA STATISTICS", stat + 1), std::string::npos);
    EXPECT_EQ(text.find("iobuf: N/A"), std::string::npos);
}

TEST_F(TestStatExportWorker, Export_ReportsFileErrorsWithRateLimiting)
{
    ASSERT_EQ(mkdir((directory_ + "/ubsocket_kpi.json").c_str(), 0700), 0);
    ASSERT_EQ(mkdir((directory_ + "/ubsocket_stats.txt").c_str(), 0700), 0);
    StatExportWorker::Start(1, directory_);
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard<std::mutex> guard(g_logMutex);
        return !g_errors.empty() && Exists(".ubsocket_stats.lock");
    }));
    StatExportWorker::Stop();
    std::lock_guard<std::mutex> guard(g_logMutex);
    ASSERT_EQ(g_errors.size(), 1U);
    EXPECT_NE(g_errors.front().find("open " + directory_ + "/ubsocket_kpi.json"), std::string::npos);
    EXPECT_NE(g_errors.front().find("Is a directory"), std::string::npos);
}
} // namespace
} // namespace ubs
} // namespace ock

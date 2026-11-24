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
#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <thread>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_thread_pool.h"

using namespace ock::ubs;

namespace {
constexpr uint32_t WAIT_LOOP_MAX = 200;

template <typename Pred>
bool WaitUntil(Pred pred)
{
    for (uint32_t i = 0; i < WAIT_LOOP_MAX; ++i) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}
} // namespace

class UbsocketThreadPoolTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LockRegistry::RegisterDefaultOps();
        savedThreadNum_ = GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM;
        GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = 2;
    }

    void TearDown() override
    {
        GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = savedThreadNum_;
    }

    uint32_t savedThreadNum_ = 1;
};

TEST_F(UbsocketThreadPoolTest, SingletonInstanceIsStable)
{
    EXPECT_NE(nullptr, ExecutorService::GetExecutorService());
    EXPECT_EQ(ExecutorService::GetExecutorService(), ExecutorService::GetExecutorService());
}

TEST_F(UbsocketThreadPoolTest, ExecuteBeforeStartReturnsFalse)
{
    ExecutorService pool;
    EXPECT_FALSE(pool.Execute([] {}));
    EXPECT_FALSE(pool.Execute(std::function<void()>([] {})));
    EXPECT_FALSE(pool.Execute(Runnable([] {})));
}

TEST_F(UbsocketThreadPoolTest, StartWithZeroThreadsReturnsFalse)
{
    GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = 0;
    ExecutorService pool;
    EXPECT_FALSE(pool.Start(8));
    EXPECT_FALSE(pool.Execute([] {}));
}

TEST_F(UbsocketThreadPoolTest, StartExecuteStopAndNoExecuteAfterStop)
{
    ExecutorService pool;
    ASSERT_TRUE(pool.Start(16));
    /* second start is idempotent */
    EXPECT_TRUE(pool.Start(16));

    std::atomic<uint32_t> count{0};
    ASSERT_TRUE(pool.Execute([&count]() { count.fetch_add(1); }));
    EXPECT_TRUE(WaitUntil([&count]() { return count.load() == 1; }));

    ASSERT_TRUE(pool.Execute([] { return; }));
    ASSERT_TRUE(pool.Execute(Runnable([] { return; })));

    pool.Stop();
    pool.Stop();
    EXPECT_FALSE(pool.Execute([&count]() { count.fetch_add(1); }));
    EXPECT_EQ(1U, count.load());
}

TEST_F(UbsocketThreadPoolTest, RestartAfterStopWorks)
{
    ExecutorService pool;
    ASSERT_TRUE(pool.Start(8));
    pool.Stop();

    GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = 1;
    ASSERT_TRUE(pool.Start(8));
    std::atomic<bool> done{false};
    ASSERT_TRUE(pool.Execute([&done]() { done = true; }));
    EXPECT_TRUE(WaitUntil([&done]() { return done.load(); }));
    pool.Stop();
}

TEST_F(UbsocketThreadPoolTest, QueueFullReturnsFalseAndRecovers)
{
    GlobalSetting::UBS_CONNECTS_POLL_THREAD_NUM = 1;
    ExecutorService pool;
    ASSERT_TRUE(pool.Start(2));

    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    ASSERT_TRUE(pool.Execute([&entered, &release]() {
        entered = true;
        while (!release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }));
    ASSERT_TRUE(WaitUntil([&entered]() { return entered.load(); }));

    /* worker already popped the blocking task, two slots are available */
    EXPECT_TRUE(pool.Execute([] {}));
    EXPECT_TRUE(pool.Execute([] {}));
    EXPECT_FALSE(pool.Execute([] {}));

    release = true;
    pool.Stop();
}

TEST_F(UbsocketThreadPoolTest, TaskExceptionsAreSwallowed)
{
    ExecutorService pool;
    ASSERT_TRUE(pool.Start(8));

    ASSERT_TRUE(pool.Execute([]() { throw std::runtime_error("expected"); }));
    ASSERT_TRUE(pool.Execute([]() { throw 42; }));

    std::atomic<bool> done{false};
    ASSERT_TRUE(pool.Execute([&done]() { done = true; }));
    EXPECT_TRUE(WaitUntil([&done]() { return done.load(); }));
    pool.Stop();
}

TEST_F(UbsocketThreadPoolTest, NamedThreadsStillExecute)
{
    ExecutorService pool;
    pool.SetThreadName("ut_executor");
    ASSERT_TRUE(pool.Start(8));

    std::atomic<bool> done{false};
    ASSERT_TRUE(pool.Execute([&done]() { done = true; }));
    EXPECT_TRUE(WaitUntil([&done]() { return done.load(); }));
    pool.Stop();
}

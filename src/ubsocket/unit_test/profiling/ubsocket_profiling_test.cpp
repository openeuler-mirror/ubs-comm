#include <gtest/gtest.h>
#include <chrono>
#include <mockcpp/mockcpp.hpp>
#include <thread>
#include <vector>
#include "ubsocket_prof.h"
#include "common/ubsocket_errno.h"
#include "common/ubsocket_profiling.h"

using namespace ock::ubs;

class UProfilingTest : public testing::Test {
public:
    virtual void SetUp();
    virtual void TearDown();
};

enum ProfilingTPIdTest : uint32_t
{
    TP0 = 0,
    TP1,
    TP2,
    TP3,
    TP4,
};

constexpr const char *DEFAULT_DUMP_PATH = "/tmp/ubsocket/unitest/profiling";
constexpr uint16_t INTERVAL_DEFAULT_MIN = 1;
constexpr uint32_t TP_MAX = 5;

void UProfilingTest::SetUp()
{
    ubsocket_prof_option_t option;
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = DEFAULT_DUMP_PATH;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
}

void UProfilingTest::TearDown()
{
    ubsocket_prof_uninit();
    GlobalMockObject::verify();
}

void test_thread()
{
    // 所有线程都操作同一个全局 recorder
    PROF_START(TP0);
    PROF_END(TP0, true);
}

TEST_F(UProfilingTest, InitAddSum)
{
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; i++) {
        threads.emplace_back(test_thread);
    }

    for (auto &t : threads) {
        t.join();
    }
}

// ==================== Profiling class tests ====================

TEST_F(UProfilingTest, Profiling_Init_Uninit)
{
    int ret = Profiling::Init(TP_MAX, DEFAULT_DUMP_PATH, INTERVAL_DEFAULT_MIN);
    EXPECT_EQ(ret, 0);
    ret = Profiling::Uninit();
    EXPECT_EQ(ret, 0);
}

TEST_F(UProfilingTest, Profiling_Combine_AfterRecords)
{
    PROF_START(TP0);
    PROF_END(TP0, true);
    std::string out;
    int ret = Profiling::Combine(out);
    EXPECT_EQ(ret, 0);
    EXPECT_FALSE(out.empty());
}

TEST_F(UProfilingTest, Profiling_Reset)
{
    PROF_START(TP0);
    PROF_END(TP0, true);
    Profiling::Reset();
    // After reset, combine should return empty or minimal
    std::string out;
    Profiling::Combine(out);
}

TEST_F(UProfilingTest, Profiling_Combine_NotInitialized_ReturnsError)
{
    Profiling::Uninit();
    std::string out;
    int ret = Profiling::Combine(out);
    EXPECT_EQ(ret, UBS_ERROR);
    // Re-init for TearDown
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = DEFAULT_DUMP_PATH;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
}
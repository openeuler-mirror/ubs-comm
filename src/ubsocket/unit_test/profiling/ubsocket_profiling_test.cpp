#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <mockcpp/mockcpp.hpp>
#include <sched.h>
#include <thread>
#include <vector>
#include "ubsocket_prof.h"
#include "common/ubsocket_errno.h"
#include "common/ubsocket_global_setting.h"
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
constexpr uint32_t TP_COUNT_TOO_LARGE = 1001;
constexpr int CPU_ID_MOCK_0 = 0;

void UProfilingTest::SetUp()
{
    GlobalSetting::UBS_PROF_MODE = "fast";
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
    GlobalSetting::UBS_PROF_MODE = "fast";
    GlobalMockObject::verify();
}

static int g_mockCpuId = 0;

static int MockSchedGetCpu()
{
    return g_mockCpuId;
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

// ==================== Init error-path tests ====================

TEST_F(UProfilingTest, ProfInit_NullOption_ReturnsMinusOne)
{
    int ret = ubsocket_prof_init(nullptr);
    EXPECT_EQ(ret, -1);
}

TEST_F(UProfilingTest, ProfInit_ZeroTracepointCount_ReturnsMinusOne)
{
    ubsocket_prof_option_t option{};
    option.tracepoint_count = 0;
    option.enable_dump = 1;
    option.dump_file_path = DEFAULT_DUMP_PATH;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, -1);
}

TEST_F(UProfilingTest, ProfInit_EnableDumpNullPath_ReturnsMinusOne)
{
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, -1);
}

TEST_F(UProfilingTest, ProfInit_DisableDumpNullPath_SkipPathCheck_InitSuccess)
{
    // enable_dump == 0 -> dump_file_path check skipped, init proceeds
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, 0);
}

TEST_F(UProfilingTest, ProfInit_FastMode_TracepointCountTooLarge_ReturnsInvalidParam)
{
    ubsocket_prof_uninit();
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_COUNT_TOO_LARGE;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, static_cast<int>(UBS_INVALID_PARAM));
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

// ==================== Ext-mode tests ====================

TEST_F(UProfilingTest, ProfExtMode_InitSuccess_EnabledFlagSet)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, 0);
    EXPECT_EQ(ubsocket_prof_enabled, 1);
}

TEST_F(UProfilingTest, ProfExtMode_TracepointCountTooLarge_ReturnsInvalidParam)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    ubsocket_prof_uninit();
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_COUNT_TOO_LARGE;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    int ret = ubsocket_prof_init(&option);
    EXPECT_EQ(ret, static_cast<int>(UBS_INVALID_PARAM));
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

TEST_F(UProfilingTest, ProfExtMode_Record_ReturnsOk)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    g_mockCpuId = CPU_ID_MOCK_0;
    MOCKER_CPP(::sched_getcpu).stubs().will(invoke(&MockSchedGetCpu));
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
    int ret = ubsocket_prof_record(TP0, "TP0", 100, true);
    EXPECT_EQ(ret, 0);
}

TEST_F(UProfilingTest, ProfExtMode_Combind_ReturnsLen)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    g_mockCpuId = CPU_ID_MOCK_0;
    MOCKER_CPP(::sched_getcpu).stubs().will(invoke(&MockSchedGetCpu));
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
    ubsocket_prof_record(TP0, "TP0", 100, true);
    char *outBuf = nullptr;
    int len = ubsocket_prof_combind(&outBuf);
    EXPECT_GT(len, 0);
    if (outBuf != nullptr) {
        free(outBuf);
    }
}

TEST_F(UProfilingTest, ProfExtMode_Reset_NoCrash)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    g_mockCpuId = CPU_ID_MOCK_0;
    MOCKER_CPP(::sched_getcpu).stubs().will(invoke(&MockSchedGetCpu));
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
    ubsocket_prof_record(TP0, "TP0", 100, true);
    ubsocket_prof_reset();
    char *outBuf = nullptr;
    int len = ubsocket_prof_combind(&outBuf);
    if (outBuf != nullptr) {
        free(outBuf);
    }
    (void)len;
}

TEST_F(UProfilingTest, ProfExtMode_Uninit_ExtBranch)
{
    GlobalSetting::UBS_PROF_MODE = "ext";
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_file_path = nullptr;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ubsocket_prof_init(&option);
    int ret = ubsocket_prof_uninit();
    EXPECT_EQ(ret, 0);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

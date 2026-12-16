/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <mockcpp/mockcpp.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "common/ubsocket_global_setting.h"
#include "ubsocket_prof.h"
#include "under_api/urma/dl_urma_api.h"

using ock::ubs::GlobalSetting;
using ock::ubs::UrmaApi;

class UProfilingTest : public testing::Test {
public:
    virtual void SetUp();
    virtual void TearDown();

protected:
    void ReinitWithExtraProf(bool urmaLoaded = true);
    int CombineAndFree();
};

enum ProfilingTPIdTest : uint32_t {
    TP0 = 0,
    TP1,
    TP2,
    TP3,
    TP4,
};

constexpr const char *DEFAULT_DUMP_PATH = "/tmp/ubsocket/unitest/profiling";
constexpr uint16_t INTERVAL_DEFAULT_MIN = 1;
constexpr uint32_t TP_MAX = 5;
constexpr int TEST_CPU_ID = 3;
constexpr int PERF_RET_FAILURE = -5;
constexpr uint64_t TEST_RECORD_TS = 100;
constexpr char EXTRA_PERF_TEXT[] = "urma perf snapshot";

/* scripted urma perf APIs injected through UrmaApi::xxx_ptr */
int g_perfStartRet = 0;
int g_perfStopRet = 0;
int g_perfInfoRet = 0;
uint32_t g_perfInfoLen = 0;
std::string g_perfInfoText = EXTRA_PERF_TEXT;

urma_status_t FakeUrmaStartPerf()
{
    return static_cast<urma_status_t>(g_perfStartRet);
}

urma_status_t FakeUrmaStopPerf()
{
    return static_cast<urma_status_t>(g_perfStopRet);
}

urma_status_t FakeUrmaGetPerfInfo(char *perfBuf, uint32_t *length)
{
    const uint32_t textLen = static_cast<uint32_t>(g_perfInfoText.size());
    const uint32_t copied = textLen < *length ? textLen : *length;
    for (uint32_t i = 0; i < copied; ++i) {
        perfBuf[i] = g_perfInfoText[i];
    }
    *length = g_perfInfoLen != 0 ? g_perfInfoLen : textLen;
    return static_cast<urma_status_t>(g_perfInfoRet);
}

int MockSchedGetCpu()
{
    return TEST_CPU_ID;
}

void UProfilingTest::SetUp()
{
    GlobalSetting::UBS_PROF_MODE = "fast";
    errno = 0;
    ubsocket_prof_option_t option;
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = DEFAULT_DUMP_PATH;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    option.extra_prof_type = EXTRA_PROF_NONE;
    ubsocket_prof_init(&option);
    g_perfStartRet = 0;
    g_perfStopRet = 0;
    g_perfInfoRet = 0;
    g_perfInfoLen = 0;
    g_perfInfoText = EXTRA_PERF_TEXT;
}

void UProfilingTest::TearDown()
{
    ubsocket_prof_uninit();
    GlobalSetting::UBS_PROF_MODE = "fast";
    UrmaApi::urma_start_perf_ptr = nullptr;
    UrmaApi::urma_stop_perf_ptr = nullptr;
    UrmaApi::urma_get_perf_info_ptr = nullptr;
    UrmaApi::LOADED = false;
    errno = 0;
    GlobalMockObject::verify();
}

/* Re-init with EXTRA_PROF_URMA so ubsocket_prof.cpp wires the UrmaExtraProf helper. */
void UProfilingTest::ReinitWithExtraProf(bool urmaLoaded)
{
    ubsocket_prof_uninit();
    UrmaApi::LOADED = urmaLoaded;
    UrmaApi::urma_start_perf_ptr = FakeUrmaStartPerf;
    UrmaApi::urma_stop_perf_ptr = FakeUrmaStopPerf;
    UrmaApi::urma_get_perf_info_ptr = FakeUrmaGetPerfInfo;
    ubsocket_prof_option_t option;
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = DEFAULT_DUMP_PATH;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    option.extra_prof_type = EXTRA_PROF_URMA;
    ASSERT_EQ(ubsocket_prof_init(&option), 0);
}

/* Run combind and release the malloc'ed buffer, returning the reported length. */
int UProfilingTest::CombineAndFree()
{
    char *outBuf = nullptr;
    const int len = ubsocket_prof_combind(&outBuf);
    EXPECT_GT(len, 0);
    EXPECT_NE(outBuf, nullptr);
    free(outBuf);
    return len;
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

TEST_F(UProfilingTest, ProfInit_NullOption_ReturnsMinusOne)
{
    ubsocket_prof_uninit();
    EXPECT_EQ(ubsocket_prof_init(nullptr), -1);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

TEST_F(UProfilingTest, ProfInit_ZeroTracepointCount_ReturnsMinusOne)
{
    ubsocket_prof_uninit();
    ubsocket_prof_option_t option{};
    option.tracepoint_count = 0;
    option.enable_dump = 0;
    EXPECT_EQ(ubsocket_prof_init(&option), -1);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

TEST_F(UProfilingTest, ProfInit_EnableDumpWithoutPath_ReturnsMinusOne)
{
    ubsocket_prof_uninit();
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 1;
    option.dump_file_path = nullptr;
    EXPECT_EQ(ubsocket_prof_init(&option), -1);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

TEST_F(UProfilingTest, ProfUninit_FastMode_DisablesProfiling)
{
    ASSERT_EQ(ubsocket_prof_enabled, 1);
    EXPECT_EQ(ubsocket_prof_uninit(), 0);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
}

TEST_F(UProfilingTest, ProfRecord_Combine_Reset_FastMode_ReturnsMallocBuffer)
{
    EXPECT_EQ(ubsocket_prof_record(TP0, "TP0", TEST_RECORD_TS, true), 0);
    CombineAndFree();
    ubsocket_prof_reset();
}

TEST_F(UProfilingTest, ProfLifecycle_ExtMode_RecordCombineReset_FullFlow)
{
    ubsocket_prof_uninit();
    GlobalSetting::UBS_PROF_MODE = "ext";
    ubsocket_prof_option_t option{};
    option.tracepoint_count = TP_MAX;
    option.enable_dump = 0;
    option.dump_interval_min = INTERVAL_DEFAULT_MIN;
    ASSERT_EQ(ubsocket_prof_init(&option), 0);
    ASSERT_EQ(ubsocket_prof_enabled, 1);

    MOCKER_CPP(::sched_getcpu).stubs().will(invoke(&MockSchedGetCpu));
    EXPECT_EQ(ubsocket_prof_record(TP0, "TP0", TEST_RECORD_TS, true), 0);
    CombineAndFree();
    ubsocket_prof_reset();

    EXPECT_EQ(ubsocket_prof_uninit(), 0);
    EXPECT_EQ(ubsocket_prof_enabled, 0);
    GlobalSetting::UBS_PROF_MODE = "fast";
}

TEST_F(UProfilingTest, ProfCombind_NotInited_ReturnsNegativeLen)
{
    ubsocket_prof_uninit();
    char *outBuf = nullptr;
    EXPECT_LT(ubsocket_prof_combind(&outBuf), 0);
    EXPECT_EQ(outBuf, nullptr);
}

TEST_F(UProfilingTest, ProfExtraUrma_NotLoaded_StartAndGetInfoAreNoOps)
{
    ReinitWithExtraProf(false);
    const int len = CombineAndFree();
    std::ostringstream extra;
    ubsocket_prof_get_extra_info_stream(extra);
    EXPECT_TRUE(extra.str().empty());
    EXPECT_GT(len, 0);
}

TEST_F(UProfilingTest, ProfExtraUrma_PerfStartAndStopFail_WarnAndSkipAppend)
{
    g_perfStartRet = PERF_RET_FAILURE;
    ReinitWithExtraProf();
    g_perfStopRet = PERF_RET_FAILURE;
    CombineAndFree();
}

TEST_F(UProfilingTest, ProfExtraUrma_PerfInfoFails_WarnAndSkipAppend)
{
    ReinitWithExtraProf();
    g_perfInfoRet = PERF_RET_FAILURE;
    CombineAndFree();
}

TEST_F(UProfilingTest, ProfExtraUrma_PerfInfoEmptyLength_WarnAndSkipAppend)
{
    ReinitWithExtraProf();
    g_perfInfoLen = 0;
    g_perfInfoText.clear();
    CombineAndFree();
}

TEST_F(UProfilingTest, ProfExtraUrma_CombindAppendsPerfInfoAndRestarts)
{
    ReinitWithExtraProf();
    g_perfInfoRet = PERF_RET_FAILURE;
    const int baseLen = CombineAndFree();

    /* successful snapshot with a failing restart covers the append and the warn branch */
    g_perfInfoRet = 0;
    g_perfInfoText = EXTRA_PERF_TEXT;
    g_perfStartRet = PERF_RET_FAILURE;
    char *outBuf = nullptr;
    const int len = ubsocket_prof_combind(&outBuf);
    const int expectedLen = baseLen + 1 + static_cast<int>(g_perfInfoText.size());
    ASSERT_EQ(len, expectedLen);
    ASSERT_NE(outBuf, nullptr);
    const std::string combined(outBuf, static_cast<size_t>(len));
    EXPECT_NE(combined.find(std::string("\n") + EXTRA_PERF_TEXT), std::string::npos);
    free(outBuf);

    /* the same helper feeds ubsocket_prof_get_extra_info_stream */
    std::ostringstream extra;
    ubsocket_prof_get_extra_info_stream(extra);
    EXPECT_EQ(extra.str(), EXTRA_PERF_TEXT);
}

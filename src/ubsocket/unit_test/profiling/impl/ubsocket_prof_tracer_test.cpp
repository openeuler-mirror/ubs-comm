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
#include <cstdlib>
#include <sstream>
#include "ubsocket_prof_tracer.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfTracerTest : public testing::Test {
protected:
    void TearDown() override
    {
        Tracer::Instance().UnInit();
        Tracer::tls_group = nullptr;
        Tracer::Instance().trace_groups_.clear();
    }
};

TEST_F(UProfTracerTest, InitSuccess)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    EXPECT_EQ(UBS_OK, Tracer::Instance().Init(opt));
}

TEST_F(UProfTracerTest, InitAlreadyInited)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    EXPECT_EQ(UBS_OK, Tracer::Instance().Init(opt));
}

TEST_F(UProfTracerTest, InitInvalidParam)
{
    TracerOptions opt;
    opt.tracepoint_count = 1001;
    EXPECT_EQ(UBS_INVALID_PARAM, Tracer::Instance().Init(opt));
}

TEST_F(UProfTracerTest, InitWithDump)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    opt.enable_dump = true;
    opt.dump_path = "/tmp/ubsocket/unitest/profiling";
    opt.dump_interval_min = 1;
    EXPECT_EQ(UBS_OK, Tracer::Instance().Init(opt));
}

TEST_F(UProfTracerTest, UnInitNotInited)
{
    Tracer::Instance().UnInit();
}

TEST_F(UProfTracerTest, RecordSuccess)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    EXPECT_EQ(0, Tracer::Instance().Record(0, "tp0", 100, true));
    EXPECT_EQ(0, Tracer::Instance().Record(0, "tp0", 200, true));
    EXPECT_EQ(0, Tracer::Instance().Record(1, "tp1", 50, false));
}

TEST_F(UProfTracerTest, RecordNotInited)
{
    EXPECT_NE(0, Tracer::Instance().Record(0, "tp0", 100, true));
}

TEST_F(UProfTracerTest, CombineNoGroups)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    TraceGroupPtr out;
    EXPECT_EQ(0, Tracer::Instance().Combine(out));
}

TEST_F(UProfTracerTest, CombineWithGroups)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    ASSERT_EQ(0, Tracer::Instance().Record(0, "tp0", 100, true));
    ASSERT_EQ(0, Tracer::Instance().Record(0, "tp0", 200, true));
    TraceGroupPtr out;
    EXPECT_EQ(0, Tracer::Instance().Combine(out));
}

TEST_F(UProfTracerTest, CombineNotInited)
{
    TraceGroupPtr out;
    EXPECT_NE(0, Tracer::Instance().Combine(out));
}

TEST_F(UProfTracerTest, CombineOss)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    ASSERT_EQ(0, Tracer::Instance().Record(0, "tp0", 100, true));
    std::ostringstream oss;
    EXPECT_EQ(0, Tracer::Instance().Combine(oss));
}

TEST_F(UProfTracerTest, CombineOssNotInited)
{
    std::ostringstream oss;
    EXPECT_NE(0, Tracer::Instance().Combine(oss));
}

TEST_F(UProfTracerTest, CombineCharBuf)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    ASSERT_EQ(0, Tracer::Instance().Record(0, "tp0", 100, true));
    char *buf = nullptr;
    int ret = Tracer::Instance().Combine(&buf);
    EXPECT_GE(ret, 0);
    if (buf) {
        free(buf);
    }
}

TEST_F(UProfTracerTest, ResetWithGroups)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    ASSERT_EQ(0, Tracer::Instance().Record(0, "tp0", 100, true));
    Tracer::Instance().Reset();
}

TEST_F(UProfTracerTest, ResetNoGroups)
{
    TracerOptions opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, Tracer::Instance().Init(opt));
    Tracer::Instance().Reset();
}

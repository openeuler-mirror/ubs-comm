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
#include "ubsocket_prof_tracer_ext.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfTracerExtTest : public testing::Test {
protected:
    void TearDown() override { TracerExt::Instance().UnInitExt(); }
};

TEST_F(UProfTracerExtTest, InitExtSuccess)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    EXPECT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
}

TEST_F(UProfTracerExtTest, InitExtAlreadyInited)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    EXPECT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
}

TEST_F(UProfTracerExtTest, InitExtInvalidParam)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 1001;
    EXPECT_EQ(UBS_INVALID_PARAM, TracerExt::Instance().InitExt(opt));
}

TEST_F(UProfTracerExtTest, InitExtWithDump)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    opt.enable_dump = true;
    opt.dump_path = "/tmp/ubsocket/unitest/profiling_ext";
    opt.dump_interval_min = 1;
    EXPECT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
}

TEST_F(UProfTracerExtTest, UnInitExtNotInited)
{
    TracerExt::Instance().UnInitExt();
}

TEST_F(UProfTracerExtTest, RecordExtSuccess)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    EXPECT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 100, true));
    EXPECT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 200, true));
    EXPECT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 50, false));
}

TEST_F(UProfTracerExtTest, RecordExtNotInited)
{
    EXPECT_NE(0, TracerExt::Instance().RecordExt(0, "tp0", 100, true));
}

TEST_F(UProfTracerExtTest, CombineExtNoAgents)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    TraceGroupExtPtr out;
    EXPECT_EQ(0, TracerExt::Instance().CombineExt(out));
}

TEST_F(UProfTracerExtTest, CombineExtReservoirOverflow)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 2;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    TracerExt::Instance().CreateAgentExt(0);
    TracerExt::Instance().CreateAgentExt(1);
    for (int i = 0; i < 600; i++) {
        TracerExt::Instance().agents_[0].load()->RecordExt(0, "tp0", i * 100, true);
        TracerExt::Instance().agents_[1].load()->RecordExt(0, "tp0", i * 100 + 50, true);
    }
    TraceGroupExtPtr out;
    EXPECT_EQ(0, TracerExt::Instance().CombineExt(out));
}

TEST_F(UProfTracerExtTest, CombineExtOss)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    ASSERT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 100, true));
    std::ostringstream oss;
    EXPECT_EQ(0, TracerExt::Instance().CombineExt(oss));
}

TEST_F(UProfTracerExtTest, CombineExtCharBuf)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    ASSERT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 100, true));
    char *buf = nullptr;
    int ret = TracerExt::Instance().CombineExt(&buf);
    EXPECT_GE(ret, 0);
    if (buf) {
        free(buf);
    }
}

TEST_F(UProfTracerExtTest, ResetExtWithAgents)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    ASSERT_EQ(0, TracerExt::Instance().RecordExt(0, "tp0", 100, true));
    TracerExt::Instance().ResetExt();
}

TEST_F(UProfTracerExtTest, ResetExtNoAgents)
{
    TracerOptionsExt opt;
    opt.tracepoint_count = 5;
    ASSERT_EQ(UBS_OK, TracerExt::Instance().InitExt(opt));
    TracerExt::Instance().ResetExt();
}

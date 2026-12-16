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
#include "ubsocket_prof_tracepoint_combiner.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfCombinerTest : public testing::Test {
protected:
    TraceCombiner combiner;
};

TEST_F(UProfCombinerTest, CombinerTracePointIdMismatch)
{
    Tracepoint a;
    a.id = 0;
    Tracepoint b;
    b.id = 1;
    EXPECT_NE(0, combiner.CombinerTracePoint(a, b));
}

TEST_F(UProfCombinerTest, CombinerTracePointMergeWithNameCopy)
{
    Tracepoint out;
    out.id = 0;
    out.has_name = 0;
    Tracepoint in;
    in.id = 0;
    in.has_name = 1;
    in.SetName("tp0");
    in.data.success_count = 5;
    in.data.failure_count = 1;
    in.data.total_time = 500;
    in.data.max_time = 200;
    in.data.min_time = 50;
    EXPECT_EQ(0, combiner.CombinerTracePoint(out, in));
    EXPECT_EQ(1u, out.has_name);
    EXPECT_NE(nullptr, out.GetName());
    EXPECT_EQ(5u, out.data.success_count);
}

TEST_F(UProfCombinerTest, CombinerTracePointMergeNoNameCopy)
{
    Tracepoint out;
    out.id = 0;
    out.has_name = 1;
    out.SetName("existing");
    out.data.success_count = 3;
    Tracepoint in;
    in.id = 0;
    in.has_name = 1;
    in.SetName("other");
    in.data.success_count = 2;
    EXPECT_EQ(0, combiner.CombinerTracePoint(out, in));
    EXPECT_EQ(5u, out.data.success_count);
    EXPECT_STREQ("existing", out.GetName());
}

TEST_F(UProfCombinerTest, OutputTraceGroupEmpty)
{
    auto group = MakeRef<TraceGroup>(0);
    ASSERT_EQ(0, group->Init());
    std::ostringstream oss;
    combiner.OutputTraceGroup(oss, group);
    EXPECT_TRUE(oss.str().empty());
}

TEST_F(UProfCombinerTest, OutputTraceGroupWithData)
{
    auto group = MakeRef<TraceGroup>(3);
    ASSERT_EQ(0, group->Init());
    ASSERT_EQ(0, group->Record(0, "tp0", 100, true));
    ASSERT_EQ(0, group->Record(0, "tp0", 200, true));
    ASSERT_EQ(0, group->Record(1, "tp1", 50, false));
    std::ostringstream oss;
    combiner.OutputTraceGroup(oss, group);
    EXPECT_FALSE(oss.str().empty());
}

TEST_F(UProfCombinerTest, OutputTraceGroupCliEmpty)
{
    auto group = MakeRef<TraceGroup>(0);
    ASSERT_EQ(0, group->Init());
    char *buf = nullptr;
    int ret = combiner.OutputTraceGroupCli(&buf, group);
    EXPECT_EQ(0, ret);
    if (buf) {
        free(buf);
    }
}

TEST_F(UProfCombinerTest, OutputTraceGroupCliWithData)
{
    auto group = MakeRef<TraceGroup>(3);
    ASSERT_EQ(0, group->Init());
    ASSERT_EQ(0, group->Record(0, "tp0", 100, true));
    ASSERT_EQ(0, group->Record(1, "tp1", 50, false));
    char *buf = nullptr;
    int ret = combiner.OutputTraceGroupCli(&buf, group);
    EXPECT_GT(ret, 0);
    ASSERT_NE(nullptr, buf);
    free(buf);
}

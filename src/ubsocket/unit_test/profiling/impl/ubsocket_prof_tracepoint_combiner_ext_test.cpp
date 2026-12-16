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
#include "ubsocket_prof_tracepoint_combiner_ext.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfCombinerExtTest : public testing::Test {
protected:
    TraceCombinerExt combiner;
};

TEST_F(UProfCombinerExtTest, OutputTraceGroupExtEmpty)
{
    auto group = MakeRef<TraceGroupExt>(0);
    ASSERT_EQ(UBS_OK, group->InitExt());
    std::ostringstream oss;
    combiner.OutputTraceGroupExt(oss, group);
    EXPECT_TRUE(oss.str().empty());
}

TEST_F(UProfCombinerExtTest, OutputTraceGroupExtWithData)
{
    auto group = MakeRef<TraceGroupExt>(3);
    ASSERT_EQ(UBS_OK, group->InitExt());
    ASSERT_EQ(0, group->RecordExt(0, "tp0", 100, true));
    ASSERT_EQ(0, group->RecordExt(0, "tp0", 200, true));
    ASSERT_EQ(0, group->RecordExt(1, "tp1", 50, false));
    std::ostringstream oss;
    combiner.OutputTraceGroupExt(oss, group);
    EXPECT_FALSE(oss.str().empty());
}

TEST_F(UProfCombinerExtTest, OutputTraceGroupCliExtEmpty)
{
    auto group = MakeRef<TraceGroupExt>(0);
    ASSERT_EQ(UBS_OK, group->InitExt());
    char *buf = nullptr;
    EXPECT_EQ(-1, combiner.OutputTraceGroupCliExt(&buf, group));
    EXPECT_EQ(nullptr, buf);
}

TEST_F(UProfCombinerExtTest, OutputTraceGroupCliExtWithData)
{
    auto group = MakeRef<TraceGroupExt>(3);
    ASSERT_EQ(UBS_OK, group->InitExt());
    ASSERT_EQ(0, group->RecordExt(0, "tp0", 100, true));
    ASSERT_EQ(0, group->RecordExt(0, "tp0", 200, true));
    ASSERT_EQ(0, group->RecordExt(1, "tp1", 50, false));
    char *buf = nullptr;
    int ret = combiner.OutputTraceGroupCliExt(&buf, group);
    EXPECT_GT(ret, 0);
    ASSERT_NE(nullptr, buf);
    free(buf);
}

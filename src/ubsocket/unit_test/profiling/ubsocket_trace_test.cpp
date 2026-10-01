/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL v2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "profiling/trace/ubsocket_trace.h"

#include <gtest/gtest.h>

#include "common/ubsocket_global_setting.h"

using namespace ock::ubs;

TEST(TraceRegistryTest, RegisterTlsOps_NullOps_ReturnsInvalidParam)
{
    const ock::ubs::Result ret = TraceRegistry::RegisterTlsOps(nullptr);
    EXPECT_EQ(ret, UBS_INVALID_PARAM);
}

TEST(TraceRegistryTest, RegisterTlsOps_ValidOps_StoresAndReturnsOk)
{
    u_external_tls_ops_t ops = {};
    static uint64_t fake_pts[PATH_COUNT][MAX_POINT_COUNT] = {{0}};
    static uint32_t fake_count[PATH_COUNT][MAX_POINT_COUNT] = {{0}};
    ops.get_trace_pts = []() -> uint64_t* { return &fake_pts[0][0]; };
    ops.get_trace_count = []() -> uint32_t* { return &fake_count[0][0]; };
    const ock::ubs::Result ret = TraceRegistry::RegisterTlsOps(&ops);
    EXPECT_EQ(ret, static_cast<ock::ubs::Result>(0));
    EXPECT_NE(TraceRegistry::TLS_OPS.get_trace_pts, nullptr);
    EXPECT_NE(TraceRegistry::TLS_OPS.get_trace_count, nullptr);
}

TEST(GlobalTracePoolTest, LazyInit_AllocatesAndIsReady)
{
    auto &pool = GlobalTracePool::Instance();
    EXPECT_TRUE(pool.LazyInit());
    EXPECT_TRUE(pool.IsReady());
}

TEST(GlobalTracePoolTest, LazyInit_Idempotent_SecondCallReturnsTrue)
{
    auto &pool = GlobalTracePool::Instance();
    EXPECT_TRUE(pool.LazyInit());
    EXPECT_TRUE(pool.LazyInit());
    EXPECT_TRUE(pool.IsReady());
}

TEST(GlobalTracePoolTest, AllocAndFillSlot_LazyInitNotCalled_ReturnsMinusOne)
{
    GlobalTracePool::Instance().DestroyPool();
    EXPECT_FALSE(GlobalTracePool::Instance().IsReady());
    int16_t idx = GlobalTracePool::Instance().AllocAndFillSlot(100, 5, PATH_UB_TX);
    EXPECT_LT(idx, 0);
}

TEST(GlobalTracePoolTest, AllocAndFillSlot_AfterLazyInit_ReturnsValidSlot)
{
    auto &pool = GlobalTracePool::Instance();
    ASSERT_TRUE(pool.LazyInit());
    int16_t idx = pool.AllocAndFillSlot(100, 5, PATH_UB_TX);
    EXPECT_GE(idx, 0);
    GlobalTracePool::Instance().DestroyPool();
}

TEST(SplitTraceTest, RecordPoint_InvalidPath_DoesNothing)
{
    SplitTraceRecordPoint(255, 0, 12345);
    SplitTraceReset(255);
    SUCCEED();
}

TEST(SplitTraceTest, RecordPoint_InvalidPointIdx_DoesNothing)
{
    SplitTraceRecordPoint(PATH_UB_TX, 255, 12345);
    SUCCEED();
}

TEST(SplitTraceTest, RecordAndReset_WorksCorrectly)
{
    SplitTraceReset(PATH_UB_TX);
    SplitTraceRecordPoint(PATH_UB_TX, 0, 1000);
    SplitTraceRecordPoint(PATH_UB_TX, 1, 2000);
    SplitTraceReset(PATH_UB_TX);
    SUCCEED();
}

TEST(SplitTraceEndTest, EndWithValidCid_ReturnsValidSlot)
{
    auto &pool = GlobalTracePool::Instance();
    ASSERT_TRUE(pool.LazyInit());
    SplitTraceReset(PATH_UB_TX);
    SplitTraceRecordPoint(PATH_UB_TX, 0, 1000);
    SplitTraceRecordPoint(PATH_UB_TX, 1, 2000);
    int16_t idx = pool.AllocAndFillSlot(42, 0xFF, PATH_UB_TX);
    EXPECT_GE(idx, 0);
    SplitTraceReset(PATH_UB_TX);
    GlobalTracePool::Instance().DestroyPool();
}

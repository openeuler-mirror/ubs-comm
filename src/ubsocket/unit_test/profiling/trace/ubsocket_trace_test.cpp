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
#include "ubsocket_trace.h"

using namespace ock::ubs;

class UTraceTest : public testing::Test {
protected:
    void TearDown() override { TracePrintThread::Instance().Stop(); }
};

TEST_F(UTraceTest, RegisterRpcIdOpsNull)
{
    EXPECT_EQ(UBS_INVALID_PARAM, TraceRegistry::RegisterRpcIdOps(nullptr));
}

TEST_F(UTraceTest, RegisterRpcIdOpsNullMembers)
{
    u_external_rpc_id_ops_t ops = {};
    EXPECT_EQ(UBS_INVALID_PARAM, TraceRegistry::RegisterRpcIdOps(&ops));
}

TEST_F(UTraceTest, RegisterRpcIdOpsPartialNull)
{
    u_external_rpc_id_ops_t ops = {};
    ops.get_rpc_id = [](void) -> void * { return nullptr; };
    EXPECT_EQ(UBS_INVALID_PARAM, TraceRegistry::RegisterRpcIdOps(&ops));
}

TEST_F(UTraceTest, RegisterRpcIdOpsValid)
{
    u_external_rpc_id_ops_t ops = {};
    ops.get_rpc_id = [](void) -> void * { return nullptr; };
    ops.get_rpc_call_timestamp = [](void) -> void * { return nullptr; };
    EXPECT_EQ(0, TraceRegistry::RegisterRpcIdOps(&ops));
}

TEST_F(UTraceTest, StartStop)
{
    auto &tp = TracePrintThread::Instance();
    tp.Start();
    tp.Stop();
}

TEST_F(UTraceTest, StartAlreadyRunning)
{
    auto &tp = TracePrintThread::Instance();
    tp.Start();
    tp.Start();
    tp.Stop();
}

TEST_F(UTraceTest, StopNotRunning)
{
    auto &tp = TracePrintThread::Instance();
    tp.Stop();
}

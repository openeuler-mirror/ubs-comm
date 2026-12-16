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
#include <sstream>
#include "ubsocket_prof_tracepoint_dumper.h"
#include "ubsocket_prof_tracer.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfDumperTest : public testing::Test {
protected:
    void SetUp() override
    {
        TracerOptions opt;
        opt.tracepoint_count = 3;
        Tracer::Instance().Init(opt);
        Tracer::Instance().Record(0, "tp0", 100, true);
    }
    void TearDown() override
    {
        Tracer::Instance().UnInit();
        Tracer::tls_group = nullptr;
        Tracer::Instance().trace_groups_.clear();
    }
};

TEST_F(UProfDumperTest, DumpDataWriteSuccess)
{
    DumpThread dumper;
    dumper.file_path_ = "/tmp/ubsocket/unitest/profiling_dumper";
    dumper.DumpData();
}

TEST_F(UProfDumperTest, DumpDataWriteFail)
{
    DumpThread dumper;
    dumper.file_path_ = "/proc/ubsocket_test_dumper_fail";
    dumper.DumpData();
}

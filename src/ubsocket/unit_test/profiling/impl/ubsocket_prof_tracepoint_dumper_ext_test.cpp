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
#include "ubsocket_prof_tracepoint_dumper_ext.h"
#include "ubsocket_prof_tracer_ext.h"

using namespace ock::ubs;
using namespace ock::ubs::profiling;

class UProfDumperExtTest : public testing::Test {
protected:
    void SetUp() override
    {
        TracerOptionsExt opt;
        opt.tracepoint_count = 3;
        TracerExt::Instance().InitExt(opt);
        TracerExt::Instance().RecordExt(0, "tp0", 100, true);
    }
    void TearDown() override
    {
        TracerExt::Instance().UnInitExt();
    }
};

TEST_F(UProfDumperExtTest, DumpDataExtWriteSuccess)
{
    DumpThreadExt dumper;
    dumper.file_path_ = "/tmp/ubsocket/unitest/profiling_dumper_ext";
    dumper.DumpDataExt();
}

TEST_F(UProfDumperExtTest, DumpDataExtWriteFail)
{
    DumpThreadExt dumper;
    dumper.file_path_ = "/proc/ubsocket_test_dumper_ext_fail";
    dumper.DumpDataExt();
}

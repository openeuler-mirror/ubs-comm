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

#include <cerrno>

#include "ubsocket.h"

class UbsocketInitTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
    }

    void TearDown() override
    {
        errno = 0;
    }
};

/* POSIX 出口：入参 NULL 必须返回 -1 + EINVAL（不得透传 UBS_ERROR 的 -2147483647） */
TEST_F(UbsocketInitTest, InitOptions_NullOptions_ReturnsMinusOneEinval)
{
    EXPECT_EQ(-1, ubsocket_init_options(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

/* POSIX 出口：入参 NULL 必须返回 -1 + EINVAL */
TEST_F(UbsocketInitTest, Init_NullOptions_ReturnsMinusOneEinval)
{
    EXPECT_EQ(-1, ubsocket_init(nullptr));
    EXPECT_EQ(EINVAL, errno);
}

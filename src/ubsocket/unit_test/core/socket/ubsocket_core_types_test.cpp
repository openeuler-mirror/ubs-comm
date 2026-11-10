/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#include <gtest/gtest.h>

#include <string>

#include "core/ubsocket_core_types.h"

using namespace ock::ubs;

namespace {

TEST(CoreTypesTest, SocketTypeToStr_ValidValues)
{
    EXPECT_EQ("TCP", SocketTypeToStr(SocketType::SOCK_TYPE_TCP));
    EXPECT_EQ("SHM", SocketTypeToStr(SocketType::SOCK_TYPE_SHM));
    EXPECT_EQ("URMA", SocketTypeToStr(SocketType::SOCK_TYPE_URMA));
}

/* 回归: 非法值必须返回数组末尾的兜底元素, 不得用非法值越界索引 */
TEST(CoreTypesTest, SocketTypeToStr_InvalidValueReturnsFallback)
{
    EXPECT_EQ("UNKNOWN", SocketTypeToStr(static_cast<SocketType>(0xFF)));
    EXPECT_EQ("UNKNOWN", SocketTypeToStr(SocketType::SOCK_TYPE_COUNT));
}

TEST(CoreTypesTest, SocketCreateTypeToStr_ValidValues)
{
    EXPECT_EQ("unknown", SocketCreateTypeToStr(SOCK_CREATE_TYPE_UNKNOWN));
    EXPECT_EQ("listen", SocketCreateTypeToStr(SOCK_CREATE_TYPE_LISTEN));
    EXPECT_EQ("client", SocketCreateTypeToStr(SOCK_CREATE_TYPE_CONNECT));
    EXPECT_EQ("accept", SocketCreateTypeToStr(SOCK_CREATE_TYPE_ACCEPT));
}

/* 回归: 非法值必须返回数组末尾的兜底元素, 不得用非法值越界索引 */
TEST(CoreTypesTest, SocketCreateTypeToStr_InvalidValueReturnsFallback)
{
    EXPECT_EQ("unknown", SocketCreateTypeToStr(static_cast<SocketCreateType>(0xFF)));
    EXPECT_EQ("unknown", SocketCreateTypeToStr(SOCK_CREATE_TYPE_COUNT));
}

} // namespace

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#define _GNU_SOURCE 1

#include <gtest/gtest.h>
#include <cstdlib>

#include "common/ubsocket_defines.h"
#include "umq_setting.h"

using namespace ock::ubs;
using namespace umq;

class UmqSettingMultiLevelTest : public ::testing::Test {
protected:
    void SetUp() override {}
    void TearDown() override {}
};

// ==================== GetIOBufSize ====================

TEST_F(UmqSettingMultiLevelTest, GetIOBufSize_Returns4KMinusDiffByDefault)
{
    EXPECT_EQ(UmqSetting::GetIOBufSize(), static_cast<uint32_t>(SIZE_4K - IOBUF_DIFF));
    EXPECT_EQ(UmqSetting::GetIOBufSize(), 4064u);
}

TEST_F(UmqSettingMultiLevelTest, GetIOBufSizeByClass_Sc0EqualsGetIOBufSize)
{
    EXPECT_EQ(UmqSetting::GetIOBufSizeByClass(0), UmqSetting::GetIOBufSize());
}

TEST_F(UmqSettingMultiLevelTest, GetIOBufSizeByClass_Sc1LargerThanSc0)
{
    EXPECT_GT(UmqSetting::GetIOBufSizeByClass(1), UmqSetting::GetIOBufSizeByClass(0));
}

// ==================== GetSizeClassCount ====================

TEST_F(UmqSettingMultiLevelTest, GetSizeClassCount_DefaultIs3)
{
    EXPECT_EQ(UmqSetting::GetSizeClassCount(), 3u);
}

// ==================== GetSizeClassByDataSize ====================

TEST_F(UmqSettingMultiLevelTest, GetSizeClassByDataSize_4KReturns1)
{
    EXPECT_EQ(UmqSetting::GetSizeClassByDataSize(SIZE_4K), 1u);
}

TEST_F(UmqSettingMultiLevelTest, GetSizeClassByDataSize_64KReturns2)
{
    EXPECT_EQ(UmqSetting::GetSizeClassByDataSize(SIZE_64K), 2u);
}

// ==================== GetRXBufCountsByClass ====================

TEST_F(UmqSettingMultiLevelTest, GetRXBufCountsByClass_EqualDistribution)
{
    uint32_t counts[UMQ_SIZE_CLASS_MAX] = {0};
    UmqSetting::GetRXBufCountsByClass(100, counts, UMQ_SIZE_CLASS_MAX);
    uint32_t total = 0;
    for (uint32_t sc = 0; sc < UmqSetting::GetSizeClassCount(); sc++) {
        total += counts[sc];
    }
    EXPECT_EQ(total, 100u);
}

TEST_F(UmqSettingMultiLevelTest, GetRXBufCountsByClass_AllInClassZero)
{
    uint32_t counts[UMQ_SIZE_CLASS_MAX] = {0};
    UmqSetting::GetRXBufCountsByClass(100, counts, UMQ_SIZE_CLASS_MAX);
    EXPECT_EQ(counts[0], 100u);
    for (uint32_t sc = 1; sc < UmqSetting::GetSizeClassCount(); sc++) {
        EXPECT_EQ(counts[sc], 0u);
    }
}

// ==================== FloorMask ====================

TEST_F(UmqSettingMultiLevelTest, FloorMask_Returns4KMaskByDefault)
{
    EXPECT_EQ(UmqSetting::FloorMask(), SIZE_4K - MASK_DIFF);
    EXPECT_EQ(UmqSetting::FloorMask(), static_cast<uint64_t>(4095));
}

TEST_F(UmqSettingMultiLevelTest, FloorMask_IsPower2MinusOne)
{
    uint64_t mask = UmqSetting::FloorMask();
    EXPECT_EQ((mask & (mask + 1)), static_cast<uint64_t>(0));
}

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

#include "core/urma/urma_errno_converter.h"

using namespace ock::ubs::urma;

class UrmaErrnoConverterTest : public ::testing::Test {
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

// ---- Convert(urma_status_t, UrmaApiGroup)：status 型接口返回值 ----

TEST_F(UrmaErrnoConverterTest, Convert_StatusSuccess_ReturnsZero)
{
    // URMA_SUCCESS(0) = 成功，返回 0（与 group 无关）
    EXPECT_EQ(0, UrmaErrnoConverter::Convert(URMA_SUCCESS, UrmaApiGroup::UAG_LIFECYCLE));
    EXPECT_EQ(0, UrmaErrnoConverter::Convert(URMA_SUCCESS, UrmaApiGroup::UAG_DATA_PATH));
}

TEST_F(UrmaErrnoConverterTest, Convert_KnownStatus_PassesThroughRegardlessOfGroup)
{
    // urma_opcode.h 将 URMA_E* 定义为同名 errno 别名，数值相同即透传，与 group 无关
    EXPECT_EQ(EAGAIN, UrmaErrnoConverter::Convert(URMA_EAGAIN, UrmaApiGroup::UAG_LIFECYCLE));
    EXPECT_EQ(ENOMEM, UrmaErrnoConverter::Convert(URMA_ENOMEM, UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(EPERM, UrmaErrnoConverter::Convert(URMA_ENOPERM, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(ETIMEDOUT, UrmaErrnoConverter::Convert(URMA_ETIMEOUT, UrmaApiGroup::UAG_CONTEXT));
    EXPECT_EQ(EINVAL, UrmaErrnoConverter::Convert(URMA_EINVAL, UrmaApiGroup::UAG_COMPLETION));
    EXPECT_EQ(EEXIST, UrmaErrnoConverter::Convert(URMA_EEXIST, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(EINPROGRESS, UrmaErrnoConverter::Convert(URMA_EINPROGRESS, UrmaApiGroup::UAG_DATA_PATH));
}

TEST_F(UrmaErrnoConverterTest, Convert_UrmaFail_DeviceGroup_ReturnsEnodev)
{
    // URMA_FAIL 无具体错误信息：生命周期/设备发现组兜底 ENODEV（设备/驱动不可用）
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_LIFECYCLE));
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_DEVICE));
}

TEST_F(UrmaErrnoConverterTest, Convert_UrmaFail_OtherGroups_ReturnsEIO)
{
    // 其余组兜底 EIO（驱动级操作失败）
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_CONTEXT));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(URMA_FAIL, UrmaApiGroup::UAG_COMPLETION));
}

TEST_F(UrmaErrnoConverterTest, Convert_UnknownStatus_DeviceGroup_ReturnsEnodev)
{
    // 未知 status 值（非已知 URMA_E*，也非 URMA_FAIL）不再透传，落到组兜底
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_DEVICE));
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_LIFECYCLE));
}

TEST_F(UrmaErrnoConverterTest, Convert_UnknownStatus_OtherGroups_ReturnsEIO)
{
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_CONTEXT));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(EIO, UrmaErrnoConverter::Convert(static_cast<urma_status_t>(9999), UrmaApiGroup::UAG_COMPLETION));
}

// ---- ConvertErrno(int, UrmaApiGroup)：指针型 NULL / int 型 -1 后捕获的 errno ----

TEST_F(UrmaErrnoConverterTest, ConvertErrno_CapturedErrno_PassesThroughRegardlessOfGroup)
{
    // 驱动明确设置的 errno 已是合法 POSIX errno，原样透传
    EXPECT_EQ(EBADF, UrmaErrnoConverter::ConvertErrno(EBADF, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(ECONNRESET, UrmaErrnoConverter::ConvertErrno(ECONNRESET, UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::ConvertErrno(ENODEV, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(ENOMEM, UrmaErrnoConverter::ConvertErrno(ENOMEM, UrmaApiGroup::UAG_LIFECYCLE));
}

TEST_F(UrmaErrnoConverterTest, ConvertErrno_Zero_DeviceGroup_ReturnsEnodev)
{
    // 驱动未设置 errno（调用前 errno=0 后仍为 0）：设备发现组兜底 ENODEV
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::ConvertErrno(0, UrmaApiGroup::UAG_DEVICE));
}

TEST_F(UrmaErrnoConverterTest, ConvertErrno_Zero_OtherGroups_ReturnsEIO)
{
    // 驱动未设置 errno：其余组兜底 EIO
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(0, UrmaApiGroup::UAG_CONTEXT));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(0, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(0, UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(0, UrmaApiGroup::UAG_COMPLETION));
}

TEST_F(UrmaErrnoConverterTest, ConvertErrno_Negative_DeviceGroup_ReturnsEnodev)
{
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::ConvertErrno(-1, UrmaApiGroup::UAG_DEVICE));
    EXPECT_EQ(ENODEV, UrmaErrnoConverter::ConvertErrno(-9999, UrmaApiGroup::UAG_LIFECYCLE));
}

TEST_F(UrmaErrnoConverterTest, ConvertErrno_Negative_OtherGroups_ReturnsEIO)
{
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(-1, UrmaApiGroup::UAG_CONTEXT));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(-9999, UrmaApiGroup::UAG_RESOURCE));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(-1, UrmaApiGroup::UAG_DATA_PATH));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertErrno(-1, UrmaApiGroup::UAG_COMPLETION));
}

// ---- ConvertCrStatus(urma_cr_status_t)：CR 完成状态忠实表 ----

TEST_F(UrmaErrnoConverterTest, ConvertCr_Success_ReturnsZero)
{
    EXPECT_EQ(0, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_SUCCESS));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_RnrRetryExc_ReturnsEAGAIN)
{
    EXPECT_EQ(EAGAIN, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_RNR_RETRY_CNT_EXC_ERR));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_AckTimeout_ReturnsETIMEDOUT)
{
    EXPECT_EQ(ETIMEDOUT, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_ACK_TIMEOUT_ERR));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_AccessError_ReturnsEACCES)
{
    EXPECT_EQ(EACCES, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_LOC_ACCESS_ERR));
    EXPECT_EQ(EACCES, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_REM_ACCESS_ABORT_ERR));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_LenError_ReturnsEMSGSIZE)
{
    EXPECT_EQ(EMSGSIZE, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_LOC_LEN_ERR));
    EXPECT_EQ(EMSGSIZE, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_REM_RESP_LEN_ERR));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_OperationError_ReturnsEIO)
{
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_LOC_OPERATION_ERR));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_REM_OPERATION_ERR));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_FlushError_ReturnsENETRESET)
{
    EXPECT_EQ(ENETRESET, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_WR_FLUSH_ERR));
    EXPECT_EQ(ENETRESET, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_WR_FLUSH_ERR_DONE));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_DataPoison_ReturnsEIO)
{
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_LOC_DATA_POISON));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_REM_DATA_POISON));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_Unlisted_ReturnsEIO)
{
    // 未在忠实表中显式列出的 CR 状态统一兜底 EIO
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_UNSUPPORTED_OPCODE_ERR));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_REM_UNSUPPORTED_REQ_ERR));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_WR_SUSPEND_DONE));
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(URMA_CR_WR_UNHANDLED));
}

TEST_F(UrmaErrnoConverterTest, ConvertCr_UnknownValue_ReturnsEIO)
{
    EXPECT_EQ(EIO, UrmaErrnoConverter::ConvertCrStatus(static_cast<urma_cr_status_t>(9999)));
}

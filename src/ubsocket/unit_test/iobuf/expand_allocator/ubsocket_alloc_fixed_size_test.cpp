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

#include "iobuf/expand_allocator/ubsocket_alloc_fixed_size.h"

using namespace ock::ubs;
using namespace ock::ubs::allocator;

namespace {
FixedAllocatorOptions MakeOptions()
{
    FixedAllocatorOptions opts;
    opts.pool_space_start_tb = 2;
    opts.pool_space_size_gb = 4;
    opts.block_size_mb = 8;
    opts.init_block_count = 2;
    opts.mini_block_size_kb = 8;
    opts.async_expand = false;
    opts.expanded_callback = [](uintptr_t, uint64_t, uint32_t) { return UBS_OK; };
    return opts;
}
}

class FixedAllocatorTest : public testing::Test {
protected:
    FixedAllocator alloc_;

    void TearDown() override
    {
        alloc_.UnInit();
    }
};

TEST_F(FixedAllocatorTest, AllocateWithoutInit)
{
    uintptr_t addr = 0;
    EXPECT_FALSE(alloc_.Allocate(addr));
}

TEST_F(FixedAllocatorTest, FreeWithoutInit)
{
    alloc_.Free(0x1000);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, BatchAllocateWithoutInit)
{
    uintptr_t *p = nullptr;
    EXPECT_FALSE(alloc_.BatchAllocate(8, p));
}

TEST_F(FixedAllocatorTest, BatchFreeWithoutInit)
{
    uintptr_t addrs[2] = {0};
    alloc_.BatchFree(2, addrs);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, BatchAllocateWithLinkListWithoutInit)
{
    FixedLinkedBlock *blocks = nullptr;
    EXPECT_FALSE(alloc_.BatchAllocateWithLinkList(8, blocks));
}

TEST_F(FixedAllocatorTest, BatchInRangeWithoutInit)
{
    uintptr_t addrs[1] = {0x1000};
    uint64_t sizes[1] = {64};
    EXPECT_FALSE(alloc_.BatchInRange(1, addrs, sizes));
}

TEST_F(FixedAllocatorTest, DirectAllocateWithoutInit)
{
    uintptr_t addr = 0;
    EXPECT_FALSE(alloc_.DirectAllocate(4096, addr));
}

TEST_F(FixedAllocatorTest, DirectFreeWithoutInit)
{
    alloc_.DirectFree(0x1000);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, InRangeWithoutInit)
{
    EXPECT_FALSE(alloc_.InRange(0x1000, 64));
}

TEST_F(FixedAllocatorTest, GetStatsWithoutInit)
{
    auto stats = alloc_.GetStats();
    (void)stats;
    SUCCEED();
}

TEST_F(FixedAllocatorTest, UnInitWithoutInit)
{
    alloc_.UnInit();
    SUCCEED();
}

TEST_F(FixedAllocatorTest, InitAlreadyInited)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.Init(opts), UBS_OK);
}

TEST_F(FixedAllocatorTest, InitVerifyOptionsFail)
{
    auto opts = MakeOptions();
    opts.expanded_callback = nullptr;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(FixedAllocatorTest, MiniBlockHeadAfterInit)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.MiniBlockHead(0x1234), 0x0000ULL);
    EXPECT_EQ(alloc_.MiniBlockHead(0x5678), 0x4000ULL);
}

TEST_F(FixedAllocatorTest, GetStatsWithInit)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    auto stats = alloc_.GetStats();
    (void)stats;
    SUCCEED();
}

TEST_F(FixedAllocatorTest, VerifyOptionsNullCallbackFails)
{
    auto opts = MakeOptions();
    opts.expanded_callback = nullptr;
    EXPECT_NE(alloc_.VerifyOptions(opts), UBS_OK);
}

TEST_F(FixedAllocatorTest, UnInitInnerAfterInit)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.UnInitInner();
    EXPECT_FALSE(alloc_.InRange(0x1000, 64));
}

TEST_F(FixedAllocatorTest, BatchAllocateZeroBatchSize)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t dummy[1] = {0};
    uintptr_t *p = dummy;
    EXPECT_FALSE(alloc_.BatchAllocate(0, p));
}

TEST_F(FixedAllocatorTest, BatchAllocateNullAddresses)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t *p = nullptr;
    EXPECT_FALSE(alloc_.BatchAllocate(8, p));
}

TEST_F(FixedAllocatorTest, BatchFreeZeroBatchSize)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t dummy[1] = {0};
    alloc_.BatchFree(0, dummy);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, BatchFreeNullAddresses)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.BatchFree(8, nullptr);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, BatchInRangeZeroBatchSize)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_FALSE(alloc_.BatchInRange(0, nullptr, nullptr));
}

TEST_F(FixedAllocatorTest, DirectAllocateZeroSize)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addr = 0;
    EXPECT_FALSE(alloc_.DirectAllocate(0, addr));
}

TEST_F(FixedAllocatorTest, FreeZeroAddress)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.Free(0);
    SUCCEED();
}

TEST_F(FixedAllocatorTest, InRangeZeroAddress)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_FALSE(alloc_.InRange(0, 64));
}

TEST_F(FixedAllocatorTest, InRangeZeroSize)
{
    auto opts = MakeOptions();
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_FALSE(alloc_.InRange(0x1000, 0));
}

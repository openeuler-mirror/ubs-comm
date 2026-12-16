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

#include "iobuf/static_allocator/ubsocket_alloc_static_fixed_size.h"

using namespace ock::ubs;
using namespace ock::ubs::allocator;

namespace {
StaticFixedAllocOptions MakeOptions(uintptr_t addr, bool aligned = false)
{
    StaticFixedAllocOptions opts;
    opts.mini_block_size_kb = 128;
    opts.mini_block_count = 8;
    opts.gc_mem_size_mb = 1;
    opts.gc_mem_start_address = addr;
    opts.enable_aligned_alloc = aligned;
    return opts;
}
}

class StaticFixedAllocatorTest : public testing::Test {
protected:
    StaticFixedAllocator alloc_;
    void *mem_ = nullptr;
    uintptr_t mem_addr_ = 0;

    void SetUp() override
    {
        mem_ = std::malloc(1024 * 1024);
        ASSERT_NE(mem_, nullptr);
        mem_addr_ = reinterpret_cast<uintptr_t>(mem_);
    }

    void TearDown() override
    {
        alloc_.UnInit();
        std::free(mem_);
    }
};

/* ---- not-initialized early-return paths ---- */
TEST_F(StaticFixedAllocatorTest, TcAllocateWithoutInit)
{
    uintptr_t out = 0;
    EXPECT_FALSE(alloc_.TcAllocate(out));
}

TEST_F(StaticFixedAllocatorTest, TcFreeZeroWithoutInit)
{
    alloc_.TcFree(0);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, TcFreeWithoutInit)
{
    alloc_.TcFree(0x1000);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, GcAllocateNullOut)
{
    uintptr_t *p = nullptr;
    EXPECT_EQ(alloc_.GcAllocate(p, 4), 0U);
}

TEST_F(StaticFixedAllocatorTest, GcAllocateZeroDemand)
{
    uintptr_t addrs[1] = {0};
    uintptr_t *p = addrs;
    EXPECT_EQ(alloc_.GcAllocate(p, 0), 0U);
}

TEST_F(StaticFixedAllocatorTest, GcAllocateWithoutInit)
{
    uintptr_t addrs[4] = {0};
    uintptr_t *p = addrs;
    EXPECT_EQ(alloc_.GcAllocate(p, 4), 0U);
}

TEST_F(StaticFixedAllocatorTest, GcFreeNullPtr)
{
    alloc_.GcFree(nullptr, 4);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, GcFreeZeroSize)
{
    uintptr_t addrs[1] = {0};
    alloc_.GcFree(addrs, 0);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, GcFreeWithoutInit)
{
    uintptr_t addrs[1] = {0x1000};
    alloc_.GcFree(addrs, 1);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, GetMemStartAddressWithoutInit)
{
    uintptr_t out = 0;
    EXPECT_FALSE(alloc_.GetMemStartAddress(out));
}

TEST_F(StaticFixedAllocatorTest, GetMemSizeWithoutInit)
{
    EXPECT_EQ(alloc_.GetMemSize(), 0U);
}

TEST_F(StaticFixedAllocatorTest, GetBlockCountWithoutInit)
{
    EXPECT_EQ(alloc_.GetBlockCount(), 0U);
}

TEST_F(StaticFixedAllocatorTest, FreeBlockCountWithoutInit)
{
    EXPECT_EQ(alloc_.FreeBlockCount(), 0U);
}

TEST_F(StaticFixedAllocatorTest, UnInitWithoutInit)
{
    alloc_.UnInit();
    SUCCEED();
}

/* ---- gc_==nullptr with manually-set inited_ (covers step3 branch) ---- */
TEST_F(StaticFixedAllocatorTest, GcAllocateGcNullManualState)
{
    alloc_.inited_ = true;
    alloc_.gc_ = nullptr;
    uintptr_t addrs[1] = {0};
    uintptr_t *p = addrs;
    EXPECT_EQ(alloc_.GcAllocate(p, 1), 0U);
}

TEST_F(StaticFixedAllocatorTest, GcFreeGcNullManualState)
{
    alloc_.inited_ = true;
    alloc_.gc_ = nullptr;
    uintptr_t addrs[1] = {0x1000};
    alloc_.GcFree(addrs, 1);
    SUCCEED();
}

/* ---- Init failure paths ---- */
TEST_F(StaticFixedAllocatorTest, InitZeroBlockSizeFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.mini_block_size_kb = 0;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitZeroBlockCountFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.mini_block_count = 0;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitBlockCountNotMultipleOfBatchFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.mini_block_count = 7;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitZeroStartAddressFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.gc_mem_start_address = 0;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitZeroMemSizeFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.gc_mem_size_mb = 0;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitTotalSizeMismatchFails)
{
    auto opts = MakeOptions(mem_addr_);
    opts.gc_mem_size_mb = 2;
    EXPECT_NE(alloc_.Init(opts), UBS_OK);
}

/* ---- Init success + already inited ---- */
TEST_F(StaticFixedAllocatorTest, InitSuccess)
{
    auto opts = MakeOptions(mem_addr_);
    EXPECT_EQ(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticFixedAllocatorTest, InitAlreadyInited)
{
    auto opts = MakeOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.Init(opts), UBS_OK);
}

/* ---- aligned mode tests ---- */
TEST_F(StaticFixedAllocatorTest, AlignedInitAndGetters)
{
    auto opts = MakeOptions(mem_addr_, true);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addr = 0;
    EXPECT_TRUE(alloc_.GetMemStartAddress(addr));
    EXPECT_EQ(addr, mem_addr_);
    EXPECT_EQ(alloc_.GetMemSize(), 1024 * 1024ULL);
    EXPECT_EQ(alloc_.GetBlockCount(), 8U);
    EXPECT_EQ(alloc_.FreeBlockCount(), 8U);
}

TEST_F(StaticFixedAllocatorTest, AlignedTcAllocateAndFree)
{
    auto opts = MakeOptions(mem_addr_, true);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addr1 = 0;
    EXPECT_TRUE(alloc_.TcAllocate(addr1));
    EXPECT_NE(addr1, 0ULL);
    EXPECT_EQ(alloc_.FreeBlockCount(), 0U);
    alloc_.TcFree(addr1);
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, AlignedGcAllocateReturnsZero)
{
    auto opts = MakeOptions(mem_addr_, true);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addrs[4] = {0};
    uintptr_t *p = addrs;
    EXPECT_EQ(alloc_.GcAllocate(p, 4), 0U);
}

TEST_F(StaticFixedAllocatorTest, AlignedGcFreeNoOp)
{
    auto opts = MakeOptions(mem_addr_, true);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addrs[1] = {0x1000};
    alloc_.GcFree(addrs, 1);
    SUCCEED();
}

/* ---- unaligned mode tests ---- */
TEST_F(StaticFixedAllocatorTest, UnalignedGcAllocateAndFree)
{
    auto opts = MakeOptions(mem_addr_, false);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t addrs[4] = {0};
    uintptr_t *p = addrs;
    uint32_t count = alloc_.GcAllocate(p, 4);
    EXPECT_EQ(count, 4U);
    alloc_.GcFree(p, static_cast<uint16_t>(count));
    SUCCEED();
}

TEST_F(StaticFixedAllocatorTest, UnalignedTcAllocateReturnsFalse)
{
    auto opts = MakeOptions(mem_addr_, false);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uintptr_t out = 0;
    EXPECT_FALSE(alloc_.TcAllocate(out));
}

TEST_F(StaticFixedAllocatorTest, UnalignedFreeBlockCount)
{
    auto opts = MakeOptions(mem_addr_, false);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.FreeBlockCount(), 8U);
}

/* ---- UnInit after init ---- */
TEST_F(StaticFixedAllocatorTest, UnInitAfterInit)
{
    auto opts = MakeOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.UnInit();
    EXPECT_EQ(alloc_.GetBlockCount(), 0U);
    EXPECT_EQ(alloc_.GetMemSize(), 0U);
    EXPECT_EQ(alloc_.FreeBlockCount(), 0U);
}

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

#include <mockcpp/mockcpp.hpp>

#include "iobuf/static_allocator/ubsocket_alloc_static_fixed_size_hash.h"

using namespace ock::ubs;
using namespace ock::ubs::allocator;

namespace {
StaticFixedAllocOptions MakeValidOptions(uintptr_t addr)
{
    StaticFixedAllocOptions opts;
    opts.mini_block_size_kb = 256;
    opts.mini_block_count = 4;
    opts.gc_mem_size_mb = 1;
    opts.gc_mem_start_address = addr;
    return opts;
}
}

class StaticHashAllocatorTest : public testing::Test {
protected:
    StaticHashAllocator alloc_;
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

TEST_F(StaticHashAllocatorTest, InitSuccess)
{
    auto opts = MakeValidOptions(mem_addr_);
    EXPECT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.BaseAddress(), mem_addr_);
    EXPECT_EQ(alloc_.TotalBlockCount(), 4U);
    EXPECT_EQ(alloc_.FreeBlockCount(), 4U);
}

TEST_F(StaticHashAllocatorTest, InitAlreadyInited)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.Init(opts), UBS_OK);
}

TEST_F(StaticHashAllocatorTest, InitZeroBlockSizeFails)
{
    auto opts = MakeValidOptions(mem_addr_);
    opts.mini_block_size_kb = 0;
    EXPECT_EQ(alloc_.Init(opts), UBS_INVALID_PARAM);
}

TEST_F(StaticHashAllocatorTest, InitZeroBlockCountFails)
{
    auto opts = MakeValidOptions(mem_addr_);
    opts.mini_block_count = 0;
    EXPECT_EQ(alloc_.Init(opts), UBS_INVALID_PARAM);
}

TEST_F(StaticHashAllocatorTest, InitTotalSizeMismatchFails)
{
    auto opts = MakeValidOptions(mem_addr_);
    opts.gc_mem_size_mb = 2;
    EXPECT_EQ(alloc_.Init(opts), UBS_INVALID_PARAM);
}

TEST_F(StaticHashAllocatorTest, InitZeroStartAddressFails)
{
    auto opts = MakeValidOptions(mem_addr_);
    opts.gc_mem_start_address = 0;
    EXPECT_EQ(alloc_.Init(opts), UBS_INVALID_PARAM);
}

TEST_F(StaticHashAllocatorTest, InitZeroMemSizeFails)
{
    auto opts = MakeValidOptions(mem_addr_);
    opts.gc_mem_size_mb = 0;
    EXPECT_EQ(alloc_.Init(opts), UBS_INVALID_PARAM);
}

TEST_F(StaticHashAllocatorTest, InitBucketsFailReturnsError)
{
    auto opts = MakeValidOptions(mem_addr_);
    MOCKER_CPP(::pthread_spin_init).stubs().will(returnValue(0)).then(returnValue(1));
    MOCKER_CPP(::pthread_spin_destroy).stubs().will(returnValue(0));
    EXPECT_EQ(alloc_.Init(opts), UBS_ERROR);
    GlobalMockObject::verify();
}

TEST_F(StaticHashAllocatorTest, UnInitWithoutInit)
{
    alloc_.UnInit();
    SUCCEED();
}

TEST_F(StaticHashAllocatorTest, UnInitAfterInit)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.UnInit();
    EXPECT_EQ(alloc_.BaseAddress(), 0U);
    EXPECT_EQ(alloc_.TotalBlockCount(), 0U);
    EXPECT_EQ(alloc_.FreeBlockCount(), 0U);
}

TEST_F(StaticHashAllocatorTest, AllocateSuccess)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uint32_t index = 0;
    void *addr = nullptr;
    EXPECT_TRUE(alloc_.Allocate(index, addr));
    EXPECT_NE(addr, nullptr);
    EXPECT_LT(index, 4U);
}

TEST_F(StaticHashAllocatorTest, AllocateNoFreeBlocks)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    for (int i = 0; i < 4; i++) {
        uint32_t idx = 0;
        void *a = nullptr;
        ASSERT_TRUE(alloc_.Allocate(idx, a));
    }
    uint32_t index = 0;
    void *addr = nullptr;
    EXPECT_FALSE(alloc_.Allocate(index, addr));
}

TEST_F(StaticHashAllocatorTest, AllocateAllBucketsEmpty)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    for (int i = 0; i < 4; i++) {
        uint32_t idx = 0;
        void *a = nullptr;
        ASSERT_TRUE(alloc_.Allocate(idx, a));
    }
    alloc_.free_blocks_.store(1, std::memory_order_relaxed);
    uint32_t index = 0;
    void *addr = nullptr;
    EXPECT_FALSE(alloc_.Allocate(index, addr));
}

TEST_F(StaticHashAllocatorTest, FreeInvalidIndex)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    alloc_.Free(100);
    SUCCEED();
}

TEST_F(StaticHashAllocatorTest, FreeWithoutInit)
{
    alloc_.Free(0);
    SUCCEED();
}

TEST_F(StaticHashAllocatorTest, AllocateFreeReallocate)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    uint32_t idx1 = 0;
    void *a1 = nullptr;
    ASSERT_TRUE(alloc_.Allocate(idx1, a1));
    alloc_.Free(idx1);
    uint32_t idx2 = 0;
    void *a2 = nullptr;
    EXPECT_TRUE(alloc_.Allocate(idx2, a2));
    alloc_.Free(idx2);
}

TEST_F(StaticHashAllocatorTest, GetAddressByIndexValid)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    void *addr = alloc_.GetAddressByIndex(0);
    EXPECT_NE(addr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(addr), mem_addr_);
}

TEST_F(StaticHashAllocatorTest, GetAddressByIndexInvalidIndex)
{
    auto opts = MakeValidOptions(mem_addr_);
    ASSERT_EQ(alloc_.Init(opts), UBS_OK);
    EXPECT_EQ(alloc_.GetAddressByIndex(100), nullptr);
}

TEST_F(StaticHashAllocatorTest, GetAddressByIndexWithoutInit)
{
    EXPECT_EQ(alloc_.GetAddressByIndex(0), nullptr);
}

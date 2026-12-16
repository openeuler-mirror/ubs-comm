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
#include <mockcpp/mockcpp.hpp>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "common/ubsocket_obj_pool.h"

using namespace ock::ubs;

namespace {
constexpr uint16_t TEST_BLOCK_SIZE_MB = 1;
constexpr uint16_t TEST_MINI_BLOCK_SIZE = 4096;
constexpr uint16_t TEST_BATCH_COUNT = 8;
/* 一个 super block 内 mini block 总数: 1MB / 4096 = 256 */
constexpr uint32_t TEST_MINI_BLOCKS_PER_SUPER = 256U;
constexpr uint16_t TEST_INVALID_BLOCK_SIZE_MB_ZERO = 0;
constexpr uint16_t TEST_INVALID_BLOCK_SIZE_MB_OVER = 257;
constexpr uint16_t TEST_INVALID_BATCH_TOO_SMALL = 7;
constexpr uint16_t TEST_INVALID_BATCH_TOO_LARGE = 257;
constexpr uint16_t TEST_MINI_BLOCK_TOO_SMALL = 8;
constexpr uint16_t TEST_RATIO_MINI_BLOCK_SIZE = 4096;
constexpr uint16_t TEST_RATIO_BATCH_COUNT = 256;
constexpr uint16_t TEST_NOT_MULTIPLE_MINI_BLOCK_SIZE = 4097;

ObjectPoolOptions MakeValidOptions()
{
    ObjectPoolOptions opts;
    opts.block_size_mb = TEST_BLOCK_SIZE_MB;
    opts.mini_block_size_bytes = TEST_MINI_BLOCK_SIZE;
    opts.tc_batch_alloc_count = TEST_BATCH_COUNT;
    return opts;
}

/*
 * 统一 API 入口 helper: ALWAYS_INLINE 的 obj_pool 函数按调用点生成内联副本,
 * 每个 API 只保留一个调用点, 让分支实例累积所有用例的路径命中, 避免分母膨胀。
 */
ObjectGlobalCachePtr MakePool(const std::string &name)
{
    return MakeRef<ObjectGlobalCache>(name, MakeValidOptions());
}

ock::ubs::Result InitPool(const ObjectGlobalCachePtr &pool)
{
    return pool->Initialize();
}

void UninitPool(const ObjectGlobalCachePtr &pool)
{
    pool->UnInitialize();
}

std::string PoolToString(const ObjectGlobalCachePtr &pool)
{
    return pool->ToString();
}

ock::ubs::Result PoolBatchFree(const ObjectGlobalCachePtr &pool, MemMiniBlock *head)
{
    return pool->BatchFree(head);
}

void *TcAlloc(ObjectThreadCache &tc)
{
    return tc.Allocate();
}

void TcFree(ObjectThreadCache &tc, void *ptr)
{
    tc.Free(ptr);
}

void CacheRebind(ObjectThreadCache &tc, ObjectGlobalCache *pool)
{
    tc.Rebind(pool);
}

std::string TcToString(ObjectThreadCache &tc)
{
    return tc.ToString();
}
} // namespace

class UbsocketObjPoolTest : public ::testing::Test {
protected:
    void TearDown() override
    {
        GlobalMockObject::verify();
    }
};

/* ======================== Initialize / Validate ======================== */

TEST_F(UbsocketObjPoolTest, Initialize_ValidOptions_TwiceReturnsOk)
{
    auto pool = MakePool("ut_pool");
    EXPECT_EQ(UBS_OK, InitPool(pool));
    /* 重复初始化幂等 */
    EXPECT_EQ(UBS_OK, InitPool(pool));
    EXPECT_FALSE(PoolToString(pool).empty());
    UninitPool(pool);
    /* 重复反初始化幂等 */
    UninitPool(pool);
}

TEST_F(UbsocketObjPoolTest, Initialize_BlockSizeZero_ReturnsInvalidParam)
{
    ObjectPoolOptions opts = MakeValidOptions();
    opts.block_size_mb = TEST_INVALID_BLOCK_SIZE_MB_ZERO;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_BlockSizeOver256_ReturnsInvalidParam)
{
    ObjectPoolOptions opts = MakeValidOptions();
    opts.block_size_mb = TEST_INVALID_BLOCK_SIZE_MB_OVER;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_BatchCountTooSmall_ReturnsInvalidParam)
{
    ObjectPoolOptions opts = MakeValidOptions();
    opts.tc_batch_alloc_count = TEST_INVALID_BATCH_TOO_SMALL;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_BatchCountTooLarge_ReturnsInvalidParam)
{
    ObjectPoolOptions opts = MakeValidOptions();
    opts.tc_batch_alloc_count = TEST_INVALID_BATCH_TOO_LARGE;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_MiniBlockTooSmall_ReturnsInvalidParam)
{
    ObjectPoolOptions opts = MakeValidOptions();
    opts.mini_block_size_bytes = TEST_MINI_BLOCK_TOO_SMALL;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_BatchRatioTooLarge_ReturnsInvalidParam)
{
    /* mini * batch * 16 = 4096 * 256 * 16 = 256MB > block_size_mb=1 */
    ObjectPoolOptions opts = MakeValidOptions();
    opts.mini_block_size_bytes = TEST_RATIO_MINI_BLOCK_SIZE;
    opts.tc_batch_alloc_count = TEST_RATIO_BATCH_COUNT;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_SuperBlockNotMultiple_ReturnsInvalidParam)
{
    /* 4097 * 8 = 32776 不整除 1MB */
    ObjectPoolOptions opts = MakeValidOptions();
    opts.mini_block_size_bytes = TEST_NOT_MULTIPLE_MINI_BLOCK_SIZE;
    auto pool = MakeRef<ObjectGlobalCache>("ut_pool", opts);
    EXPECT_EQ(UBS_INVALID_PARAM, InitPool(pool));
}

TEST_F(UbsocketObjPoolTest, Initialize_MemalignFails_ReturnsMallocFailed)
{
    MOCKER_CPP(::memalign).stubs().will(returnValue(static_cast<void *>(nullptr)));
    auto pool = MakePool("ut_pool");
    EXPECT_EQ(UBS_MALLOC_FAILED, InitPool(pool));
}

/* ======================== Allocate / Free 主流程 ======================== */

TEST_F(UbsocketObjPoolTest, Allocate_FreeRoundTrip_BlocksDistinctAndReusable)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    ObjectThreadCache tc(pool.Get());

    std::vector<void *> ptrs;
    std::set<void *> uniq;
    /* 循环内同一个调用点实例覆盖: 首批 BatchAlloc 路径 + 后续空闲链表快速路径 */
    for (uint32_t i = 0; i < 2U * TEST_BATCH_COUNT; ++i) {
        void *ptr = TcAlloc(tc);
        ASSERT_NE(nullptr, ptr);
        ptrs.push_back(ptr);
        uniq.insert(ptr);
    }
    EXPECT_EQ(ptrs.size(), uniq.size());

    /* 归还触发批量回收到全局池的路径 */
    for (void *ptr : ptrs) {
        TcFree(tc, ptr);
    }
    /* 再次分配可复用归还的块 */
    void *ptr = TcAlloc(tc);
    EXPECT_NE(nullptr, ptr);
    TcFree(tc, ptr);
}

TEST_F(UbsocketObjPoolTest, Free_NullPointer_IsNoop)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    ObjectThreadCache tc(pool.Get());
    TcFree(tc, nullptr);
    EXPECT_NE(std::string::npos, TcToString(tc).find("net-thread-cache"));
}

TEST_F(UbsocketObjPoolTest, Allocate_BeforePoolInited_ReturnsNull)
{
    auto pool = MakePool("ut_pool");
    ObjectThreadCache tc(pool.Get());
    EXPECT_EQ(nullptr, TcAlloc(tc));
}

TEST_F(UbsocketObjPoolTest, Free_AfterPoolUninitialized_IsDropped)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    {
        ObjectThreadCache tc(pool.Get());
        void *ptr = TcAlloc(tc);
        ASSERT_NE(nullptr, ptr);
        UninitPool(pool);
        /* 池已销毁: Free 静默丢弃, 不写已释放内存 */
        TcFree(tc, ptr);
        /* 析构走 FreeAllToGlobalCache 的池已销毁分支, 丢弃本地链表 */
    }
    SUCCEED();
}

TEST_F(UbsocketObjPoolTest, ThreadCacheDtor_EmptyCache_ReturnsEarly)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    {
        ObjectThreadCache tc(pool.Get());
        /* 未分配即析构: FreeAllToGlobalCache 空链表早退 */
    }
    SUCCEED();
}

TEST_F(UbsocketObjPoolTest, Allocate_DrainAllBlocks_TriggersExpandFromOs)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    ObjectThreadCache tc(pool.Get());
    /* 耗尽第一个 super block 的全部 mini block, 同一调用点实例覆盖扩容路径 */
    for (uint32_t i = 0; i < TEST_MINI_BLOCKS_PER_SUPER; ++i) {
        ASSERT_NE(nullptr, TcAlloc(tc));
    }
    /* 空闲链表耗尽后从 OS 扩第二个 super block */
    void *ptr = TcAlloc(tc);
    EXPECT_NE(nullptr, ptr);
    TcFree(tc, ptr);
}

TEST_F(UbsocketObjPoolTest, ThreadCache_Rebind_ReleasesBlocksToOldPool)
{
    auto poolA = MakePool("ut_pool_a");
    auto poolB = MakePool("ut_pool_b");
    ASSERT_EQ(UBS_OK, InitPool(poolA));
    ASSERT_EQ(UBS_OK, InitPool(poolB));
    ObjectThreadCache tc(poolA.Get());
    void *ptr = TcAlloc(tc);
    ASSERT_NE(nullptr, ptr);
    TcFree(tc, ptr);
    /* rebind: 旧链表整体归还 poolA, 再挂到 poolB */
    CacheRebind(tc, poolB.Get());
    /* 重复 rebind 同一池: 早退 */
    CacheRebind(tc, poolB.Get());
    void *ptrB = TcAlloc(tc);
    EXPECT_NE(nullptr, ptrB);
    TcFree(tc, ptrB);
}

TEST_F(UbsocketObjPoolTest, ThreadCache_ConstructWithNullPool_IsNoop)
{
    ObjectThreadCache tc(nullptr);
    EXPECT_EQ(nullptr, TcAlloc(tc));
    TcFree(tc, nullptr);
}

/* ======================== BatchFree 入参校验 ======================== */

TEST_F(UbsocketObjPoolTest, BatchFree_NullHead_ReturnsError)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    EXPECT_EQ(UBS_ERROR, PoolBatchFree(pool, nullptr));
}

TEST_F(UbsocketObjPoolTest, BatchFree_NoNextN_ReturnsError)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    MemMiniBlock blk{};
    EXPECT_EQ(UBS_ERROR, PoolBatchFree(pool, &blk));
}

/* ======================== ToString ======================== */

TEST_F(UbsocketObjPoolTest, ToString_GlobalCache_ContainsPoolStats)
{
    auto pool = MakePool("ut_pool");
    ASSERT_EQ(UBS_OK, InitPool(pool));
    ObjectThreadCache tc(pool.Get());
    void *ptr = TcAlloc(tc);
    ASSERT_NE(nullptr, ptr);
    TcFree(tc, ptr);

    const std::string poolStr = PoolToString(pool);
    EXPECT_NE(std::string::npos, poolStr.find("fixed-size-memory-pool"));
    EXPECT_NE(std::string::npos, poolStr.find("ut_pool"));
    EXPECT_NE(std::string::npos, poolStr.find("superBlk0"));
    EXPECT_NE(std::string::npos, poolStr.find("min-blocks: ["));
    EXPECT_NE(std::string::npos, poolStr.find("0:0x"));
    /* 线程缓存侧格式: blk<idx>:<ptr> */
    EXPECT_NE(std::string::npos, TcToString(tc).find("blk"));
    TcFree(tc, nullptr);
}

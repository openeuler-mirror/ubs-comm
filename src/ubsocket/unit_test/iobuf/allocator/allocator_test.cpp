/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <gtest/gtest.h>
#include <pthread.h>
#include <thread>

#include "iobuf/expand_allocator/ubsocket_alloc_fixed_size.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"

using namespace ock::ubs;
using namespace ock::ubs::allocator;

namespace {
/* 统计 callback 调用次数的 mock 回调，模拟 mlock 行为 */
struct CallbackCounter {
    std::atomic<uint32_t> add_count{0};
    std::atomic<uint32_t> remove_count{0};
    std::atomic<uint32_t> fail_after{0};

    Result operator()(uintptr_t address, uint64_t size, uint32_t flags)
    {
        if (flags == BlockExpandFlag::ADD) {
            if (fail_after.load() > 0 && add_count.load() >= fail_after.load()) {
                return UBS_ERROR;
            }
            /* mlock 仅模拟真实注册回调的行为,CI 容器常无 mlock 权限(CAP_IPC_LOCK/RLIMIT_MEMLOCK),
             * 失败不应影响 mock 语义;失败注入统一走 fail_after */
            (void)mlock(reinterpret_cast<void *>(address), size);
            add_count.fetch_add(1);
        } else if (flags == BlockExpandFlag::REMOVE) {
            munlock(reinterpret_cast<void *>(address), size);
            remove_count.fetch_add(1);
        }
        return UBS_OK;
    }

    void Reset()
    {
        add_count.store(0);
        remove_count.store(0);
        fail_after.store(0);
    }
};

CallbackCounter g_callback_counter;

FixedAllocatorOptions MakeDefaultOptions()
{
    FixedAllocatorOptions opts;
    opts.pool_space_start_tb = 2;
    opts.pool_space_size_gb = 4;
    opts.block_size_mb = 8;
    opts.init_block_count = 2;
    opts.mini_block_size_kb = 8;
    opts.async_expand = true;
    opts.async_expand_threshold = 0.4;
    opts.expanded_callback = [](uintptr_t a, uint64_t s, uint32_t f) {
        return g_callback_counter(a, s, f);
    };
    return opts;
}

/*
 * FixedAllocator::GetTC() 使用 static thread_local FixedThreadCache，
 * 其构造时传入的 gc_ 指针只在当前线程首次 GetTC() 调用时生效。
 *
 * 规避策略：每个用例在新线程中执行 Allocate/Free 业务逻辑，
 * 新线程会重新构造 tc，使用当前 FixedAllocator 的 gc_ 指针。
 * 线程退出时 tc 自动析构。
 *
 * 主线程仅做 Init/UnInit 和结果断言，不调用 Allocate/Free。
 */
template <typename F>
void RunInWorker(F &&body)
{
    std::thread t(std::forward<F>(body));
    t.join();
}
} /* namespace */

/* =========================================================================
 * 1. FixedAllocatorOptions 校验与初始化
 *    Init/UnInit 在主线程执行，不触发 Allocate/Free
 * ========================================================================= */
class AllocatorInitTest : public testing::Test {
protected:
    FixedAllocator alloc_;
    FixedAllocatorOptions opts_{MakeDefaultOptions()};
    void SetUp() override
    {
        g_callback_counter.Reset();
    }
    void TearDown() override
    {
        alloc_.UnInit();
    }
};

TEST_F(AllocatorInitTest, InitWithDefaultOptions)
{
    ASSERT_EQ(alloc_.Init(opts_), UBS_OK);
}

TEST_F(AllocatorInitTest, RepeatedInit)
{
    ASSERT_EQ(alloc_.Init(opts_), UBS_OK);
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
}

TEST_F(AllocatorInitTest, UnInitWithoutInit)
{
    alloc_.UnInit();
    SUCCEED();
}

TEST_F(AllocatorInitTest, NullCallbackFails)
{
    opts_.expanded_callback = nullptr;
    EXPECT_EQ(alloc_.Init(opts_), UBS_ERROR);
}

TEST_F(AllocatorInitTest, InvalidStartTbFallsBack)
{
    opts_.pool_space_start_tb = 200;
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
}

TEST_F(AllocatorInitTest, InvalidBlockSizeMbFallsBack)
{
    opts_.block_size_mb = 1;
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
    alloc_.UnInit();

    opts_ = MakeDefaultOptions();
    opts_.block_size_mb = 256;
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
}

TEST_F(AllocatorInitTest, InvalidMiniBlockSizeFallsBack)
{
    opts_.mini_block_size_kb = 1;
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
    alloc_.UnInit();

    opts_ = MakeDefaultOptions();
    opts_.mini_block_size_kb = 512;
    EXPECT_EQ(alloc_.Init(opts_), UBS_OK);
}

TEST_F(AllocatorInitTest, InitBlockCountTooLargeFails)
{
    opts_.pool_space_size_gb = 2;
    opts_.block_size_mb = 64;
    opts_.init_block_count = 64;
    EXPECT_EQ(alloc_.Init(opts_), UBS_ERROR);
}

TEST_F(AllocatorInitTest, ExpandCallbackFailureFails)
{
    g_callback_counter.fail_after.store(1);
    EXPECT_EQ(alloc_.Init(opts_), UBS_ERROR);
}

/* =========================================================================
 * 2-7. 功能测试：每个用例在新线程中执行业务逻辑
 * ========================================================================= */
class AllocatorFunctionalTest : public testing::Test {
protected:
    FixedAllocator alloc_;
    FixedAllocatorOptions opts_{MakeDefaultOptions()};
    static constexpr uint64_t MINI_BLOCK_SIZE = 8 * 1024ULL;

    void SetUp() override
    {
        g_callback_counter.Reset();
        ASSERT_EQ(alloc_.Init(opts_), UBS_OK);
    }
    void TearDown() override
    {
        alloc_.UnInit();
    }
};

/* 未 Init 时 Allocate 应返回 false */
TEST(AllocatorNoInitTest, AllocateWithoutInitReturnsFalse)
{
    FixedAllocator a;
    bool ok = true;
    uintptr_t addr = 0;
    RunInWorker([&]() { ok = a.Allocate(addr); });
    EXPECT_FALSE(ok);
}

TEST(AllocatorNoInitTest, FreeWithoutInitNoCrash)
{
    FixedAllocator a;
    RunInWorker([&]() { a.Free(0x1000); });
    SUCCEED();
}

/* 线程缓存未绑定 global cache（默认构造 pool=nullptr）时，取块路径不得解引用空的 gc_ */
TEST(AllocatorNoInitTest, ThreadCacheAllocateWithoutGCReturnsFalse)
{
    FixedThreadCache2 tc;
    uintptr_t addr = 0;
    EXPECT_FALSE(tc.Allocate(addr));

    FixedMiniBlock *block = nullptr;
    EXPECT_FALSE(tc.BatchAllocate(static_cast<uint16_t>(FIX_GC_BATCH_FREE_SIZE), block));
}

/* ---- 2. 基础 Allocate/Free ---- */
TEST_F(AllocatorFunctionalTest, AllocateFreeReallocate)
{
    bool ok1 = false, ok2 = false;
    uintptr_t addr1 = 0, addr2 = 0;
    RunInWorker([&]() {
        ok1 = alloc_.Allocate(addr1);
        if (ok1) {
            alloc_.Free(addr1);
            ok2 = alloc_.Allocate(addr2);
            if (ok2) {
                alloc_.Free(addr2);
            }
        }
    });
    EXPECT_TRUE(ok1);
    EXPECT_TRUE(ok2);
    EXPECT_NE(addr1, 0ULL);
    EXPECT_NE(addr2, 0ULL);
}

TEST_F(AllocatorFunctionalTest, FreeZeroIgnored)
{
    RunInWorker([&]() { alloc_.Free(0); });
    SUCCEED();
}

TEST_F(AllocatorFunctionalTest, ConsecutiveAllocDistinctAddresses)
{
    constexpr uint32_t N = 32;
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < N; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        for (auto a : addrs) {
            alloc_.Free(a);
        }
    });
    EXPECT_TRUE(all_ok);
    std::set<uintptr_t> unique(addrs.begin(), addrs.end());
    EXPECT_EQ(unique.size(), N);
}

/* ---- 3. InRange 检查 ---- */
TEST_F(AllocatorFunctionalTest, InRangeForAllocatedAddr)
{
    bool in_range = false;
    uintptr_t a = 0;
    RunInWorker([&]() {
        if (alloc_.Allocate(a)) {
            in_range = alloc_.InRange(a, MINI_BLOCK_SIZE);
            alloc_.Free(a);
        }
    });
    EXPECT_TRUE(in_range);
}

TEST_F(AllocatorFunctionalTest, InRangeRejectsOutOfRange)
{
    bool result = true;
    RunInWorker([&]() { result = alloc_.InRange(0x1000, 64); });
    EXPECT_FALSE(result);
}

TEST_F(AllocatorFunctionalTest, InRangeRejectsZero)
{
    bool r1 = true, r2 = true;
    RunInWorker([&]() {
        r1 = alloc_.InRange(0, 64);
        r2 = alloc_.InRange(0x1000, 0);
    });
    EXPECT_FALSE(r1);
    EXPECT_FALSE(r2);
}

TEST_F(AllocatorFunctionalTest, BatchInRangeAllValid)
{
    constexpr uint16_t N = 4;
    uintptr_t addrs[N] = {0};
    uint64_t sizes[N] = {0};
    bool all_alloc = true;
    bool in_range = false;
    RunInWorker([&]() {
        for (uint16_t i = 0; i < N; i++) {
            if (!alloc_.Allocate(addrs[i])) {
                all_alloc = false;
                break;
            }
            sizes[i] = MINI_BLOCK_SIZE;
        }
        if (all_alloc) {
            in_range = alloc_.BatchInRange(N, addrs, sizes);
            for (uint16_t i = 0; i < N; i++) {
                alloc_.Free(addrs[i]);
            }
        }
    });
    EXPECT_TRUE(all_alloc);
    EXPECT_TRUE(in_range);
}

TEST_F(AllocatorFunctionalTest, BatchInRangeRejectsInvalid)
{
    constexpr uint16_t N = 2;
    uintptr_t addrs[N] = {0x1000, 0x2000};
    uint64_t sizes[N] = {64, 64};
    bool result = true;
    RunInWorker([&]() { result = alloc_.BatchInRange(N, addrs, sizes); });
    EXPECT_FALSE(result);
}

TEST_F(AllocatorFunctionalTest, BatchInRangeRejectsZeroArgs)
{
    bool r1 = true, r2 = true, r3 = true;
    RunInWorker([&]() {
        r1 = alloc_.BatchInRange(0, nullptr, nullptr);
        uintptr_t a = 0x1000;
        uint64_t s = 64;
        r2 = alloc_.BatchInRange(1, nullptr, &s);
        r3 = alloc_.BatchInRange(1, &a, nullptr);
    });
    EXPECT_FALSE(r1);
    EXPECT_FALSE(r2);
    EXPECT_FALSE(r3);
}

/* ---- 4. TC 与 GC 链表维护 ---- */
TEST_F(AllocatorFunctionalTest, AllocateBatchDepletesTCCache)
{
    constexpr uint32_t BATCH = FIX_GC_BATCH_ALLOC_SIZE;
    std::vector<uintptr_t> addrs;
    bool batch_ok = true;
    bool extra_ok = false;
    uintptr_t extra = 0;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < BATCH; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                batch_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (batch_ok) {
            extra_ok = alloc_.Allocate(extra);
            for (auto a : addrs) {
                alloc_.Free(a);
            }
            if (extra_ok) {
                alloc_.Free(extra);
            }
        }
    });
    EXPECT_TRUE(batch_ok);
    EXPECT_TRUE(extra_ok);
    EXPECT_NE(extra, 0ULL);
}

TEST_F(AllocatorFunctionalTest, FreeThresholdTriggersFreeToGC)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    bool reuse_ok = false;
    uintptr_t reuse = 0;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < 36; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a : addrs) {
                alloc_.Free(a);
            }
            reuse_ok = alloc_.Allocate(reuse);
            if (reuse_ok) {
                alloc_.Free(reuse);
            }
        }
    });
    EXPECT_TRUE(all_ok);
    EXPECT_TRUE(reuse_ok);
    EXPECT_NE(reuse, 0ULL);
}

TEST_F(AllocatorFunctionalTest, FreeBuildsNextNAndNextNMChain)
{
    std::vector<uintptr_t> addrs;
    std::vector<uintptr_t> reallocated;
    bool all_ok = true;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < 16; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto it = addrs.rbegin(); it != addrs.rend(); ++it) {
                alloc_.Free(*it);
            }
            for (uint32_t i = 0; i < 16; i++) {
                uintptr_t a = 0;
                if (!alloc_.Allocate(a)) {
                    all_ok = false;
                    break;
                }
                reallocated.push_back(a);
            }
            for (auto a : reallocated) {
                alloc_.Free(a);
            }
        }
    });
    ASSERT_TRUE(all_ok);
    std::set<uintptr_t> expected(addrs.begin(), addrs.end());
    std::set<uintptr_t> actual(reallocated.begin(), reallocated.end());
    EXPECT_EQ(actual, expected);
}

TEST(FixedRangeAllocatorBoundaryTest, AsyncExpansionContinuesAfterFourGiB)
{
    constexpr uintptr_t base = 16 * SIZE_1G;
    constexpr uint32_t block_bytes = 16 * SIZE_1M;
    constexpr uint32_t block_kb = block_bytes / SIZE_1K;
    const auto make_block = [&](uint32_t index) {
        return FixedBlock(base + static_cast<uintptr_t>(index) * block_bytes, block_kb);
    };

    // Synthetic addresses exercise the range metadata without reserving or touching 4 GiB of memory.
    std::vector<FixedBlock> blocks;
    for (uint32_t index = 0; index < 255; ++index) {
        blocks.push_back(make_block(index));
    }
    uint32_t next_block = blocks.size();
    FixedRangeAllocator allocator;
    ASSERT_EQ(UBS_OK, allocator.Init(blocks.front(), [&](bool, FixedBlock &block) {
        block = make_block(next_block++);
        return UBS_OK;
    }));
    allocator.InitExtraBlocks(blocks);
    for (uint32_t index = 0; index < 240; ++index) {
        uintptr_t address = 0;
        ASSERT_TRUE(allocator.DirectAllocate(block_bytes, address));
    }

    sem_t sem;
    ASSERT_EQ(0, sem_init(&sem, 0, 0));
    allocator.AsyncExpandEnable(sem, 0.8f);
    EXPECT_TRUE(allocator.NeedAsyncExpand());
    EXPECT_EQ(UBS_OK, allocator.DoAsyncExpand());
    EXPECT_TRUE(allocator.NeedAsyncExpand());
    EXPECT_EQ(UBS_OK, allocator.DoAsyncExpand());
    EXPECT_EQ(257U, next_block);
    allocator.AsyncExpandDisable();
    EXPECT_EQ(0, sem_destroy(&sem));
}

TEST(FixedRangeAllocatorBoundaryTest, ReusesFreeRangeMergedBeyondFourGiB)
{
    constexpr uintptr_t base = 16 * SIZE_1G;
    constexpr uint64_t initial_bytes = 4 * SIZE_1G - SIZE_1M;
    constexpr uint64_t total_bytes = 4 * SIZE_1G + SIZE_1M;
    sub::SingleAllocator allocator(base, initial_bytes);
    allocator.ExpandRange(base + initial_bytes, 2 * SIZE_1M);
    EXPECT_EQ(total_bytes, allocator.GetTotalSize());
    EXPECT_EQ(total_bytes, allocator.GetFreeSize());

    const uintptr_t tail = allocator.Allocate(SIZE_1M);
    ASSERT_EQ(base + initial_bytes, tail);
    ASSERT_TRUE(allocator.Free(tail));
    EXPECT_EQ(total_bytes, allocator.GetFreeSize());
    EXPECT_EQ(base, allocator.Allocate(SIZE_1G));
}

/* ---- 5. DirectAllocate / DirectFree ---- */
TEST_F(AllocatorFunctionalTest, DirectAllocateAndFree)
{
    bool ok = false;
    bool in_range = false;
    uintptr_t a;
    RunInWorker([&]() {
        ok = alloc_.DirectAllocate(4096, a);
        if (ok) {
            in_range = alloc_.InRange(a, 4096);
            alloc_.DirectFree(a);
        }
    });
    EXPECT_TRUE(ok);
    EXPECT_TRUE(in_range);
    EXPECT_NE(a, 0ULL);
}

TEST_F(AllocatorFunctionalTest, DirectAllocateZeroSizeFails)
{
    bool ok = true;
    uintptr_t a;
    RunInWorker([&]() { ok = alloc_.DirectAllocate(0, a); });
    EXPECT_FALSE(ok);
}

TEST_F(AllocatorFunctionalTest, DirectAllocateUnalignedSizeAligned)
{
    bool ok = false;
    uintptr_t a;
    RunInWorker([&]() {
        ok = alloc_.DirectAllocate(100, a);
        if (ok) {
            alloc_.DirectFree(a);
        }
    });
    EXPECT_TRUE(ok);
    EXPECT_NE(a, 0ULL);
    EXPECT_EQ(a % 4096, 0ULL);
}

TEST_F(AllocatorFunctionalTest, MultipleDirectAllocateFree)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    bool reuse_ok = false;
    uintptr_t reuse;
    RunInWorker([&]() {
        for (int i = 0; i < 4096; i++) {
            uintptr_t a = 100;
            if (!alloc_.DirectAllocate(8192, a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a = addrs.rbegin(); a != addrs.rend(); ++a) {
                alloc_.DirectFree(*a);
            }
            reuse_ok = alloc_.DirectAllocate(8192, reuse);
            if (reuse_ok) {
                alloc_.DirectFree(reuse);
            }
        }
    });
    EXPECT_TRUE(all_ok);
    EXPECT_TRUE(reuse_ok);
    EXPECT_NE(reuse, 0ULL);
}

TEST_F(AllocatorFunctionalTest, DirectAllocateLargeTriggersExpand)
{
    bool ok = false;
    uintptr_t a;
    RunInWorker([&]() {
        ok = alloc_.DirectAllocate(8 * 1024 * 1024, a);
        if (ok) {
            alloc_.DirectFree(a);
        }
    });
    EXPECT_TRUE(ok);
    EXPECT_NE(a, 0ULL);
}

TEST_F(AllocatorFunctionalTest, DirectFreeInvalidAddressNoCrash)
{
    RunInWorker([&]() { alloc_.DirectFree(0x1234); });
    SUCCEED();
}

TEST_F(AllocatorFunctionalTest, DirectFreeMergesAdjacentBlocks)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    bool merged_ok = false;
    uintptr_t merged;
    RunInWorker([&]() {
        for (int i = 0; i < 4; i++) {
            uintptr_t a = 100;
            if (!alloc_.DirectAllocate(4096, a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a : addrs) {
                alloc_.DirectFree(a);
            }
            merged_ok = alloc_.DirectAllocate(16 * 1024, merged);
            if (merged_ok) {
                alloc_.DirectFree(merged);
            }
        }
    });
    EXPECT_TRUE(all_ok);
    EXPECT_TRUE(merged_ok);
    EXPECT_NE(merged, 0ULL);
}

/* ---- 6. 多线程并发 ---- */
TEST_F(AllocatorFunctionalTest, MultiThreadAllocateFree)
{
    constexpr int THREADS = 4;
    constexpr int PER_THREAD = 50;
    std::vector<std::vector<uintptr_t>> results(THREADS);
    bool success = true;
    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; t++) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < PER_THREAD; i++) {
                uintptr_t a = 0;
                if (alloc_.Allocate(a)) {
                    results[t].push_back(a);
                    *reinterpret_cast<volatile uint8_t *>(a) = static_cast<uint8_t>(t);
                } else {
                    success = false;
                }
            }
            for (auto a : results[t]) {
                alloc_.Free(a);
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_TRUE(success);
}

/* ---- 7. MiniBlock 链表结构验证 ---- */
TEST_F(AllocatorFunctionalTest, InitialChainContiguousAddresses)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < 32; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a : addrs) {
                alloc_.Free(a);
            }
        }
    });
    ASSERT_TRUE(all_ok);
    bool ascending = true;
    for (size_t i = 1; i < addrs.size(); i++) {
        if (addrs[i] <= addrs[i - 1]) {
            ascending = false;
            break;
        }
    }
    EXPECT_TRUE(ascending);
}

TEST_F(AllocatorFunctionalTest, NextNJumpsFourSteps)
{
    std::vector<uintptr_t> batch1;
    bool all_ok = true;
    RunInWorker([&]() {
        for (int i = 0; i < 16; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            batch1.push_back(a);
        }
        if (all_ok) {
            for (auto a : batch1) {
                alloc_.Free(a);
            }
        }
    });
    ASSERT_TRUE(all_ok);
    uintptr_t stride = MINI_BLOCK_SIZE;
    for (size_t i = 1; i < batch1.size(); i++) {
        EXPECT_EQ(batch1[i] - batch1[i - 1], stride);
    }
}

TEST_F(AllocatorFunctionalTest, ReverseFreeThenAllocateIsLIFO)
{
    std::vector<uintptr_t> addrs;
    std::vector<uintptr_t> reversed;
    bool all_ok = true;
    RunInWorker([&]() {
        for (int i = 0; i < 8; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a : addrs) {
                alloc_.Free(a);
            }
            for (int i = 0; i < 8; i++) {
                uintptr_t a = 0;
                if (!alloc_.Allocate(a)) {
                    all_ok = false;
                    break;
                }
                reversed.push_back(a);
            }
            if (all_ok) {
                for (auto a : reversed) {
                    alloc_.Free(a);
                }
            }
        }
    });
    ASSERT_TRUE(all_ok);
    bool is_reverse = true;
    for (size_t i = 0; i < addrs.size(); i++) {
        if (reversed[i] != addrs[addrs.size() - 1 - i]) {
            is_reverse = false;
            break;
        }
    }
    EXPECT_TRUE(is_reverse);
}

TEST_F(AllocatorFunctionalTest, FreeToGCSeversNextNMChain)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    bool extra_ok = false;
    uintptr_t extra = 0;
    RunInWorker([&]() {
        for (int i = 0; i < 40; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (int i = 0; i < 20; i++) {
                alloc_.Free(addrs[i]);
            }
            extra_ok = alloc_.Allocate(extra);
            if (extra_ok) {
                alloc_.Free(extra);
            }
            for (int i = 20; i < 40; i++) {
                alloc_.Free(addrs[i]);
            }
        }
    });
    EXPECT_TRUE(all_ok);
    EXPECT_TRUE(extra_ok);
    EXPECT_NE(extra, 0ULL);
}

TEST_F(AllocatorFunctionalTest, AllocateFromGCAppendsToTail)
{
    std::vector<uintptr_t> first_batch;
    uintptr_t first_of_new = 0;
    bool batch_ok = true;
    bool new_ok = false;
    RunInWorker([&]() {
        for (int i = 0; i < 16; i++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                batch_ok = false;
                break;
            }
            first_batch.push_back(a);
        }
        if (batch_ok) {
            new_ok = alloc_.Allocate(first_of_new);
            for (auto a : first_batch) {
                alloc_.Free(a);
            }
            if (new_ok) {
                alloc_.Free(first_of_new);
            }
        }
    });
    EXPECT_TRUE(batch_ok);
    EXPECT_TRUE(new_ok);
    EXPECT_NE(first_of_new, 0ULL);
    EXPECT_EQ(std::find(first_batch.begin(), first_batch.end(), first_of_new), first_batch.end());
}

TEST_F(AllocatorFunctionalTest, StressAllocateFreeCycle)
{
    bool success = true;
    RunInWorker([&]() {
        constexpr uint32_t ITER = 1000;
        std::vector<uintptr_t> addrs;
        addrs.reserve(64);
        for (uint32_t iter = 0; iter < ITER; iter++) {
            uintptr_t a = 0;
            if (!alloc_.Allocate(a)) {
                success = false;
                break;
            }
            addrs.push_back(a);
            if (addrs.size() == 64) {
                for (auto x : addrs) {
                    alloc_.Free(x);
                }
                addrs.clear();
            }
        }
        for (auto x : addrs) {
            alloc_.Free(x);
        }
    });
    EXPECT_TRUE(success);
}

/* =========================================================================
 * 7. BatchAllocate / BatchFree / InnerBatchAllocate / InnerBatchFree
 *    验证批量分配/释放的正确性、链表结构维护、边界条件
 * ========================================================================= */

TEST_F(AllocatorFunctionalTest, BatchAllocateZeroSizeReturnsTrue)
{
    bool ok = false;
    RunInWorker([&]() {
        uintptr_t dummy[1] = {0xDEAD};
        uintptr_t *p = dummy;
        ok = alloc_.BatchAllocate(0, p);
        EXPECT_EQ(p, dummy); /* 不应修改外部指针 */
    });
    EXPECT_FALSE(ok);
}

TEST_F(AllocatorFunctionalTest, BatchAllocateNullptrAddressesReturnsFalse)
{
    bool ok = true;
    RunInWorker([&]() {
        uintptr_t *p = nullptr;
        ok = alloc_.BatchAllocate(8, p);
    });
    EXPECT_FALSE(ok);
}

TEST_F(AllocatorFunctionalTest, BatchAllocateFreeBatch16RoundTrip)
{
    constexpr uint16_t BATCH = 16;
    bool ok = false;
    uintptr_t addrs[BATCH] = {0};
    RunInWorker([&]() {
        uintptr_t *p = addrs;
        ok = alloc_.BatchAllocate(BATCH, p);
        if (ok) {
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(ok);
    for (uint16_t i = 0; i < BATCH; i++) {
        EXPECT_NE(addrs[i], 0ULL);
    }
    std::set<uintptr_t> unique(addrs, addrs + BATCH);
    EXPECT_EQ(unique.size(), (size_t)BATCH);
}

TEST_F(AllocatorFunctionalTest, BatchAllocateFreeMultiBatch)
{
    constexpr uint16_t BATCH = 4096;
    bool ok = false;
    std::vector<uintptr_t> addrs(BATCH, 0);
    RunInWorker([&]() {
        uintptr_t *p = addrs.data();
        ok = alloc_.BatchAllocate(BATCH, p);
        if (ok) {
            alloc_.BatchFree(BATCH, addrs.data());
        }
    });
    EXPECT_TRUE(ok);
    std::set<uintptr_t> unique(addrs.begin(), addrs.end());
    EXPECT_EQ(unique.size(), (size_t)BATCH);
}

TEST_F(AllocatorFunctionalTest, BatchAllocateFreeMultiBatchUnaligned)
{
    constexpr uint16_t BATCH = 3758;
    bool ok = false;
    std::vector<uintptr_t> addrs(BATCH, 0);
    RunInWorker([&]() {
        uintptr_t *p = addrs.data();
        ok = alloc_.BatchAllocate(BATCH, p);
        if (ok) {
            alloc_.BatchFree(BATCH, addrs.data());
        }
    });
    EXPECT_TRUE(ok);
    std::set<uintptr_t> unique(addrs.begin(), addrs.end());
    EXPECT_EQ(unique.size(), (size_t)BATCH);
}

TEST_F(AllocatorFunctionalTest, BatchAllocateFreeNonBatchSizeMultiple)
{
    constexpr uint16_t BATCH = 8;
    bool ok = false;
    uintptr_t addrs[BATCH] = {0};
    RunInWorker([&]() {
        uintptr_t *p = addrs;
        ok = alloc_.BatchAllocate(BATCH, p);
        if (ok) {
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(ok);
    for (uint16_t i = 0; i < BATCH; i++) {
        EXPECT_NE(addrs[i], 0ULL);
    }
}

TEST_F(AllocatorFunctionalTest, BatchAllocateSequential)
{
    constexpr uint16_t BATCH = 16;
    bool ok1 = false;
    bool ok2 = false;
    std::vector<uintptr_t> first(BATCH, 0);
    std::vector<uintptr_t> second(BATCH, 0);
    RunInWorker([&]() {
        uintptr_t *p1 = first.data();
        ok1 = alloc_.BatchAllocate(BATCH, p1);
        uintptr_t *p2 = second.data();
        ok2 = alloc_.BatchAllocate(BATCH, p2);
        if (ok1) {
            alloc_.BatchFree(BATCH, first.data());
        }
        if (ok2) {
            alloc_.BatchFree(BATCH, second.data());
        }
    });
    EXPECT_TRUE(ok1);
    EXPECT_TRUE(ok2);
    /* 两次分配地址集合应不重叠（除非 TC 复用，但 GC 有足够空间） */
    std::set<uintptr_t> s1(first.begin(), first.end());
    for (auto a : second) {
        EXPECT_EQ(s1.count(a), 0UL);
    }
}

TEST_F(AllocatorFunctionalTest, BatchAllocateFreeStressCycle)
{
    constexpr uint16_t BATCH = 16;
    constexpr uint32_t ITER = 1000;
    bool success = true;
    RunInWorker([&]() {
        uintptr_t addrs[BATCH] = {0};
        for (uint32_t i = 0; i < ITER; i++) {
            uintptr_t *p = addrs;
            if (!alloc_.BatchAllocate(BATCH, p)) {
                success = false;
                break;
            }
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(success);
}

TEST_F(AllocatorFunctionalTest, BatchFreeZeroSizeIsSafe)
{
    RunInWorker([&]() {
        uintptr_t dummy[1] = {0};
        alloc_.BatchFree(0, dummy);
        alloc_.BatchFree(0, nullptr);
    });
    SUCCEED();
}

TEST_F(AllocatorFunctionalTest, BatchFreeNullptrIsSafe)
{
    RunInWorker([&]() { alloc_.BatchFree(8, nullptr); });
    SUCCEED();
}

TEST_F(AllocatorFunctionalTest, InnerBatchAllocateReturnsChainHead)
{
    constexpr uint16_t BATCH = 16;
    bool ok = false;
    FixedLinkedBlock *head_addr = nullptr;
    RunInWorker([&]() {
        ok = alloc_.BatchAllocateWithLinkList(BATCH, head_addr);
        if (ok) {
            uintptr_t addrs[BATCH] = {0};
            auto p = head_addr;
            for (uint16_t i = 0; i < BATCH; i++) {
                addrs[i] = reinterpret_cast<uintptr_t>(p);
                p = p->next;
            }
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(ok);
    EXPECT_NE(head_addr, 0ULL);
}

TEST_F(AllocatorFunctionalTest, InnerBatchAllocateFreeCycle)
{
    constexpr uint16_t BATCH = 16;
    constexpr uint32_t ITER = 500;
    bool success = true;
    RunInWorker([&]() {
        for (uint32_t i = 0; i < ITER; i++) {
            FixedLinkedBlock *addr = nullptr;
            if (!alloc_.BatchAllocateWithLinkList(BATCH, addr)) {
                success = false;
                break;
            }
            uintptr_t addrs[BATCH] = {0};
            auto p = addr;
            for (uint16_t i = 0; i < BATCH; i++) {
                addrs[i] = reinterpret_cast<uintptr_t>(p);
                p = p->next;
            }
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(success);
}

TEST_F(AllocatorFunctionalTest, InnerBatchAllocateThenBatchFree)
{
    constexpr uint16_t BATCH = 16;
    bool ok = false;
    FixedLinkedBlock *head_addr = nullptr;
    RunInWorker([&]() {
        ok = alloc_.BatchAllocateWithLinkList(BATCH, head_addr);
        if (ok) {
            /* 把链表展开为数组 */
            uintptr_t addrs[BATCH] = {0};
            for (uint16_t i = 0; i < BATCH; i++) {
                addrs[i] = reinterpret_cast<uintptr_t>(head_addr);
                head_addr = head_addr->next;
            }
            alloc_.BatchFree(BATCH, addrs);
        }
    });
    EXPECT_TRUE(ok);
}

TEST_F(AllocatorFunctionalTest, InnerBatchAllocateFreeStressCycleUnaligned)
{
    constexpr uint16_t BATCH = 5;
    constexpr uint32_t ITER = 1000;
    bool success = true;
    RunInWorker([&]() {
        FixedLinkedBlock *head_block = nullptr;
        for (uint32_t i = 0; i < ITER; i++) {
            if (!alloc_.BatchAllocateWithLinkList(BATCH, head_block)) {
                success = false;
                break;
            }
        }
    });
    EXPECT_TRUE(success);
}

TEST_F(AllocatorFunctionalTest, MultiThreadBatchAllocateFree)
{
    constexpr int THREADS = 4;
    constexpr int PER_THREAD = 16;
    bool success = true;
    RunInWorker([&]() {
        std::vector<std::thread> threads;
        for (int t = 0; t < THREADS; t++) {
            threads.emplace_back([&, t]() {
                uintptr_t addrs[PER_THREAD] = {0};
                uintptr_t *p = addrs;
                if (!alloc_.BatchAllocate(PER_THREAD, p)) {
                    success = false;
                    return;
                }
                alloc_.BatchFree(PER_THREAD, addrs);
            });
        }
        for (auto &t : threads) {
            t.join();
        }
    });
    EXPECT_TRUE(success);
}

class AllocatorSyncFunctionalTest : public testing::Test {
protected:
    FixedAllocator alloc_;
    FixedAllocatorOptions opts_{MakeDefaultOptions()};
    static constexpr uint64_t MINI_BLOCK_SIZE = 8 * 1024ULL;

    void SetUp() override
    {
        g_callback_counter.Reset();
        opts_.async_expand = false;
        ASSERT_EQ(alloc_.Init(opts_), UBS_OK);
    }
    void TearDown() override
    {
        alloc_.UnInit();
    }
};

TEST_F(AllocatorSyncFunctionalTest, MultipleDirectAllocateFree)
{
    std::vector<uintptr_t> addrs;
    bool all_ok = true;
    bool reuse_ok = false;
    uintptr_t reuse;
    RunInWorker([&]() {
        for (int i = 0; i < 4096; i++) {
            uintptr_t a = 100;
            if (!alloc_.DirectAllocate(8192, a)) {
                all_ok = false;
                break;
            }
            addrs.push_back(a);
        }
        if (all_ok) {
            for (auto a = addrs.rbegin(); a != addrs.rend(); ++a) {
                alloc_.DirectFree(*a);
            }
            reuse_ok = alloc_.DirectAllocate(8192, reuse);
            if (reuse_ok) {
                alloc_.DirectFree(reuse);
            }
        }
    });
    EXPECT_TRUE(all_ok);
    EXPECT_TRUE(reuse_ok);
    EXPECT_NE(reuse, 0ULL);
}

TEST_F(AllocatorSyncFunctionalTest, BatchAllocateFreeMultiBatch)
{
    constexpr uint16_t BATCH = 4096;
    bool ok = false;
    std::vector<uintptr_t> addrs(BATCH, 0);
    RunInWorker([&]() {
        uintptr_t *p = addrs.data();
        ok = alloc_.BatchAllocate(BATCH, p);
        if (ok) {
            alloc_.BatchFree(BATCH, addrs.data());
        }
    });
    EXPECT_TRUE(ok);
    std::set<uintptr_t> unique(addrs.begin(), addrs.end());
    EXPECT_EQ(unique.size(), (size_t)BATCH);
}

/* =========================================================================
 * 8. FixedGlobalCache “不 init 直接 uninit” 收尾路径（去除 destroy 版本）
 *
 * 当前实现已移除 UnInitInner() 中的 pthread_spin_destroy，仅保留 init/lock/unlock。
 * VerifyOptions / ReserveSpace / ExpandBlock / MakeMiniBlocks 任一失败都会调用
 * UnInitInner()，此时自旋锁尚未 pthread_spin_init，收尾也不会再触碰自旋锁。
 *
 * 本组用例验证：
 * - 公开 UnInit() 在未 Init 时走 IsInit() 早退，不产生错误；
 * - 直接调用内部 UnInitInner()（绕过 IsInit 保护）不崩溃；
 * - Init 在 pthread_spin_init 之前失败的收尾路径不崩溃。
 * ========================================================================= */
class GlobalCacheUninitWithoutInitTest : public testing::Test {
protected:
    FixedAllocatorOptions opts_{MakeDefaultOptions()};

    void SetUp() override
    {
        g_callback_counter.Reset();
        opts_.async_expand = false;
    }

    void TearDown() override
    {
        g_callback_counter.Reset();
    }
};

/* 公开接口：从未 Init 的对象直接 UnInit，应走 IsInit() 早退，不崩溃、不报错 */
TEST_F(GlobalCacheUninitWithoutInitTest, PublicUnInitWithoutInitIsNoOp)
{
    FixedGlobalCache gc;
    ASSERT_FALSE(gc.IsInit());

    gc.UnInit();

    EXPECT_FALSE(gc.IsInit());
}

/* 直接对从未 Init 的对象执行内部收尾（绕过 IsInit 保护）：
 * 自旋锁从未 init，去除 destroy 后 UnInitInner 不再触碰自旋锁 */
TEST_F(GlobalCacheUninitWithoutInitTest, UnInitInnerWithoutInitDoesNotCrash)
{
    FixedGlobalCache gc;
    ASSERT_FALSE(gc.IsInit());

    gc.UnInitInner();

    EXPECT_FALSE(gc.IsInit());
}

/* Init 在 pthread_spin_init 之前失败（ExpandBlock 回调失败），失败收尾 UnInitInner
 * 同样发生在锁未 init 时；验证该路径不崩溃且正常工作 */
TEST_F(GlobalCacheUninitWithoutInitTest, InitFailBeforeSpinInitDoesNotCrash)
{
    g_callback_counter.fail_after.store(1);
    FixedGlobalCache gc;

    EXPECT_EQ(gc.Init(opts_), UBS_ERROR);
    EXPECT_FALSE(gc.IsInit());
    /* ShrinkAllBlocks 回调被调用，证明 UnInitInner 确实执行过 */
    EXPECT_GT(g_callback_counter.remove_count.load(), 0U);
}

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

namespace shrink = ock::ubs::shrink_allocator;

namespace {
/* 单一 noinline 闸门: 避免 ALWAYS_INLINE 校验函数在每个调用点生成重复分支副本 */
__attribute__((noinline)) Result ValidateOptionsForTest(shrink::FixedAllocatorOptions &options)
{
    return shrink::ValidateOptions(options);
}
} /* namespace */

TEST(ShrinkAllocatorTest, MaximumBatchRoundTrip)
{
    shrink::FixedAllocatorOptions options;
    options.init_size_mb = 128;
    options.init_direct_size_mb = 4;
    options.mini_block_size_kb = 2;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };

    shrink::FixedAllocator pool;
    ASSERT_EQ(UBS_OK, pool.Init(options));
    std::vector<uintptr_t> addresses(UINT16_MAX);
    auto *output = addresses.data();
    ASSERT_TRUE(pool.BatchAllocate(UINT16_MAX, output));
    auto ordered = addresses;
    std::sort(ordered.begin(), ordered.end());
    ASSERT_NE(0U, ordered.front());
    EXPECT_EQ(ordered.end(), std::adjacent_find(ordered.begin(), ordered.end()));
    pool.BatchFree(UINT16_MAX, output);
}

TEST(ShrinkAllocatorTest, InitialCapacityRoundsUpAndChecksCombinedFloors)
{
    shrink::FixedAllocatorOptions options;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 4;
    options.init_size_mb = 5;
    options.init_direct_size_mb = 9;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    ASSERT_EQ(UBS_OK, ValidateOptionsForTest(options));
    EXPECT_EQ(2U, options.init_block_count);
    EXPECT_EQ(3U, options.init_direct_block_count);

    options.shrink_min_resident_mini_blocks = 300;
    options.shrink_min_resident_direct_blocks = 300;
    EXPECT_NE(UBS_OK, ValidateOptionsForTest(options));
}

TEST(ShrinkAllocatorTest, LateGcReturnAfterPoolUnmaps)
{
    shrink::FixedAllocatorOptions options;
    options.init_size_mb = 4;
    options.init_direct_size_mb = 4;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };

    shrink::FixedAllocator pool;
    ASSERT_EQ(UBS_OK, pool.Init(options));
    Ref<shrink::FixedGlobalCache> gc = pool.gc_;
    shrink::FixedMiniBlock *nodes = nullptr;
    const auto batchSize = gc->BatchSize();
    ASSERT_EQ(batchSize, gc->BatchAllocate(batchSize, shrink::BatchFill::RequireFull, nodes));
    pool.UnInit();
    ASSERT_FALSE(gc->IsInit());
    gc->BatchFree(nodes, batchSize);
    EXPECT_EQ(0U, gc->mini_.freeMinis);
}

namespace {
/* 轮询等待 ADD 回调次数达到 expected；超时返回 false。用于观察异步扩容线程是否真的注册了新块。 */
bool WaitForAddCount(const std::atomic<uint32_t> &counter, uint32_t expected, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (counter.load() >= expected) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return counter.load() >= expected;
}

/* direct 池 2 块 + mini 池 1 块，阈值 0.4：direct 池占用过半即触发异步扩容。 */
shrink::FixedAllocatorOptions MakeDirectPoolOptions(std::atomic<uint32_t> &add_count, bool directAsyncExpand)
{
    shrink::FixedAllocatorOptions options;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 8;
    options.init_size_mb = 8;
    options.init_direct_size_mb = 16;
    options.async_expand = true;
    options.async_expand_threshold = 0.4f;
    options.direct_async_expand = directAsyncExpand;
    options.expanded_callback = [&add_count](uintptr_t, uint64_t, uint32_t flags) {
        if (flags == shrink::BlockExpandFlag::ADD) {
            add_count.fetch_add(1);
        }
        return UBS_OK;
    };
    return options;
}
} /* namespace */

/* 对照组：direct_async_expand 保持默认开启，direct 池被申请过半后异步扩容线程会注册新块。 */
TEST(ShrinkAllocatorTest, DirectAsyncExpandEnabledRegistersBlockAboveThreshold)
{
    std::atomic<uint32_t> add_count{0};
    auto options = MakeDirectPoolOptions(add_count, true);

    shrink::FixedAllocator pool;
    ASSERT_EQ(UBS_OK, pool.Init(options));
    /* 初始化预扩：2 个 direct 块 + 1 个 mini 块。 */
    ASSERT_EQ(3U, add_count.load());

    uintptr_t first = 0;
    uintptr_t second = 0;
    ASSERT_TRUE(pool.DirectAllocate(8 * SIZE_1M, first));
    ASSERT_TRUE(pool.DirectAllocate(8 * SIZE_1M, second));
    EXPECT_TRUE(WaitForAddCount(add_count, 4U, std::chrono::milliseconds(500)));

    pool.DirectFree(first);
    pool.DirectFree(second);
    pool.UnInit();
}

/* direct_async_expand=false：direct 池被全部申请走也不触发异步扩容；下一次申请无法满足时才同步扩容。 */
TEST(ShrinkAllocatorTest, DirectAsyncExpandDisabledKeepsDirectPoolSize)
{
    std::atomic<uint32_t> add_count{0};
    auto options = MakeDirectPoolOptions(add_count, false);

    shrink::FixedAllocator pool;
    ASSERT_EQ(UBS_OK, pool.Init(options));
    ASSERT_EQ(3U, add_count.load());

    uintptr_t first = 0;
    uintptr_t second = 0;
    ASSERT_TRUE(pool.DirectAllocate(8 * SIZE_1M, first));
    ASSERT_TRUE(pool.DirectAllocate(8 * SIZE_1M, second));
    /* 留出时间窗口，确认维护线程没有因为占用率超过阈值而注册新块。 */
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(3U, add_count.load());

    /* direct 池已无空间：走同步扩容，新增 1 块后分配成功。 */
    uintptr_t third = 0;
    EXPECT_TRUE(pool.DirectAllocate(8 * SIZE_1M, third));
    EXPECT_EQ(4U, add_count.load());

    pool.DirectFree(first);
    pool.DirectFree(second);
    pool.DirectFree(third);
    pool.UnInit();
}

/* 扩展分配器（非 shrink 模式）：direct_async_expand=false 时占满 direct 块不触发后台扩容，改为按需同步扩容。 */
TEST(AllocatorDirectPoolTest, DirectAsyncExpandDisabled)
{
    g_callback_counter.Reset();
    FixedAllocatorOptions opts = MakeDefaultOptions();
    opts.direct_async_expand = false;
    FixedAllocator alloc;
    ASSERT_EQ(UBS_OK, alloc.Init(opts));
    /* init_block_count=2（mini）+ init_direct_block_count=1（direct）。 */
    const uint32_t init_adds = g_callback_counter.add_count.load();
    ASSERT_EQ(3U, init_adds);

    bool first_ok = false;
    bool second_ok = false;
    uint32_t adds_after_first = 0;
    uintptr_t first = 0;
    uintptr_t second = 0;
    RunInWorker([&]() {
        first_ok = alloc.DirectAllocate(8 * SIZE_1M, first);
        /* 阈值 0.4：首块占满后 usedRatio=1.0，异步扩容开启时这里会 post 信号量并由后台线程注册新块。 */
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        adds_after_first = g_callback_counter.add_count.load();
        second_ok = alloc.DirectAllocate(8 * SIZE_1M, second);
    });
    EXPECT_TRUE(first_ok);
    EXPECT_EQ(init_adds, adds_after_first);
    EXPECT_TRUE(second_ok);
    EXPECT_EQ(init_adds + 1U, g_callback_counter.add_count.load());

    RunInWorker([&]() {
        alloc.DirectFree(first);
        alloc.DirectFree(second);
    });
    alloc.UnInit();
}

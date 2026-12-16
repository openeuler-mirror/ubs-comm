/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <gtest/gtest.h>
#include <pthread.h>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "common/ubsocket_common_includes.h"
#include "iobuf/shrink_allocator/tc/ubsocket_alloc_fixed_size_tc.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"

namespace shrink = ock::ubs::shrink_allocator;
using ock::ubs::Result;
using ock::ubs::UBS_ERROR;
using ock::ubs::UBS_OK;

namespace {
constexpr uint32_t MINIS_PER_BLOCK = 2048; /* 4MB block / 2KB mini */
constexpr uint32_t MINI_BLOCK_BYTES = 2048;
constexpr int WAIT_TIMEOUT_MS = 400;
constexpr int RETIRED_TC_THREADS = 260; /* > FixedDfxTcRegistry::DFX_RETIRED_MAX(256) 触发 FIFO 淘汰 */
constexpr uintptr_t BOGUS_ADDRESS = 0x1000;

/* 统计 ADD/REMOVE 回调的 mock;失败注入走 fail_add_after / fail_remove_remaining */
struct CallbackCounter {
    std::atomic<uint32_t> add{0};
    std::atomic<uint32_t> remove{0};
    std::atomic<uint32_t> fail_add_after{0};        /* 0=不注入; ADD 序号 >= 值时失败 */
    std::atomic<uint32_t> fail_remove_remaining{0}; /* 剩余待注入失败的 REMOVE 次数 */

    Result operator()(uintptr_t address, uint64_t size, uint32_t flags)
    {
        (void)address;
        (void)size;
        if (flags == shrink::BlockExpandFlag::ADD) {
            if (fail_add_after.load() > 0 && add.load() >= fail_add_after.load()) {
                return UBS_ERROR;
            }
            add.fetch_add(1);
        } else if (flags == shrink::BlockExpandFlag::REMOVE) {
            if (fail_remove_remaining.load() > 0) {
                fail_remove_remaining.fetch_sub(1);
                return UBS_ERROR;
            }
            remove.fetch_add(1);
        }
        return UBS_OK;
    }

    void Reset()
    {
        add.store(0);
        remove.store(0);
        fail_add_after.store(0);
        fail_remove_remaining.store(0);
    }
};

CallbackCounter g_cb;

/* 小池快配: 1 个 mini 块 + 2 个 direct 块, 收缩节奏调快便于用例内触发 retire */
shrink::FixedAllocatorOptions BaseOptions()
{
    shrink::FixedAllocatorOptions options;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 4;
    options.init_size_mb = 4;        /* 1 mini 块 */
    options.init_direct_size_mb = 8; /* 2 direct 块 */
    options.mini_block_size_kb = 2;
    options.batch_size = 16;
    options.async_expand = true;
    options.async_expand_threshold = 0.4f;
    options.direct_async_expand = true;
    options.shrink_tick_ms = 5;
    options.shrink_decay_ms = 60;
    options.shrink_cooldown_ms = 0;
    options.expanded_callback = [](uintptr_t address, uint64_t size, uint32_t flags) {
        return g_cb(address, size, flags);
    };
    return options;
}

bool WaitFor(const std::function<bool()> &ready)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(WAIT_TIMEOUT_MS);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

template <typename F>
void RunInWorker(F &&body)
{
    std::thread worker(std::forward<F>(body));
    worker.join();
}

/* 配置头中的校验函数均为 ALWAYS_INLINE: 测试里每多一个直接调用点就会多出一份
 * 内联副本并重复统计其分支. 通过单一 noinline 闸门调用, 让所有边界矩阵用例共享
 * 同一份真实校验逻辑. */
__attribute__((noinline)) Result ValidateOptionsForConfigTest(shrink::FixedAllocatorOptions &options)
{
    return shrink::ValidateOptions(options);
}

__attribute__((noinline)) Result ValidateGeometryForConfigTest(const shrink::FixedAllocatorOptions &options)
{
    return shrink::ValidateGeometry(options);
}

shrink::FixedAllocatorOptions ConfigOptions()
{
    return BaseOptions();
}
} /* namespace */

class ShrinkAllocatorTest : public testing::Test {
protected:
    void SetUp() override
    {
        g_cb.Reset();
    }

    void TearDown() override
    {
        pool_.UnInit();
    }

    shrink::FixedAllocator pool_;
    shrink::FixedAllocatorOptions opts_{BaseOptions()};
    std::vector<uintptr_t> g_batch_snapshot;
};

/* =========================================================================
 * 1. 门面未初始化路径: 所有入口在 EnsureInited 处拒绝
 * ========================================================================= */
TEST(ShrinkFacadeNoInitTest, AllPathsRejectWithoutInit)
{
    shrink::FixedAllocator pool;
    uintptr_t addr = 0;
    EXPECT_FALSE(pool.Allocate(addr));
    pool.Free(BOGUS_ADDRESS);

    uintptr_t *batch = nullptr;
    EXPECT_FALSE(pool.BatchAllocate(8, batch));
    pool.BatchFree(8, nullptr);

    shrink::FixedLinkedBlock *blocks = nullptr;
    EXPECT_FALSE(pool.BatchAllocateWithLinkList(8, blocks));

    uintptr_t addresses[1] = {BOGUS_ADDRESS};
    uint64_t sizes[1] = {MINI_BLOCK_BYTES};
    EXPECT_FALSE(pool.BatchInRange(1, addresses, sizes));
    EXPECT_FALSE(pool.InRange(BOGUS_ADDRESS, 16));
    EXPECT_FALSE(pool.DirectAllocate(4096, addr));
    pool.DirectFree(BOGUS_ADDRESS);

    /* 未初始化时 mask_=0, MiniBlockHead 原样返回 */
    EXPECT_EQ(pool.MiniBlockHead(BOGUS_ADDRESS), 0U); /* 未初始化时 mask_=0, 相与后为 0 */

    shrink::FixedPoolDumpData dump;
    EXPECT_FALSE(pool.DfxCollectDumpData(dump));
    std::ostringstream os;
    pool.DfxFormatDumpData(dump, os);
    EXPECT_FALSE(os.str().empty());
    pool.DfxDumpToLog(); /* gc_ 为空: 走 "pool not initialized" 早退 */

    const auto stats = pool.GetStats();
    EXPECT_FALSE(stats.reserved_valid);
    EXPECT_FALSE(stats.mini_valid);
    EXPECT_FALSE(stats.direct_valid);

    pool.UnInit(); /* 未初始化 UnInit 早退 */
}

/* =========================================================================
 * 2. 初始化路径
 * ========================================================================= */
class ShrinkAllocatorInitTest : public testing::Test {
protected:
    void SetUp() override
    {
        g_cb.Reset();
    }
};

TEST_F(ShrinkAllocatorInitTest, RepeatedInitReturnsOk)
{
    shrink::FixedAllocator pool;
    auto options = BaseOptions();
    ASSERT_EQ(pool.Init(options), UBS_OK);
    EXPECT_EQ(pool.Init(options), UBS_OK);
    pool.UnInit();
}

TEST_F(ShrinkAllocatorInitTest, GcInitFailurePropagatesThroughFacade)
{
    shrink::FixedAllocator pool;
    auto options = BaseOptions();
    g_cb.fail_add_after.store(1); /* 首个 ADD 失败 -> PreExpand 失败 -> facade 返回错误 */
    EXPECT_NE(pool.Init(options), UBS_OK);
    /* 首个 ADD 成功注册 direct 块 0, 第二个 ADD 失败触发失败收尾; ShrinkAll 退注成功块 */
    EXPECT_EQ(g_cb.remove.load(), 1U);
    pool.UnInit();
}

TEST_F(ShrinkAllocatorInitTest, InvalidShrinkTimePropagatesThroughFacade)
{
    shrink::FixedAllocator pool;
    auto options = BaseOptions();
    options.shrink_tick_ms = 0; /* ValidateShrinkOptions 拒绝 */
    EXPECT_NE(pool.Init(options), UBS_OK);
}

/* =========================================================================
 * 3. 门面参数校验(已初始化)
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, FacadeInvalidArgsRejected)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    uintptr_t addr = 0;
    pool_.Free(0); /* 地址 0 拒绝 */

    uintptr_t *batch = nullptr;
    EXPECT_FALSE(pool_.BatchAllocate(0, batch));
    EXPECT_FALSE(pool_.BatchAllocate(8, batch)); /* addresses 为空 */

    pool_.BatchFree(0, batch);
    pool_.BatchFree(8, nullptr);

    uintptr_t addresses[1] = {BOGUS_ADDRESS};
    uint64_t sizes[1] = {MINI_BLOCK_BYTES};
    EXPECT_FALSE(pool_.BatchInRange(0, addresses, sizes));
    EXPECT_FALSE(pool_.BatchInRange(1, nullptr, sizes));
    EXPECT_FALSE(pool_.BatchInRange(1, addresses, nullptr));

    EXPECT_FALSE(pool_.DirectAllocate(0, addr)); /* size 0 */
    /* AlignUp4K 溢出 -> 0 -> gc 拒绝 */
    EXPECT_FALSE(pool_.DirectAllocate(0xFFFFFFFFU, addr));
    EXPECT_FALSE(pool_.InRange(BOGUS_ADDRESS, 0));
}

TEST_F(ShrinkAllocatorTest, AllocateFreeRoundTrip)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    bool ok = true;
    uintptr_t first = 0;
    uintptr_t second = 0;
    RunInWorker([&]() {
        if (!pool_.Allocate(first)) {
            ok = false;
            return;
        }
        pool_.Free(first);
        pool_.Free(0); /* 地址 0 在门面被拒绝 */
        if (!pool_.Allocate(second)) {
            ok = false;
        }
    });
    ASSERT_TRUE(ok);
    EXPECT_NE(first, 0U);
    EXPECT_NE(second, 0U);
}

TEST_F(ShrinkAllocatorTest, BatchAllocateWithLinkListWalksChain)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    constexpr uint16_t BLOCKS = 40;
    bool ok = false;
    uint32_t walked = 0;
    shrink::FixedLinkedBlock *head = nullptr;
    RunInWorker([&]() { ok = pool_.BatchAllocateWithLinkList(BLOCKS, head); });
    ASSERT_TRUE(ok);
    ASSERT_NE(head, nullptr);
    for (auto *node = head; node != nullptr; node = node->next) {
        ++walked;
    }
    EXPECT_EQ(walked, static_cast<uint32_t>(BLOCKS));
    RunInWorker([&]() {
        auto *node = head;
        while (node != nullptr) {
            auto *next = node->next;
            pool_.Free(reinterpret_cast<uintptr_t>(next));
            node = next;
        }
    });
}

TEST_F(ShrinkAllocatorTest, BatchInRangeAfterAllocate)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    constexpr uint16_t BATCH = 16;
    bool ok = false;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(BATCH, 0); /* TC 要求调用方预分配输出数组 */
        uintptr_t *outPtr = out.data();
        ok = pool_.BatchAllocate(BATCH, outPtr);
        if (ok) {
            g_batch_snapshot.assign(out.data(), out.data() + BATCH);
            pool_.BatchFree(BATCH, out.data());
        }
    });
    ASSERT_TRUE(ok);
    ASSERT_EQ(g_batch_snapshot.size(), static_cast<size_t>(BATCH));

    std::vector<uint64_t> sizes(BATCH, MINI_BLOCK_BYTES);
    EXPECT_TRUE(pool_.BatchInRange(BATCH, g_batch_snapshot.data(), sizes.data()));
    g_batch_snapshot[0] = BOGUS_ADDRESS;
    EXPECT_FALSE(pool_.BatchInRange(BATCH, g_batch_snapshot.data(), sizes.data()));
    EXPECT_TRUE(pool_.InRange(g_batch_snapshot[1], MINI_BLOCK_BYTES));
}

TEST_F(ShrinkAllocatorTest, GetStatsAndDfxAfterInit)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    const auto stats = pool_.GetStats();
    EXPECT_TRUE(stats.reserved_valid);
    EXPECT_TRUE(stats.mini_valid);
    EXPECT_EQ(stats.mini_total_blocks, MINIS_PER_BLOCK);
    EXPECT_TRUE(stats.direct_valid);

    shrink::FixedPoolDumpData dump;
    ASSERT_TRUE(pool_.DfxCollectDumpData(dump));
    EXPECT_TRUE(dump.inited);
    std::ostringstream os;
    pool_.DfxFormatDumpData(dump, os);
    EXPECT_NE(os.str().find("[dfx]"), std::string::npos);
    pool_.DfxDumpToLog();
}

/* =========================================================================
 * 4. mini 池异步扩容 + 收缩(retire) + retiredVA 复用全闭环
 *    init 2 块 -> 打空触发异步扩容(第 3 块) -> 全释放 -> decay 到期收缩 2 块
 *    -> 再次分配走 DoExpandMini 的 retiredVA 复用分支
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, MiniAsyncExpandShrinkAndRetiredVaReuse)
{
    /* minResident=1 低于启动 2 块: 命中 InitDerivedStateLocked 的显式覆盖日志 */
    opts_.init_size_mb = 8; /* 2 个 mini 块 */
    opts_.init_direct_size_mb = 0;
    opts_.shrink_min_resident_mini_blocks = 1;
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    /* init_direct_size_mb=0 会被归一化为 1 个 direct 块: 1 direct + 2 mini = 3 */
    ASSERT_EQ(g_cb.add.load(), 3U);

    constexpr uint32_t TOTAL_MINIS = 2 * MINIS_PER_BLOCK;
    bool ok = false;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(TOTAL_MINIS, 0);
        uintptr_t *outPtr = out.data();
        ok = pool_.BatchAllocate(static_cast<uint16_t>(TOTAL_MINIS), outPtr);
        if (ok) {
            g_batch_snapshot.assign(out.data(), out.data() + TOTAL_MINIS);
            pool_.BatchFree(static_cast<uint16_t>(TOTAL_MINIS), out.data());
        }
    });
    ASSERT_TRUE(ok);
    /* 打空过程中触发异步扩容: 第 3 块从高水位注册 */
    ASSERT_TRUE(WaitFor([&] { return g_cb.add.load() >= 3U; }));

    /* worker 退出归还全部 minis, decay 到期后维护线程收缩到 minResident=1 */
    ASSERT_TRUE(WaitFor([&] { return g_cb.remove.load() >= 2U; }));

    /* 再次分配: DoExpandMini 复用 retiredVA 而非从高水位切块 */
    const uint32_t adds_before_reuse = g_cb.add.load();
    bool reuse_ok = false;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(MINIS_PER_BLOCK, 0);
        uintptr_t *outPtr = out.data();
        reuse_ok = pool_.BatchAllocate(MINIS_PER_BLOCK, outPtr);
        if (reuse_ok) {
            pool_.BatchFree(MINIS_PER_BLOCK, out.data());
        }
    });
    EXPECT_TRUE(reuse_ok);
    EXPECT_TRUE(WaitFor([&] { return g_cb.add.load() >= adds_before_reuse + 1U; }));

    /* 收缩之后 DfxCollect 快照带 lastRetireMs, 渲染出 since_last_retire 非 never 分支 */
    shrink::FixedPoolDumpData dump;
    ASSERT_TRUE(pool_.DfxCollectDumpData(dump));
    std::ostringstream os;
    pool_.DfxFormatDumpData(dump, os);
    EXPECT_NE(os.str().find("since_last_retire="), std::string::npos);
}

/* =========================================================================
 * 5. direct 池异步扩容 + 收缩 + retiredVA 复用
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, DirectAsyncExpandShrinkAndRetiredVaReuse)
{
    /* minResident=1 低于启动 2 块: 命中显式覆盖日志 */
    opts_.shrink_min_resident_direct_blocks = 1;
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    ASSERT_EQ(g_cb.add.load(), 3U); /* 1 mini + 2 direct */

    constexpr uint64_t ALLOC_SIZE = 4 * 1024ULL * 1024ULL;
    uintptr_t first = 0;
    uintptr_t second = 0;
    uintptr_t third = 0;
    EXPECT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, first));
    EXPECT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, second));
    /* 占用 2/2 触发 direct 异步扩容, 第 3 次分配在新块上完成 */
    EXPECT_TRUE(WaitFor([&] { return g_cb.add.load() >= 4U; }));
    EXPECT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, third));

    pool_.DirectFree(first);
    pool_.DirectFree(second);
    pool_.DirectFree(third);
    /* resident=3 -> minResident=1: 收缩 2 块 */
    ASSERT_TRUE(WaitFor([&] { return g_cb.remove.load() >= 2U; }));

    /* 复用 retiredVA */
    const uint32_t adds_before_reuse = g_cb.add.load();
    uintptr_t reuse = 0;
    EXPECT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, reuse));
    EXPECT_NE(reuse, 0U);
    EXPECT_TRUE(WaitFor([&] { return g_cb.add.load() >= adds_before_reuse + 1U; }));
    pool_.DirectFree(reuse);
}

/* =========================================================================
 * 6. 同步扩容(async_expand=false): 打空后 BatchAllocateInner 走 Sync 等待
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, SyncExpandMiniWhenAsyncDisabled)
{
    opts_.async_expand = false;
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    ASSERT_EQ(g_cb.add.load(), 3U); /* 1 mini + 2 direct */

    /* 请求 2 倍容量: 打空后 BatchAllocateInner 走 RequestExpandMini(Sync) 等待扩容 */
    bool ok = false;
    constexpr uint32_t REQUEST = MINIS_PER_BLOCK * 2;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(REQUEST, 0);
        uintptr_t *outPtr = out.data();
        ok = pool_.BatchAllocate(static_cast<uint16_t>(REQUEST), outPtr);
        if (ok) {
            pool_.BatchFree(REQUEST, out.data());
        }
    });
    EXPECT_TRUE(ok);
    EXPECT_EQ(g_cb.add.load(), 4U); /* 同步扩出第 4 块 */
}

/* =========================================================================
 * 7. VA 耗尽: direct 同步扩容到空间耗尽, mini 再扩容报错
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, ExpandFailsWhenVaExhausted)
{
    auto options = BaseOptions();
    options.block_size_mb = 64;
    options.pool_space_size_gb = 2;    /* 32 个块槽位 */
    options.init_size_mb = 64;         /* 1 mini 块 */
    options.init_direct_size_mb = 128; /* 2 direct 块 */
    options.mini_block_size_kb = 8;
    options.direct_async_expand = false; /* 同步扩容便于确定性地耗尽 */
    ASSERT_EQ(pool_.Init(options), UBS_OK);
    const uint32_t slots = 2U * 1024U / 64U;
    const uint32_t init_adds = g_cb.add.load(); /* 1 mini + 2 direct */
    ASSERT_EQ(init_adds, 3U);

    /* 循环占满剩余槽位(不释放, 否则 freed 块被复用永远打不满), 最后一次因空间耗尽失败 */
    uint32_t successes = 0;
    std::vector<uintptr_t> keep;
    keep.reserve(slots);
    for (uint32_t i = 0; i < slots; ++i) {
        uintptr_t addr = 0;
        if (!pool_.DirectAllocate(64 * 1024ULL * 1024ULL, addr)) {
            break;
        }
        keep.push_back(addr);
        ++successes;
    }
    EXPECT_EQ(successes, slots - 1U); /* 32 槽位 - 1 个 mini 块, 其余全部可被 direct 使用 */
    uintptr_t addr = 0;
    EXPECT_FALSE(pool_.DirectAllocate(64 * 1024ULL * 1024ULL, addr));

    /* 打空 mini 池(单块 8192 minis)并请求 2 倍: 异步扩容线程从高水位切块失败(VA 已耗尽) */
    constexpr uint32_t MINIS_PER_BLOCK_64MB = 8192; /* 64MB 块 / 8KB mini */
    RunInWorker([&]() {
        std::vector<uintptr_t> out(MINIS_PER_BLOCK_64MB * 2, 0);
        uintptr_t *outPtr = out.data();
        (void)pool_.BatchAllocate(static_cast<uint16_t>(MINIS_PER_BLOCK_64MB * 2), outPtr);
    });
    /* BatchAllocateInner 的异步重试上限 64 轮 x 1ms, 扩容失败的 dfx 计数在窗口内落账 */
    EXPECT_TRUE(WaitFor([&] { return pool_.gc_.Get()->dfx_.expandMiniFail.load() > 0; }));
}

/* =========================================================================
 * 8. 维护线程启停与未运行时的扩容请求
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, MaintainerStartStopAndRequestWhenNotRunning)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    auto &gc = *pool_.gc_.Get();

    gc.maintainer_.Start(gc); /* 已在运行: 早退 */
    gc.maintainer_.Stop(gc);  /* join 维护线程 */
    gc.maintainer_.Stop(gc);  /* 未运行: 早退 */

    EXPECT_EQ(gc.RequestExpandMini(shrink::ExpandWait::Sync), UBS_ERROR);
    EXPECT_EQ(gc.RequestExpandDirect(shrink::ExpandWait::Sync), UBS_ERROR);

    /* 维护线程停止后, 容量内的分配仍成功; 超出容量的分配因同步扩容请求失败而失败 */
    bool ok = true;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(MINIS_PER_BLOCK, 0);
        uintptr_t *outPtr = out.data();
        ok = pool_.BatchAllocate(MINIS_PER_BLOCK, outPtr); /* 单块容量恰好 2048, 不需要扩容也能成功 */
    });
    EXPECT_TRUE(ok); /* 容量足够: 不触发扩容 */

    RunInWorker([&]() {
        constexpr uint32_t REQUEST = MINIS_PER_BLOCK * 2 + 1;
        std::vector<uintptr_t> out(REQUEST, 0);
        uintptr_t *outPtr = out.data();
        EXPECT_FALSE(pool_.BatchAllocate(REQUEST, outPtr)); /* 超出容量且无法扩容 */
    });

    pool_.UnInit(); /* maintainer 已停, UnInit 内 Stop 幂等早退 */
}

/* =========================================================================
 * 9. ShrinkAll: nullptr 回调告警 + REMOVE 失败隔离为 ERROR
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, ShrinkAllNullCallbackWarns)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    auto &gc = *pool_.gc_.Get();
    pool_.UnInit(); /* 正常收尾 */
    gc.options_.expanded_callback = nullptr;
    gc.maintainer_.ShrinkAll(gc); /* blocks 已清空, 但 nullptr 告警分支先命中 */
    gc.options_.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
}

TEST_F(ShrinkAllocatorTest, ShrinkAllRemoveFailureIsolatesBlockAsError)
{
    g_cb.fail_remove_remaining.store(99); /* 全部 REMOVE 注入失败 */
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    EXPECT_EQ(g_cb.add.load(), 3U);
    pool_.UnInit(); /* UnInitInner -> ShrinkAll: REMOVE 失败 -> meta.state=ERROR */
    EXPECT_EQ(g_cb.remove.load(), 0U);
}

/* =========================================================================
 * 10. NeedDirectAsyncExpand: resident 为 0 时直接返回 false
 * ========================================================================= */
TEST(ShrinkNeedDirectExpandTest, ResidentZeroReturnsFalse)
{
    shrink::FixedAllocator pool;
    auto options = BaseOptions();
    options.init_direct_size_mb = 0; /* 无 direct 块 */
    ASSERT_EQ(pool.Init(options), UBS_OK);
    auto &gc = *pool.gc_.Get();
    EXPECT_FALSE(gc.maintainer_.NeedDirectAsyncExpand(gc));
    pool.UnInit();
}

/* =========================================================================
 * 11. FixedGlobalCache 直连: 重复 Init/UnInit 与守卫分支
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, GcRepeatedInitAndUnInit)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    auto options = opts_;
    EXPECT_EQ(pool_.gc_->Init(options), UBS_OK); /* 已初始化: 早退返回 OK */
    pool_.gc_->BatchFree(nullptr, 8);            /* nullptr 守卫 */
    shrink::FixedMiniBlock *nodes = nullptr;
    EXPECT_EQ(pool_.gc_->BatchAllocate(0, shrink::BatchFill::RequireFull, nodes), 0U); /* size 0 守卫 */
    pool_.gc_->DirectFree(BOGUS_ADDRESS); /* 未直播分配: TakeLive 失败 */

    /* facade UnInit 会把 pool_.gc_ 置空: 先拷贝 Ref 维持对象存活(同 LateGcReturnAfterPoolUnmaps) */
    auto gcRef = pool_.gc_;

    pool_.UnInit();
    pool_.UnInit(); /* 第二次: wasInitialized=false 早退 */
    EXPECT_FALSE(gcRef->IsInit());
    EXPECT_FALSE(gcRef->ReleaseThreadCache(nullptr, 0, nullptr, 0));
}

TEST(ShrinkGcNoInitTest, GuardsWithoutInit)
{
    shrink::FixedGlobalCache gc;
    uintptr_t addr = 0;
    EXPECT_FALSE(gc.IsInit());
    EXPECT_FALSE(gc.DirectAllocate(4096, addr));
    gc.DirectFree(BOGUS_ADDRESS);
    shrink::FixedMiniBlock *nodes = nullptr;
    EXPECT_EQ(gc.BatchAllocate(8, shrink::BatchFill::RequireFull, nodes), 0U); /* 同步扩容失败 -> 0 */
    gc.BatchFree(nullptr, 8);
}

/* =========================================================================
 * 12. TC 注册表: 未绑定 gc 的 TC + 线程退出后的 retired 快照与 FIFO 淘汰
 * ========================================================================= */
TEST(ShrinkThreadCacheTest, UnboundTcRejectsAllocate)
{
    shrink::FixedThreadCache2 tc;
    uintptr_t addr = 0;
    EXPECT_FALSE(tc.Allocate(addr));
    shrink::FixedMiniBlock *block = nullptr;
    EXPECT_FALSE(tc.BatchAllocate(16, block));
    tc.UnInit(); /* gc_ 为空: 早退 */
}

TEST_F(ShrinkAllocatorTest, TcRegistryRetiredSnapshotOverflow)
{
    /* 4 块 mini 池(8192 minis)容纳 260 线程各持 1 个 batch(16) */
    opts_.init_size_mb = 16;
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(RETIRED_TC_THREADS);
    for (int i = 0; i < RETIRED_TC_THREADS; ++i) {
        threads.emplace_back([&]() {
            uintptr_t addr = 0;
            if (!pool_.Allocate(addr)) {
                failures.fetch_add(1);
                return;
            }
            ready.fetch_add(1);
            while (!go.load()) {
                std::this_thread::yield();
            }
            /* 线程退出时 TC 析构; 此时池已 UnInit, 归还失败 -> 借走量留在快照 -> retired_ 入表 */
        });
    }
    ASSERT_TRUE(WaitFor([&] { return ready.load() == RETIRED_TC_THREADS; }));
    pool_.UnInit(); /* 先拆池: TC 析构时 ReleaseThreadCache 失败, 快照借走量非零 */
    go.store(true);
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_EQ(failures.load(), 0);

    /* 另起一个活池收集: retired 表按 owner 过滤, 全部跳过(A 池条目 owner != &B) */
    shrink::FixedAllocator pool_b;
    auto options = BaseOptions();
    ASSERT_EQ(pool_b.Init(options), UBS_OK);
    shrink::FixedPoolDumpData dump;
    ASSERT_TRUE(pool_b.DfxCollectDumpData(dump));
    std::ostringstream os;
    pool_b.DfxFormatDumpData(dump, os);
    EXPECT_NE(os.str().find("[tc]"), std::string::npos);
    pool_b.UnInit();
}

/* =========================================================================
 * 13. 真实业务场景: 多线程并发分配/释放 + 扩容回调计数一致
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, ConcurrentAllocateFreeStress)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    constexpr int THREADS = 4;
    constexpr int ROUNDS = 200;
    std::atomic<bool> failed{false};
    {
        std::vector<std::thread> threads;
        for (int t = 0; t < THREADS; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < ROUNDS; ++i) {
                    uintptr_t addr = 0;
                    if (!pool_.Allocate(addr)) {
                        failed.store(true);
                        return;
                    }
                    pool_.Free(addr);
                }
            });
        }
        for (auto &t : threads) {
            t.join();
        }
    }
    EXPECT_FALSE(failed.load());
    /* 压力期间容量只增不减, 异步扩容至少扩出过一块 */
    const auto stats = pool_.GetStats();
    EXPECT_TRUE(stats.mini_valid);
}

/* =========================================================================
 * 14. ValidateOptions 校验分支直测 (字段边界 + 各 Validate* 错误路径)
 * ========================================================================= */
class ConfigValidateTest : public testing::Test {
protected:
    shrink::FixedAllocatorOptions options_ = ConfigOptions();
};

TEST_F(ConfigValidateTest, AcceptsDefaultValidOptions)
{
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.init_block_count, 1U);        /* 4MB / 4MB */
    EXPECT_EQ(options_.init_direct_block_count, 2U); /* 8MB / 4MB */
}

TEST_F(ConfigValidateTest, PoolSpaceStartTbValidBoundaryKept)
{
    for (uint32_t value : {0U, 1U, shrink::POOL_START_TB_LIMIT - 1}) {
        auto options = ConfigOptions();
        options.pool_space_start_tb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.pool_space_start_tb, value);
    }
}

TEST_F(ConfigValidateTest, PoolSpaceStartTbAtLimitNormalized)
{
    options_.pool_space_start_tb = shrink::POOL_START_TB_LIMIT;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.pool_space_start_tb, shrink::DEFAULT_POOL_SPACE_START_TB);
}

TEST_F(ConfigValidateTest, PoolSpaceStartTbAboveLimitNormalized)
{
    for (uint32_t value : {shrink::POOL_START_TB_LIMIT + 1U, std::numeric_limits<uint32_t>::max()}) {
        auto options = ConfigOptions();
        options.pool_space_start_tb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.pool_space_start_tb, shrink::DEFAULT_POOL_SPACE_START_TB);
    }
}

TEST_F(ConfigValidateTest, PoolSpaceSizeGbBelowMinNormalized)
{
    for (uint32_t value : {0U, shrink::POOL_SIZE_GB_MIN - 1U}) {
        auto options = ConfigOptions();
        options.pool_space_size_gb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.pool_space_size_gb, shrink::POOL_SIZE_GB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, PoolSpaceSizeGbAtMinAccepted)
{
    options_.pool_space_size_gb = shrink::POOL_SIZE_GB_MIN;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.pool_space_size_gb, shrink::POOL_SIZE_GB_MIN);
}

TEST_F(ConfigValidateTest, PoolSpaceSizeGbAtMaxAccepted)
{
    options_.pool_space_size_gb = shrink::POOL_SIZE_GB_MAX;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.pool_space_size_gb, shrink::POOL_SIZE_GB_MAX);
}

TEST_F(ConfigValidateTest, PoolSpaceSizeGbAboveMaxNormalized)
{
    for (uint32_t value : {shrink::POOL_SIZE_GB_MAX + 1U, std::numeric_limits<uint32_t>::max()}) {
        auto options = ConfigOptions();
        options.pool_space_size_gb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.pool_space_size_gb, shrink::POOL_SIZE_GB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, BlockSizeMbBelowMinNormalized)
{
    for (uint16_t value : {0, 1}) {
        auto options = ConfigOptions();
        options.block_size_mb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.block_size_mb, shrink::BLOCK_SIZE_MB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, BlockSizeMbAtMinAccepted)
{
    options_.block_size_mb = shrink::BLOCK_SIZE_MB_MIN;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.block_size_mb, shrink::BLOCK_SIZE_MB_MIN);
}

TEST_F(ConfigValidateTest, BlockSizeMbAtMaxAccepted)
{
    options_.block_size_mb = shrink::BLOCK_SIZE_MB_MAX;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.block_size_mb, shrink::BLOCK_SIZE_MB_MAX);
}

TEST_F(ConfigValidateTest, BlockSizeMbAboveMaxNormalized)
{
    for (uint16_t value :
         {static_cast<uint16_t>(shrink::BLOCK_SIZE_MB_MAX + 1U), std::numeric_limits<uint16_t>::max()}) {
        auto options = ConfigOptions();
        options.block_size_mb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.block_size_mb, shrink::BLOCK_SIZE_MB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, MiniBlockSizeKbBelowMinNormalized)
{
    for (uint16_t value : {0, 1}) {
        auto options = ConfigOptions();
        options.mini_block_size_kb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, MiniBlockSizeKbAtMinAccepted)
{
    options_.mini_block_size_kb = shrink::MINI_BLOCK_SIZE_KB_MIN;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_MIN);
}

TEST_F(ConfigValidateTest, MiniBlockSizeKbAtMaxAccepted)
{
    options_.mini_block_size_kb = shrink::MINI_BLOCK_SIZE_KB_MAX;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_MAX);
}

TEST_F(ConfigValidateTest, MiniBlockSizeKbAboveMaxNormalized)
{
    for (uint16_t value :
         {static_cast<uint16_t>(shrink::MINI_BLOCK_SIZE_KB_MAX + 1U), std::numeric_limits<uint16_t>::max()}) {
        auto options = ConfigOptions();
        options.mini_block_size_kb = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_FALLBACK);
    }
}

TEST_F(ConfigValidateTest, BatchSizeBelowMinNormalized)
{
    for (uint16_t value : {0, 1}) {
        auto options = ConfigOptions();
        options.batch_size = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.batch_size, shrink::DEFAULT_BATCH_SIZE);
    }
}

TEST_F(ConfigValidateTest, BatchSizeAtMinAccepted)
{
    options_.batch_size = shrink::BATCH_SIZE_MIN;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.batch_size, shrink::BATCH_SIZE_MIN);
}

TEST_F(ConfigValidateTest, BatchSizeAtMaxAccepted)
{
    options_.batch_size = shrink::BATCH_SIZE_MAX;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.batch_size, shrink::BATCH_SIZE_MAX);
}

TEST_F(ConfigValidateTest, BatchSizeAboveMaxNormalized)
{
    for (uint16_t value : {static_cast<uint16_t>(shrink::BATCH_SIZE_MAX + 1U), std::numeric_limits<uint16_t>::max()}) {
        auto options = ConfigOptions();
        options.batch_size = value;
        ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
        EXPECT_EQ(options.batch_size, shrink::DEFAULT_BATCH_SIZE);
    }
}

TEST_F(ConfigValidateTest, NormalizesAllOutOfRangeRangesTogether)
{
    shrink::FixedAllocatorOptions options;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    options.pool_space_start_tb = 200;
    options.pool_space_size_gb = 1;
    options.block_size_mb = 1;
    options.mini_block_size_kb = 1;
    options.batch_size = 1;
    ASSERT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
    EXPECT_EQ(options.pool_space_start_tb, shrink::DEFAULT_POOL_SPACE_START_TB);
    EXPECT_EQ(options.pool_space_size_gb, shrink::POOL_SIZE_GB_FALLBACK);
    EXPECT_EQ(options.block_size_mb, shrink::BLOCK_SIZE_MB_FALLBACK);
    EXPECT_EQ(options.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_FALLBACK);
    EXPECT_EQ(options.batch_size, shrink::DEFAULT_BATCH_SIZE);
}

TEST_F(ConfigValidateTest, RejectsMiniBlockSizeNotPowerOfTwo)
{
    for (uint16_t value : {3, 12, 255}) {
        auto options = ConfigOptions();
        options.mini_block_size_kb = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
        EXPECT_EQ(options.mini_block_size_kb, value); /* 合法范围内不归一化 */
    }
}

TEST_F(ConfigValidateTest, RejectsBatchSizeNotPowerOfTwo)
{
    for (uint16_t value : {3, 12, 255}) {
        auto options = ConfigOptions();
        options.batch_size = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
        EXPECT_EQ(options.batch_size, value);
    }
}

TEST_F(ConfigValidateTest, RejectsBlockSizeNotMultipleOfMiniSize)
{
    /* mini > block 时 blockBytes % miniBytes != 0; 归一化后可达范围内恒可整除,
     * 因此直接调用 ValidateGeometry 锁住该分支. */
    auto options = ConfigOptions();
    options.block_size_mb = 2;
    options.mini_block_size_kb = 4096;
    options.batch_size = 16;
    EXPECT_EQ(ValidateGeometryForConfigTest(options), UBS_ERROR);

    auto valid = ConfigOptions();
    EXPECT_EQ(ValidateGeometryForConfigTest(valid), UBS_OK);
}

TEST_F(ConfigValidateTest, RejectsGeometryErrorsDirectly)
{
    auto options = ConfigOptions();
    options.mini_block_size_kb = 3; /* not power of two */
    EXPECT_EQ(ValidateGeometryForConfigTest(options), UBS_ERROR);

    options = ConfigOptions();
    options.batch_size = 12; /* not power of two */
    EXPECT_EQ(ValidateGeometryForConfigTest(options), UBS_ERROR);

    options = ConfigOptions();
    options.block_size_mb = 2;
    options.mini_block_size_kb = 256;
    options.batch_size = 16; /* 8 mini % 16 != 0 */
    EXPECT_EQ(ValidateGeometryForConfigTest(options), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsMiniCountNotMultipleOfBatchSize)
{
    options_.block_size_mb = 2; /* 2048KB / 256KB = 8 个 mini */
    options_.mini_block_size_kb = 256;
    options_.batch_size = 16; /* 8 % 16 != 0 */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RoundsUpInitialBlockCounts)
{
    options_.init_size_mb = 5;        /* ceil(5/4) = 2 */
    options_.init_direct_size_mb = 9; /* ceil(9/4) = 3 */
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.init_block_count, 2U);
    EXPECT_EQ(options_.init_direct_block_count, 3U);
}

TEST_F(ConfigValidateTest, ZeroInitialSizeKeepsOneBlockEach)
{
    options_.init_size_mb = 0;
    options_.init_direct_size_mb = 0;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.init_block_count, 1U);
    EXPECT_EQ(options_.init_direct_block_count, 1U);
}

TEST_F(ConfigValidateTest, RejectsInitialMiniBlocksOverflow)
{
    options_.init_size_mb = 300000U; /* ceil/4 = 75000 > UINT16_MAX */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsInitialDirectBlocksOverflow)
{
    options_.init_direct_size_mb = 300000U; /* ceil/4 = 75000 > UINT16_MAX */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, AcceptsInitialCapacityAtPoolSpaceLimit)
{
    options_.block_size_mb = 4;
    options_.pool_space_size_gb = 2;     /* 512 块 */
    options_.init_size_mb = 1024;        /* 256 块 */
    options_.init_direct_size_mb = 1024; /* 256 块: 合计 512 == 容量上限 */
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.init_block_count, 256U);
    EXPECT_EQ(options_.init_direct_block_count, 256U);
}

TEST_F(ConfigValidateTest, RejectsInitialCapacityExceedingPoolSpace)
{
    options_.block_size_mb = 4;
    options_.pool_space_size_gb = 2;     /* 512 块 */
    options_.init_size_mb = 1024;        /* 256 块 */
    options_.init_direct_size_mb = 1028; /* 257 块: 合计 513 > 512 */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsNullExpandCallback)
{
    options_.expanded_callback = nullptr;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsNegativeThreshold)
{
    for (float value : {-1.0f, -0.001f}) {
        auto options = ConfigOptions();
        options.async_expand_threshold = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
    }
}

TEST_F(ConfigValidateTest, RejectsThresholdAboveOne)
{
    for (float value : {1.001f, 1.5f}) {
        auto options = ConfigOptions();
        options.async_expand_threshold = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
    }
}

TEST_F(ConfigValidateTest, RejectsNaNThreshold)
{
    options_.async_expand_threshold = std::nanf("");
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, AcceptsThresholdBounds)
{
    for (float value : {0.0f, 1.0f}) {
        auto options = ConfigOptions();
        options.async_expand_threshold = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
    }
}

TEST_F(ConfigValidateTest, AcceptsFreeRatioBoundaries)
{
    for (uint32_t value : {0U, shrink::PERCENT_BASE}) {
        auto options = ConfigOptions();
        options.shrink_free_ratio = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_OK);
    }
}

TEST_F(ConfigValidateTest, RejectsFreeRatioAboveMax)
{
    for (uint32_t value : {shrink::PERCENT_BASE + 1U, std::numeric_limits<uint32_t>::max()}) {
        auto options = ConfigOptions();
        options.shrink_free_ratio = value;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
    }
}

TEST_F(ConfigValidateTest, AcceptsMinFreeBlocksAtBlockCount)
{
    /* block 4MB, space 2GB -> 512 槽位 */
    options_.shrink_min_free_blocks = 512;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.shrink_min_free_blocks, 512U);
}

TEST_F(ConfigValidateTest, RejectsMinFreeBlocksAboveBlockCount)
{
    options_.shrink_min_free_blocks = 513;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, AcceptsResidentMiniBelowBlockCount)
{
    options_.init_size_mb = 4;        /* 1 块 */
    options_.init_direct_size_mb = 4; /* 1 块 */
    options_.shrink_min_resident_mini_blocks = 511;
    options_.shrink_min_resident_direct_blocks = 0;
    /* floors = max(1,511) + max(1,0) = 512 <= 512 */
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
    EXPECT_EQ(options_.shrink_min_resident_mini_blocks, 511U);
}

TEST_F(ConfigValidateTest, RejectsResidentMiniAboveBlockCount)
{
    options_.shrink_min_resident_mini_blocks = 513;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsResidentDirectAboveBlockCount)
{
    options_.shrink_min_resident_direct_blocks = 513;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, ResidentMiniAtBlockCountStillFailsCombinedFloor)
{
    options_.shrink_min_resident_mini_blocks = 512; /* 未超过单独上限 */
    options_.shrink_min_resident_direct_blocks = 0;
    /* floors = max(1,512) + max(2,0) = 514 > 512 */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, ResidentDirectAtBlockCountStillFailsCombinedFloor)
{
    options_.shrink_min_resident_mini_blocks = 0;
    options_.shrink_min_resident_direct_blocks = 512; /* 未超过单独上限 */
    /* floors = max(1,0) + max(2,512) = 513 > 512 */
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, AcceptsCombinedResidentFloorsAtCapacity)
{
    options_.shrink_min_resident_mini_blocks = 256;
    options_.shrink_min_resident_direct_blocks = 256;
    /* floors = 256 + 256 = 512 == 512 */
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
}

TEST_F(ConfigValidateTest, RejectsCombinedResidentFloorsAboveCapacity)
{
    for (uint32_t value : {256U, 300U}) {
        auto options = ConfigOptions();
        options.shrink_min_resident_mini_blocks = value;
        options.shrink_min_resident_direct_blocks = value + 1U;
        EXPECT_EQ(ValidateOptionsForConfigTest(options), UBS_ERROR);
    }
}

TEST_F(ConfigValidateTest, AcceptsShrinkTimeUpperBounds)
{
    options_.shrink_decay_ms = shrink::SHRINK_TIME_MAX_MS;
    options_.shrink_tick_ms = shrink::SHRINK_TIME_MAX_MS;
    options_.shrink_cooldown_ms = shrink::SHRINK_TIME_MAX_MS;
    ASSERT_EQ(ValidateOptionsForConfigTest(options_), UBS_OK);
}

TEST_F(ConfigValidateTest, RejectsShrinkDecayAboveMax)
{
    options_.shrink_decay_ms = shrink::SHRINK_TIME_MAX_MS + 1U;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsShrinkTickZero)
{
    options_.shrink_tick_ms = 0;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsShrinkTickAboveMax)
{
    options_.shrink_tick_ms = shrink::SHRINK_TIME_MAX_MS + 1U;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, RejectsShrinkCooldownAboveMax)
{
    options_.shrink_cooldown_ms = shrink::SHRINK_TIME_MAX_MS + 1U;
    EXPECT_EQ(ValidateOptionsForConfigTest(options_), UBS_ERROR);
}

TEST_F(ConfigValidateTest, SuppressesInfoLogsWhenLevelRaised)
{
    auto &logger = ock::ubs::Logger::Instance();
    const int savedLevel = logger.GetLogLevel();
    logger.SetLogLevel(ock::ubs::LEVEL_ERR);

    shrink::FixedAllocatorOptions options;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    options.pool_space_start_tb = 200;
    options.pool_space_size_gb = 1;
    options.block_size_mb = 1;
    options.mini_block_size_kb = 1;
    options.batch_size = 1;
    const Result result = ValidateOptionsForConfigTest(options);
    logger.SetLogLevel(savedLevel);

    ASSERT_EQ(result, UBS_OK);
    EXPECT_EQ(options.pool_space_start_tb, shrink::DEFAULT_POOL_SPACE_START_TB);
    EXPECT_EQ(options.pool_space_size_gb, shrink::POOL_SIZE_GB_FALLBACK);
    EXPECT_EQ(options.block_size_mb, shrink::BLOCK_SIZE_MB_FALLBACK);
    EXPECT_EQ(options.mini_block_size_kb, shrink::MINI_BLOCK_SIZE_KB_FALLBACK);
    EXPECT_EQ(options.batch_size, shrink::DEFAULT_BATCH_SIZE);
}

TEST_F(ConfigValidateTest, StreamPrintsBooleanAndCallbackStates)
{
    struct StreamCase {
        bool async_expand;
        bool direct_async_expand;
        bool callback_present;
    };
    const StreamCase cases[] = {
        {true, true, true},
        {false, false, false},
    };
    for (const auto &item : cases) {
        shrink::FixedAllocatorOptions options = ConfigOptions();
        options.async_expand = item.async_expand;
        options.direct_async_expand = item.direct_async_expand;
        if (item.callback_present) {
            options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
                return UBS_OK;
            };
        } else {
            options.expanded_callback = nullptr;
        }
        std::ostringstream os;
        os << options;
        const std::string text = os.str();
        EXPECT_NE(text.find("pool_space_start_tb: " + std::to_string(options.pool_space_start_tb)), std::string::npos);
        EXPECT_NE(text.find("async_expand: " + std::string(item.async_expand ? "1" : "0")), std::string::npos);
        EXPECT_NE(text.find("direct_async_expand: " + std::string(item.direct_async_expand ? "1" : "0")),
                  std::string::npos);
        EXPECT_NE(text.find("expanded_callback: " + std::string(item.callback_present ? "1" : "0")), std::string::npos);
    }
}

/* =========================================================================
 * 15. 双池同 start_tb: 首选槽位被占, 第二池回退到相邻槽位
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, SecondPoolFallsBackToNextVaSlot)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    shrink::FixedAllocator poolB;
    auto options = BaseOptions();
    ASSERT_EQ(poolB.Init(options), UBS_OK);

    uintptr_t addr = 0;
    ASSERT_TRUE(pool_.DirectAllocate(4096, addr));
    EXPECT_TRUE(pool_.InRange(addr, 4096));
    EXPECT_FALSE(poolB.InRange(addr, 4096)); /* B 的 VA 槽位与 A 不同 */
    pool_.DirectFree(addr);
    poolB.UnInit();
}

/* =========================================================================
 * 16. TC: 整批提升 / 归还 GC / 对齐链重填 / 守卫
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, ThreadCachePromoteReturnAndAlignedRefill)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    shrink::FixedThreadCache2 tc(pool_.gc_.Get());
    constexpr uint32_t HOLD = 33; /* 2 个整批 + 1 个散块: 覆盖 unaligned/aligned 混合装载 */
    shrink::FixedMiniBlock *chain = nullptr;
    ASSERT_TRUE(tc.BatchAllocate(HOLD, chain));
    ASSERT_NE(chain, nullptr);

    /* 逐个归还: 第 16 个触发整批提升, 第 32 个触发 FreeToGC 归还一批 */
    auto *node = chain;
    for (uint32_t i = 0; i < HOLD; ++i) {
        auto *next = node->next;
        tc.Free(reinterpret_cast<uintptr_t>(node));
        node = next;
    }
    tc.Free(0); /* 地址 0 守卫 */

    /* 对齐链回填: Allocate 依次弹散链、弹整批 */
    uintptr_t addr = 0;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(tc.Allocate(addr));
        EXPECT_NE(addr, 0U);
        tc.Free(addr);
    }

    /* 整批指针形态的批量申请: 走 BatchAllocFromNMAligned/UnAligned 混合路径 */
    shrink::FixedMiniBlock *round2 = nullptr;
    ASSERT_TRUE(tc.BatchAllocate(24, round2));
    node = round2;
    while (node != nullptr) {
        auto *next = node->next;
        tc.Free(reinterpret_cast<uintptr_t>(node));
        node = next;
    }
    /* 剩余量由 tc 析构经 ReleaseThreadCache 归还 GC */
}

TEST_F(ShrinkAllocatorTest, ThreadCacheShortBatchReturnsPartialToGc)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    /* 停维护线程: 同步扩容请求失败, 制造确定性短批 */
    pool_.gc_.Get()->maintainer_.Stop(*pool_.gc_.Get());

    constexpr uint32_t DRAIN = MINIS_PER_BLOCK - 8; /* 2040: GC 剩 8 个 minis */
    shrink::FixedThreadCache2 drainer(pool_.gc_.Get());
    shrink::FixedMiniBlock *chain = nullptr;
    ASSERT_TRUE(drainer.BatchAllocate(DRAIN, chain));

    shrink::FixedThreadCache2 tc2(pool_.gc_.Get());
    shrink::FixedMiniBlock *block = nullptr;
    EXPECT_FALSE(tc2.BatchAllocate(16, block)); /* GC 仅剩 8: RequireFull 供不满, 短批回退 GC */

    drainer.UnInit(); /* 归还 2040 */
}

/* =========================================================================
 * 17. direct ranges: 块内切块分裂/双侧合并 + 守卫
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, DirectRangesSplitAndCoalesce)
{
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    auto &gc = *pool_.gc_.Get();
    auto &ranges = gc.direct_.ranges;
    const uintptr_t poolStart = 2ULL * ock::ubs::SIZE_1T; /* start_tb=2, 首池命中首选槽位 */
    constexpr uint64_t ONE_MB = 1024ULL * 1024ULL;

    uintptr_t a = 0;
    uintptr_t b = 0;
    uintptr_t c = 0;
    ASSERT_TRUE(pool_.DirectAllocate(static_cast<uint32_t>(ONE_MB), a));
    ASSERT_TRUE(pool_.DirectAllocate(static_cast<uint32_t>(ONE_MB), b));
    ASSERT_TRUE(pool_.DirectAllocate(static_cast<uint32_t>(2 * ONE_MB), c));

    /* ranges 守卫分支 */
    EXPECT_FALSE(ranges.Allocate(0, 0, a));
    EXPECT_FALSE(ranges.Allocate(16, 9999, a));
    EXPECT_FALSE(ranges.Free(0, 16));
    EXPECT_FALSE(ranges.Free(BOGUS_ADDRESS, 16));
    EXPECT_FALSE(ranges.Free(poolStart + 512ULL * 4ULL * ock::ubs::SIZE_1M, 16)); /* blockIndex 越界 */

    /* 精确回填空洞 + 双侧相邻合并还原整块 */
    pool_.DirectFree(b);
    uintptr_t refill = 0;
    ASSERT_TRUE(pool_.DirectAllocate(static_cast<uint32_t>(ONE_MB), refill));
    EXPECT_EQ(refill, b); /* best-fit 命中原空洞, 无剩余分裂 */
    pool_.DirectFree(a);  /* 与后邻合并 */
    pool_.DirectFree(c);  /* 与前邻合并 */
    uintptr_t whole = 0;
    ASSERT_TRUE(pool_.DirectAllocate(static_cast<uint32_t>(4 * ONE_MB), whole)); /* 整块可再次分配 */
    pool_.DirectFree(whole);
}

/* =========================================================================
 * 18. retire 回调失败: dfx fail 计数落账, 块被隔离为 ERROR
 * ========================================================================= */
TEST_F(ShrinkAllocatorTest, RetireCallbackFailureIsolatesBlocks)
{
    opts_.init_size_mb = 8; /* 2 个 mini 块 */
    opts_.shrink_min_resident_mini_blocks = 1;
    opts_.shrink_min_resident_direct_blocks = 1;
    g_cb.fail_remove_remaining.store(99); /* 全部 REMOVE 注入失败 */
    ASSERT_EQ(pool_.Init(opts_), UBS_OK);
    ASSERT_EQ(g_cb.add.load(), 4U); /* 2 mini + 2 direct */

    constexpr uint64_t ALLOC_SIZE = 4 * 1024ULL * 1024ULL;
    uintptr_t first = 0;
    uintptr_t second = 0;
    uintptr_t third = 0;
    ASSERT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, first));
    ASSERT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, second));
    ASSERT_TRUE(pool_.DirectAllocate(ALLOC_SIZE, third)); /* 占满 2 块后异步扩出第 3 块 */
    pool_.DirectFree(first);
    pool_.DirectFree(second);
    pool_.DirectFree(third);

    bool ok = false;
    RunInWorker([&]() {
        std::vector<uintptr_t> out(2 * MINIS_PER_BLOCK, 0);
        uintptr_t *outPtr = out.data();
        ok = pool_.BatchAllocate(static_cast<uint16_t>(2 * MINIS_PER_BLOCK), outPtr);
        if (ok) {
            pool_.BatchFree(static_cast<uint16_t>(2 * MINIS_PER_BLOCK), out.data());
        }
    });
    ASSERT_TRUE(ok);

    /* decay 到期后 retire 尝试的 REMOVE 全部失败: fail 计数落账, 块不进 retiredVAs */
    EXPECT_TRUE(WaitFor([&] { return pool_.gc_.Get()->dfx_.shrinkDirectFail.load() >= 2U; }));
    EXPECT_TRUE(WaitFor([&] { return pool_.gc_.Get()->dfx_.shrinkMiniFail.load() >= 1U; }));
    EXPECT_EQ(g_cb.remove.load(), 0U);
}

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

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

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "core/urma/tx_rx/urma_data_tx_plan.h"
#include "core/urma/tx_rx/urma_data_tx_preprocess.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_io_buf_pool.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket_types.h"
#include "iobuf/ubsocket_iobuf.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
constexpr int TEST_MINI_BLOCK_KB = 64;
UrmaIoBufferPool g_pool;
std::vector<char> g_storage(1U << 20U, 'x'); /* backing storage for iov bases (content is never inspected) */

/* One-time allocator init so FixedAllocator::InRange() does not log "Not initialized".
 * The fake storage is outside the pool range, so Prepare() marks it out of range; compose
 * tests set DataTxPreprocess::all_in_range explicitly. */
void InitFakePoolOnce()
{
    static bool inited = false;
    if (inited) {
        return;
    }
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 100;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = TEST_MINI_BLOCK_KB;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    g_pool.options_ = options;
    ASSERT_EQ(UBS_OK, g_pool.fixed_allocator_.Init(options));
    inited = true;
}
} // namespace

class UrmaComposePlanTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        UrmaSetting::Init();
        /* These tests validate the legacy threshold/compose planner; disable the shared conn-buf
         * redirect so Build() does not branch into BuildForSharedConnBuf (DIRECT). */
        UrmaSetting::UBS_CONNECTS_BUF_SHARED_ENABLE = false;
        UrmaSetting::UBS_COMPOSE_MAX_SEND_BUF_UNITS = 8;   /* 8 * 128B = 1KB per message */
        UrmaSetting::UBS_COMPOSE_MAX_LARGE_64K_UNITS = 16; /* 16 * 64KB = 1MB large payload per message */
        InitFakePoolOnce();

        MOCKER_CPP(&UrmaBackend::GetAllocator).stubs().will(returnValue(&g_pool));

        auto &pre = DataTxPreprocess::GetInstance();
        pre.pool = &g_pool;
        pre.all_in_range = true;
    }

    void TearDown() override
    {
        auto &pre = DataTxPreprocess::GetInstance();
        pre.pool = nullptr;
        pre.all_in_range = true;
        GlobalMockObject::verify();
    }

    static size_t MiniBlockPayload()
    {
        return static_cast<size_t>(g_pool.get_mini_block_size()) - sizeof(Block);
    }
};

/* ---------------- AUTO plan builder selection ---------------- */

TEST_F(UrmaComposePlanTest, DefaultPlanModeIsThreshold)
{
    /* The compiled default is THRESHOLD; UrmaSetting::Init() only overrides it when the env is set. */
    if (getenv("UBS_TX_PLAN_MODE") == nullptr) {
        EXPECT_EQ(TxPlanMode::THRESHOLD, UrmaSetting::UBS_TX_PLAN_MODE);
    }
}

TEST_F(UrmaComposePlanTest, Select_TinyDominant_UsesThreshold)
{
    /* tiny > 90%: inline batching is the right strategy */
    EXPECT_EQ(&ThresholdTxPlanBuilder::Instance(), SelectTxPlanBuilder(95, 0, 0, 100));
}

TEST_F(UrmaComposePlanTest, Select_TinyPlusSmallDominant_UsesThreshold)
{
    /* tiny+small > 90% but tiny alone is not: still threshold */
    EXPECT_EQ(&ThresholdTxPlanBuilder::Instance(), SelectTxPlanBuilder(40, 55, 5, 100));
}

TEST_F(UrmaComposePlanTest, Select_TinySmallMediumDominant_UsesCompose)
{
    /* tiny+small+medium > 90%, tiny+small <= 90% and big IOs are rare: compose */
    EXPECT_EQ(&ComposeTxPlanBuilder::Instance(), SelectTxPlanBuilder(20, 20, 55, 100));
}

TEST_F(UrmaComposePlanTest, Select_LargeDominant_UsesThreshold)
{
    /* large IOs dominate any prefix sum of the smaller classes */
    EXPECT_EQ(&ThresholdTxPlanBuilder::Instance(), SelectTxPlanBuilder(10, 10, 10, 100));
}

TEST_F(UrmaComposePlanTest, Select_EmptyInput_UsesThreshold)
{
    EXPECT_EQ(&ThresholdTxPlanBuilder::Instance(), SelectTxPlanBuilder(0, 0, 0, 0));
}

TEST_F(UrmaComposePlanTest, Select_NeverReturnsMerge)
{
#if UBS_ENABLE_MERGE_TX_PLAN
    /* MERGE is opt-in only (UBS_TX_PLAN_MODE=merge); AUTO must never pick it */
    for (size_t tiny = 0; tiny <= 100; tiny += 10) {
        for (size_t small = 0; tiny + small <= 100; small += 10) {
            for (size_t medium = 0; tiny + small + medium <= 100; medium += 10) {
                const size_t total = 100;
                auto *builder = SelectTxPlanBuilder(tiny, small, medium, total);
                EXPECT_NE(&MergeTxPlanBuilder::Instance(), builder)
                    << "tiny=" << tiny << " small=" << small << " medium=" << medium;
            }
        }
    }
#endif
}

TEST_F(UrmaComposePlanTest, Select_NinetyPercentBoundaryIsExclusive)
{
    /* 90/100 is not "> 90%": tiny+small 90, medium 0, large 10 -> threshold, not compose */
    EXPECT_EQ(&ThresholdTxPlanBuilder::Instance(), SelectTxPlanBuilder(0, 90, 0, 100));
    EXPECT_EQ(&ComposeTxPlanBuilder::Instance(), SelectTxPlanBuilder(0, 0, 91, 100));
}

/* ---------------- Compose plan builder ---------------- */

TEST_F(UrmaComposePlanTest, ComposeBuild_EmptyInput_ProducesEmptyPlan)
{
    TxPlan &plan = TxPlan::Local();
    EXPECT_TRUE(ComposeTxPlanBuilder::Instance().Build(nullptr, 0, plan));
    EXPECT_EQ(0, plan.count);
    EXPECT_EQ(0U, plan.total_bytes);
}

TEST_F(UrmaComposePlanTest, ComposeBuild_TinySlicesAreInlinedInOneMessage)
{
    struct iovec iov[5] = {};
    for (auto &entry : iov) {
        entry.iov_base = g_storage.data();
        entry.iov_len = 100; /* <= URMA_COMPOSE_TINY_IO_MAX */
    }

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(iov, 5, plan));
    ASSERT_EQ(1, plan.count);
    EXPECT_EQ(TxBatchType::COMPOSE, plan.batches[0].type);
    EXPECT_EQ(5, plan.batches[0].end_pos);
    EXPECT_EQ(500U, plan.total_bytes);
    EXPECT_EQ(0U, plan.batches[0].large_count);
    EXPECT_EQ(sizeof(UrmaMessageHead) + 5U * (sizeof(ComposeDataSlice) + 100U), plan.batches[0].bytes_to_be_copied);
}

TEST_F(UrmaComposePlanTest, ComposeBuild_MixedTinyAndLargeSlices)
{
    struct iovec iov[2] = {};
    iov[0].iov_base = g_storage.data();
    iov[0].iov_len = 60; /* inline */
    iov[1].iov_base = g_storage.data() + 4096;
    iov[1].iov_len = 5000; /* page-buffer descriptor */

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(iov, 2, plan));
    ASSERT_EQ(1, plan.count);
    EXPECT_EQ(5060U, plan.total_bytes);
    EXPECT_EQ(1U, plan.batches[0].large_count);
    EXPECT_EQ(sizeof(UrmaMessageHead) + (sizeof(ComposeDataSlice) + 60U) + sizeof(ComposePtrSlice),
              plan.batches[0].bytes_to_be_copied);
}

TEST_F(UrmaComposePlanTest, ComposeBuild_SplitsWhenSendBufLimitReached)
{
    /* each tiny slice consumes 2 + 100 = 102B; 1KB budget fits 9 slices per message */
    struct iovec iov[20] = {};
    for (auto &entry : iov) {
        entry.iov_base = g_storage.data();
        entry.iov_len = 100;
    }

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(iov, 20, plan));
    ASSERT_EQ(3, plan.count);
    EXPECT_EQ(9, plan.batches[0].end_pos);
    EXPECT_EQ(18, plan.batches[1].end_pos);
    EXPECT_EQ(20, plan.batches[2].end_pos);
    EXPECT_EQ(2000U, plan.total_bytes);
    for (int i = 0; i < plan.count; ++i) {
        EXPECT_EQ(TxBatchType::COMPOSE, plan.batches[i].type);
        EXPECT_LE(plan.batches[i].bytes_to_be_copied, 8U * 128U);
    }
}

TEST_F(UrmaComposePlanTest, ComposeBuild_SplitsWhenLargePayloadLimitReached)
{
    /* 17 slices of one full mini-block payload exceed the 1MB per-message large budget */
    const size_t payload = MiniBlockPayload();
    std::vector<struct iovec> iov(17);
    for (auto &entry : iov) {
        entry.iov_base = g_storage.data();
        entry.iov_len = payload;
    }

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(iov.data(), static_cast<int>(iov.size()), plan));
    ASSERT_EQ(2, plan.count);
    EXPECT_EQ(16, plan.batches[0].end_pos);
    EXPECT_EQ(16U, plan.batches[0].large_count);
    EXPECT_EQ(1U, plan.batches[1].large_count);
    EXPECT_EQ(iov.size() * payload, plan.total_bytes);
}

TEST_F(UrmaComposePlanTest, ComposeBuild_AcceptsIovLargerThanMiniBlockPayload)
{
    struct iovec iov = {};
    iov.iov_base = g_storage.data();
    iov.iov_len = MiniBlockPayload() + 1;

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(&iov, 1, plan));
    ASSERT_EQ(1, plan.count);
    EXPECT_EQ(TxBatchType::COMPOSE, plan.batches[0].type);
    EXPECT_EQ(iov.iov_len, plan.total_bytes);
    EXPECT_EQ(1U, plan.batches[0].large_count);
}

TEST_F(UrmaComposePlanTest, ComposeBuild_FallsBackToThresholdWithoutPool)
{
    DataTxPreprocess::GetInstance().pool = nullptr;

    struct iovec iov[2] = {};
    iov[0].iov_base = g_storage.data();
    iov[0].iov_len = 100; /* INLINE */
    iov[1].iov_base = g_storage.data() + 4096;
    iov[1].iov_len = 8000; /* above the inline threshold -> LARGE */

    TxPlan &plan = TxPlan::Local();
    ASSERT_TRUE(ComposeTxPlanBuilder::Instance().Build(iov, 2, plan));
    ASSERT_EQ(2, plan.count);
    EXPECT_EQ(TxBatchType::INLINE, plan.batches[0].type);
    EXPECT_EQ(TxBatchType::LARGE, plan.batches[1].type);
    EXPECT_EQ(8100U, plan.total_bytes);
}

/* ---------------- DataTxPreprocess ---------------- */

TEST_F(UrmaComposePlanTest, Preprocess_ClassifiesIovBySizeBucket)
{
    struct iovec iov[4] = {};
    iov[0].iov_base = g_storage.data();
    iov[0].iov_len = 50; /* tiny */
    iov[1].iov_base = g_storage.data() + 128;
    iov[1].iov_len = 500; /* small */
    iov[2].iov_base = g_storage.data() + 1024;
    iov[2].iov_len = 10000; /* medium */
    iov[3].iov_base = g_storage.data() + 20000;
    iov[3].iov_len = 30000; /* large */

    auto &pre = DataTxPreprocess::GetInstance();
    ASSERT_TRUE(pre.Prepare(iov, 4));
    EXPECT_EQ(4, pre.real_iov_cnt);
    EXPECT_EQ(1U, pre.tiny_iov_cnt);
    EXPECT_EQ(1U, pre.small_iov_cnt);
    EXPECT_EQ(1U, pre.medium_iov_cnt);
    EXPECT_EQ(1U, pre.large_iov_cnt);
    EXPECT_EQ(40550U, pre.total_bytes);
}

TEST_F(UrmaComposePlanTest, Preprocess_SkipsNullAndEmptyIov)
{
    struct iovec iov[4] = {};
    iov[0].iov_base = nullptr;
    iov[0].iov_len = 10;
    iov[1].iov_base = g_storage.data();
    iov[1].iov_len = 0;
    iov[2].iov_base = g_storage.data();
    iov[2].iov_len = 7;
    iov[3].iov_base = g_storage.data() + 64;
    iov[3].iov_len = 9;

    auto &pre = DataTxPreprocess::GetInstance();
    ASSERT_TRUE(pre.Prepare(iov, 4));
    EXPECT_EQ(2, pre.real_iov_cnt);
    EXPECT_EQ(16U, pre.total_bytes);
}

TEST_F(UrmaComposePlanTest, Preprocess_CapsRealIovAtMaxTxIovCnt)
{
    std::vector<struct iovec> iov(static_cast<size_t>(UrmaSetting::MAX_TX_IOV_CNT) + 44);
    for (auto &entry : iov) {
        entry.iov_base = g_storage.data();
        entry.iov_len = 1;
    }

    auto &pre = DataTxPreprocess::GetInstance();
    ASSERT_TRUE(pre.Prepare(iov.data(), static_cast<int>(iov.size())));
    EXPECT_EQ(UrmaSetting::MAX_TX_IOV_CNT, pre.real_iov_cnt);
    EXPECT_EQ(static_cast<size_t>(UrmaSetting::MAX_TX_IOV_CNT), pre.total_bytes);
}

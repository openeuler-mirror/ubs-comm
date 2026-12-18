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

#include "urma_context_pool.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
urma_status_t MockDeleteContext(urma_context_t *)
{
    return URMA_SUCCESS;
}
} // namespace

class UrmaContextPoolTest : public testing::Test {
protected:
    void SetUp() override
    {
        savedDevName_ = UrmaSetting::UBS_DEV_NAME;
        UrmaSetting::UBS_DEV_NAME = "configured";
        UrmaDevice::ALL_DEVICES.clear();
        UrmaDevice::LOADED = true;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;

        device_ = MakeRef<UrmaDevice>("udmac0", "", urma_device_attr_t{});
        urma_eid_info_t eid1{};
        eid1.eid_index = 1;
        urma_eid_info_t eid2{};
        eid2.eid_index = 2;
        device_->eid_list_ = {eid1, eid2};
        context1_ = MakeRef<UrmaContext>(&raw_contexts_[0], device_, eid1);
        context2_ = MakeRef<UrmaContext>(&raw_contexts_[1], device_, eid2);
        context1_->context_id_ = 1;
        context2_->context_id_ = 2;

        /* 第二个 device 提供异 chip 的两个口，用于 4 位置场景。 */
        device2_ = MakeRef<UrmaDevice>("udmac1", "", urma_device_attr_t{});
        device2_->eid_list_ = {eid1, eid2};
        context3_ = MakeRef<UrmaContext>(&raw_contexts_[2], device2_, eid1);
        context4_ = MakeRef<UrmaContext>(&raw_contexts_[3], device2_, eid2);
        context3_->context_id_ = 3;
        context4_->context_id_ = 4;
    }

    void TearDown() override
    {
        UrmaDevice::ALL_DEVICES.clear();
        context4_ = nullptr;
        context3_ = nullptr;
        context2_ = nullptr;
        context1_ = nullptr;
        device2_ = nullptr;
        device_ = nullptr;
        UrmaSetting::UBS_DEV_NAME = savedDevName_;
    }

    urma_context_t raw_contexts_[4]{};
    UrmaDevicePtr device_{nullptr};
    UrmaDevicePtr device2_{nullptr};
    UrmaContextPtr context1_{nullptr};
    UrmaContextPtr context2_{nullptr};
    UrmaContextPtr context3_{nullptr};
    UrmaContextPtr context4_{nullptr};
    std::string savedDevName_;
};

TEST_F(UrmaContextPoolTest, AddGetClearAndLifecycle)
{
    UrmaContextPool pool;
    EXPECT_EQ(UBS_OK, pool.AddEidIndex("dev", 1));
    EXPECT_EQ(UBS_ERROR, pool.AddEidIndex("dev", 1));
    EXPECT_EQ(1u, pool.Contexts().size());
    pool.ClearEidIndex();
    EXPECT_TRUE(pool.Contexts().empty());

    pool.contexts_[{"dev", 1}] = context1_;
    EXPECT_EQ(UBS_OK, pool.Init());
    EXPECT_EQ(UBS_OK, pool.Init());
    EXPECT_EQ(UBS_ERROR, pool.AddEidIndex("dev", 2));
    UrmaContextPtr found;
    EXPECT_EQ(UBS_OK, pool.GetContext("dev", 1, found));
    EXPECT_EQ(context1_.Get(), found.Get());
    EXPECT_EQ(UBS_ERROR, pool.GetContext("missing", 1, found));
    pool.UnInit();
    pool.UnInit();
    EXPECT_EQ(UBS_ERROR, pool.GetContext("dev", 1, found));
}

TEST_F(UrmaContextPoolTest, AutoAddEidIndexFiltersDeviceKinds)
{
    UrmaContextPool pool;
    UrmaDevice::ALL_DEVICES.clear();
    EXPECT_EQ(UBS_ERROR, pool.AutoAddEidIndex());

    UrmaDevice::ALL_DEVICES["udmac0"] = device_;
    auto bonding = MakeRef<UrmaDevice>("bonding0", "", urma_device_attr_t{});
    bonding->eid_list_ = device_->eid_list_;
    UrmaDevice::ALL_DEVICES["bonding0"] = bonding;
    EXPECT_EQ(UBS_OK, pool.AutoAddEidIndex(true));
    EXPECT_EQ(2u, pool.Contexts().size());
    pool.ClearEidIndex();
    EXPECT_EQ(UBS_OK, pool.AutoAddEidIndex(false));
    EXPECT_EQ(2u, pool.Contexts().size());
    EXPECT_EQ(UBS_ERROR, pool.AutoAddEidIndex(false));
}

TEST_F(UrmaContextPoolTest, InitSortedContextsPrioritizesAffinityAndKeepsBadPorts)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;
    pool.contexts_[{"other0", 1}] = context2_;
    pool.contexts_[{"udmac0", 2}] = context1_;
    pool.InitSortedContexts();
    ASSERT_EQ(2u, pool.SortedContexts().size());
    EXPECT_EQ(context1_.Get(), pool.SortedContexts()[0].Get());
    EXPECT_TRUE(context1_->IsAffinity());
    EXPECT_FALSE(context2_->IsAffinity());

    context1_->RecordPortError(1);
    pool.InitSortedContexts();
    /* 坏口保留：列表下标是与对端共享的配对键，删掉会整体前移。 */
    ASSERT_EQ(2u, pool.SortedContexts().size());
    EXPECT_EQ(context1_.Get(), pool.SortedContexts()[0].Get());
    EXPECT_EQ(context2_.Get(), pool.SortedContexts()[1].Get());
}

TEST_F(UrmaContextPoolTest, SelectPathRoundRobinWithinFirstUsableTier)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;

    pool.contexts_by_index_[6] = context1_;
    pool.contexts_by_index_[7] = context2_;

    int32_t path_id = 0;
    int32_t active_index = -1;
    EXPECT_EQ(context1_.Get(), pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(1, path_id);
    EXPECT_EQ(6, active_index);
    EXPECT_EQ(context2_.Get(), pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(2, path_id);
    EXPECT_EQ(7, active_index);
}

TEST_F(UrmaContextPoolTest, SelectPathRoundRobinIsIndependentPerPlane)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;
    pool.contexts_by_index_[6] = context1_; /* same path 1 and cross path 7 */
    pool.contexts_by_index_[7] = context2_; /* same path 2 and cross path 8 */

    int32_t path_id = 0;
    int32_t active_index = -1;
    pool.SelectPath(0, 0, &path_id, &active_index);
    EXPECT_EQ(1, path_id);
    pool.SelectPath(0, 1, &path_id, &active_index);
    EXPECT_EQ(7, path_id);
    pool.SelectPath(0, 0, &path_id, &active_index);
    EXPECT_EQ(2, path_id);
    pool.SelectPath(0, 1, &path_id, &active_index);
    EXPECT_EQ(8, path_id);
}

TEST_F(UrmaContextPoolTest, SelectPathSkipsPeerMaskAndReportsStats)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;

    pool.contexts_by_index_[6] = context1_;
    pool.contexts_by_index_[7] = context2_;

    int32_t path_id = 0;
    int32_t active_index = -1;
    PathSelectStats stats;
    EXPECT_EQ(context2_.Get(), pool.SelectPath(0x01, 0, &path_id, &active_index, &stats).Get());
    EXPECT_EQ(2, path_id);
    EXPECT_EQ(7, active_index);
    EXPECT_EQ(1U, stats.skipped_by_mask);

    EXPECT_EQ(nullptr, pool.SelectPath(0xff, 0, &path_id, &active_index, &stats).Get());
    EXPECT_EQ(0, path_id);
    EXPECT_EQ(-1, active_index);
    EXPECT_EQ(4U, stats.skipped_by_mask);
}

TEST_F(UrmaContextPoolTest, SelectPathSkipsMissingContexts)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;

    pool.contexts_by_index_[7] = context2_; /* path 1 has no context, path 2 is usable */

    int32_t path_id = 0;
    int32_t active_index = -1;
    EXPECT_EQ(context2_.Get(), pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(2, path_id);
    EXPECT_EQ(7, active_index);

    pool.contexts_by_index_[7] = nullptr;
    EXPECT_EQ(nullptr, pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(0, path_id);
    EXPECT_EQ(-1, active_index);
}

TEST_F(UrmaContextPoolTest, SelectPathHardFiltersOtherPlane)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;
    pool.contexts_by_index_[6] = context1_; /* same-plane path 1 */

    int32_t path_id = 0;
    int32_t active_index = -1;
    EXPECT_EQ(context1_.Get(), pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(1, path_id);

    pool.contexts_by_index_[6] = nullptr;
    EXPECT_EQ(nullptr, pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(0, path_id);
    EXPECT_EQ(-1, active_index);

    pool.contexts_by_index_[15] = context3_; /* cross-plane path 5 */
    pool.physical_cpu_id_ = 1;
    EXPECT_EQ(context3_.Get(), pool.SelectPath(0, 0, &path_id, &active_index).Get());
    EXPECT_EQ(5, path_id);
    EXPECT_EQ(15, active_index);
}

TEST_F(UrmaContextPoolTest, SelectPathRejectsUnknownClientCpu)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;

    pool.contexts_by_index_[6] = context1_;

    int32_t path_id = 0;
    int32_t active_index = -1;
    EXPECT_EQ(nullptr, pool.SelectPath(0, -1, &path_id, &active_index).Get());
    EXPECT_EQ(0, path_id);
    EXPECT_EQ(-1, active_index);
}

TEST_F(UrmaContextPoolTest, PathIndicesUsesClientFrame)
{
    UrmaContextPool pool;

    int32_t local_index = -1;
    int32_t target_index = -1;
    EXPECT_TRUE(pool.PathIndices(5, &local_index, &target_index));
    EXPECT_EQ(6, local_index);
    EXPECT_EQ(15, target_index);
    EXPECT_TRUE(pool.PathIndices(8, &local_index, &target_index));
    EXPECT_EQ(16, local_index);
    EXPECT_EQ(7, target_index);
    EXPECT_FALSE(pool.PathIndices(0, &local_index, &target_index));
    EXPECT_FALSE(pool.PathIndices(9, &local_index, &target_index));
}

/* 亲和分组跨 device 生效(字典序靠后的同 chip device 提到最前);
 * 全为异 chip 时游标初始化不能对空候选取模。 */
TEST_F(UrmaContextPoolTest, InitSortedContextsGroupsAffinityWithoutEmptyModulo)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 1; /* map 里 udmac0 在前, 但 udmac1 才是本 chip */
    pool.contexts_[{"udmac0", 1}] = context1_;
    pool.contexts_[{"udmac1", 2}] = context3_;
    pool.InitSortedContexts();
    ASSERT_EQ(2u, pool.SortedContexts().size());
    EXPECT_EQ(context3_.Get(), pool.SortedContexts()[0].Get());
    EXPECT_TRUE(context3_->IsAffinity());
    EXPECT_FALSE(context1_->IsAffinity());

    UrmaContextPool crossOnly;
    crossOnly.physical_cpu_id_ = 3; /* 无 udmac3, 全部异 chip */
    crossOnly.select_point_same_ = 7;
    crossOnly.select_point_cross_ = 7;
    crossOnly.contexts_[{"udmac0", 1}] = context1_;
    crossOnly.contexts_[{"udmac1", 2}] = context2_;
    crossOnly.InitSortedContexts();
    EXPECT_FALSE(context1_->IsAffinity());
    EXPECT_EQ(0u, crossOnly.select_point_same_); /* 无同 chip 候选时轮询游标重置为 0 */
    EXPECT_EQ(0u, crossOnly.select_point_cross_);
}

TEST_F(UrmaContextPoolTest, SettingLoadEnvAppliesAllUrmaOptions)
{
    const char *names[] = {"UBS_DEV_NAME", "UBS_DEV_EID_INDEX", "UBS_POLLER_COUNT", "UBS_EPOLL_MODE"};
    const char *values[] = {"ut_dev", "17", "3", "epoll"};
    std::string saved[4];
    bool existed[4]{};
    for (size_t i = 0; i < 4; ++i) {
        const char *value = getenv(names[i]);
        existed[i] = value != nullptr;
        saved[i] = value == nullptr ? "" : value;
        ASSERT_EQ(0, setenv(names[i], values[i], 1));
    }

    UrmaSetting::AddRules();
    EXPECT_EQ(UBS_OK, UrmaSetting::LoadEnv());
    EXPECT_EQ("ut_dev", UrmaSetting::UBS_DEV_NAME);
    EXPECT_EQ(17u, UrmaSetting::UBS_DEV_EID_INDEX);
    EXPECT_EQ(3u, UrmaSetting::UBS_POLLER_COUNT);
    EXPECT_EQ(EPOLL, UrmaSetting::UBS_EPOLL_MODE);

    for (size_t i = 0; i < 4; ++i) {
        if (existed[i]) {
            setenv(names[i], saved[i].c_str(), 1);
        } else {
            unsetenv(names[i]);
        }
    }
}

TEST_F(UrmaContextPoolTest, NonZeroChipIdAppliedBeforeAffinitySort)
{
    UrmaContextPool pool;
    /* 本端 chip id 非零：亲和设备名为 udmac1，候选同时覆盖 udmac0 / udmac1 两个 chip */
    pool.physical_cpu_id_ = 1;
    pool.contexts_[{"udmac0", 1}] = context1_;
    pool.contexts_[{"udmac0", 2}] = context2_;
    pool.contexts_[{"udmac1", 1}] = context3_;
    pool.contexts_[{"udmac1", 2}] = context4_;

    pool.InitSortedContexts();

    std::vector<UrmaContextPtr> sorted = pool.SortedContexts();
    ASSERT_EQ(4u, sorted.size());
    /* 本 chip 设备整体前置于异 chip 设备，组内保持 (dev, eid) 的 map 序 */
    EXPECT_EQ(context3_.Get(), sorted[0].Get());
    EXPECT_EQ(context4_.Get(), sorted[1].Get());
    EXPECT_EQ(context1_.Get(), sorted[2].Get());
    EXPECT_EQ(context2_.Get(), sorted[3].Get());
    EXPECT_TRUE(context3_->IsAffinity());
    EXPECT_TRUE(context4_->IsAffinity());
    EXPECT_FALSE(context1_->IsAffinity());
    EXPECT_FALSE(context2_->IsAffinity());
}

TEST_F(UrmaContextPoolTest, HeterogeneousOrdinalsMatchHealthByEid)
{
    /* 本端以 udmac0 优先、对端以 udmac1 优先：同一组 (dev, eid) 在两端的序号不同 */
    UrmaContextPool local;
    local.physical_cpu_id_ = 0;
    local.contexts_[{"udmac0", 1}] = context1_;
    local.contexts_[{"udmac0", 2}] = context2_;
    local.contexts_[{"udmac1", 1}] = context3_;
    local.contexts_[{"udmac1", 2}] = context4_;
    local.InitSortedContexts();
    UrmaContextPool peer;
    peer.contexts_[{"udmac0", 1}] = context1_;
    peer.contexts_[{"udmac0", 2}] = context2_;
    peer.contexts_[{"udmac1", 1}] = context3_;
    peer.contexts_[{"udmac1", 2}] = context4_;
    /* GetContext 要求池已完成 Init；Init 会按 /proc 重算 cpu id，需在其后重新指定本端 chip 并排序 */
    ASSERT_EQ(UBS_OK, peer.Init());
    peer.physical_cpu_id_ = 1;
    peer.InitSortedContexts();
    context2_->RecordPortError(1);

    std::vector<UrmaContextPtr> localSorted = local.SortedContexts();
    std::vector<UrmaContextPtr> peerSorted = peer.SortedContexts();
    ASSERT_EQ(4u, localSorted.size());
    ASSERT_EQ(4u, peerSorted.size());
    /* udmac0/eid2 在本端序号 1、对端序号 3：坏口状态随 (dev, eid) 走，不随序号走 */
    EXPECT_EQ(context2_.Get(), localSorted[1].Get());
    EXPECT_EQ(context2_.Get(), peerSorted[3].Get());
    EXPECT_TRUE(localSorted[1]->IsBadPort());
    EXPECT_TRUE(peerSorted[3]->IsBadPort());
    /* 占用对方序号的另一个口不得继承坏口状态 */
    EXPECT_EQ(context4_.Get(), localSorted[3].Get());
    EXPECT_EQ(context4_.Get(), peerSorted[1].Get());
    EXPECT_FALSE(localSorted[3]->IsBadPort());
    EXPECT_FALSE(peerSorted[1]->IsBadPort());

    UrmaContextPtr byEid;
    ASSERT_EQ(UBS_OK, peer.GetContext("udmac0", 2, byEid));
    EXPECT_EQ(context2_.Get(), byEid.Get());
    EXPECT_TRUE(byEid->IsBadPort());
}

TEST_F(UrmaContextPoolTest, SelectContextHandlesHealthPolicyAndIndex)
{
    UrmaContextPool pool;
    pool.physical_cpu_id_ = 0;
    pool.contexts_by_index_[6] = context1_;
    pool.contexts_by_index_[7] = context2_;
    int32_t pathId = 0;
    int32_t activeIndex = -1;
    PathSelectStats stats;

    /* 健康策略（对端冷却掩码）为空：两个健康口轮询返回，path 与 index 成对 */
    EXPECT_EQ(context1_.Get(), pool.SelectPath(0, 0, &pathId, &activeIndex, &stats).Get());
    EXPECT_EQ(1, pathId);
    EXPECT_EQ(6, activeIndex);
    EXPECT_EQ(0u, stats.skipped_by_mask);
    EXPECT_EQ(context2_.Get(), pool.SelectPath(0, 0, &pathId, &activeIndex).Get());
    EXPECT_EQ(2, pathId);
    EXPECT_EQ(7, activeIndex);

    /* 掩掉 path 1：只返回 path 2，并统计被掩掉的口 */
    EXPECT_EQ(context2_.Get(), pool.SelectPath(0x01, 0, &pathId, &activeIndex, &stats).Get());
    EXPECT_EQ(2, pathId);
    EXPECT_EQ(7, activeIndex);
    EXPECT_EQ(1u, stats.skipped_by_mask);

    /* 按下标取口：协商得到的 active index 直接映射到对应 context，越界返回空 */
    EXPECT_EQ(context1_.Get(), pool.ContextByActiveIndex(6).Get());
    EXPECT_EQ(context2_.Get(), pool.ContextByActiveIndex(7).Get());
    EXPECT_EQ(nullptr, pool.ContextByActiveIndex(8).Get());
    EXPECT_EQ(nullptr, pool.ContextByActiveIndex(-1).Get());
}

TEST_F(UrmaContextPoolTest, InitSortedContextsUsesDifferentChipWhenAffinityListEmpty)
{
    UrmaContextPool pool;
    /* 本端 chip id 对应的设备不存在：亲和候选为空，全部落入异 chip 候选表 */
    pool.physical_cpu_id_ = 7;
    pool.contexts_[{"udmac0", 1}] = context1_;
    pool.contexts_[{"udmac0", 2}] = context2_;
    pool.contexts_[{"udmac1", 1}] = context3_;
    pool.contexts_[{"udmac1", 2}] = context4_;

    pool.InitSortedContexts(); /* 亲和表为空时不得对空表取模（SIGFPE） */

    EXPECT_EQ(0u, pool.select_point_same_);
    EXPECT_EQ(0u, pool.select_point_cross_);
    std::vector<UrmaContextPtr> sorted = pool.SortedContexts();
    ASSERT_EQ(4u, sorted.size());
    EXPECT_EQ(context1_.Get(), sorted[0].Get());
    EXPECT_EQ(context4_.Get(), sorted[3].Get());
    for (const UrmaContextPtr &ctx : sorted) {
        EXPECT_FALSE(ctx->IsAffinity());
    }

    /* Path topology only defines supported physical CPU pairs.  An out-of-model
     * CPU id must fail safely; this regression is about avoiding empty-list modulo,
     * not inventing a path for an unknown topology. */
    pool.contexts_by_index_[6] = context3_;
    int32_t pathId = 0;
    int32_t activeIndex = -1;
    EXPECT_EQ(nullptr, pool.SelectPath(0, 0, &pathId, &activeIndex).Get());
    EXPECT_EQ(-1, activeIndex);
}

TEST_F(UrmaContextPoolTest, InitSortedContextsRejectsAllCandidatesFiltered)
{
    /* Empty hardware discovery is a valid initialized state: callers can choose
     * TCP fallback, while SelectPath reports no usable URMA context. */
    UrmaContextPool empty;
    EXPECT_EQ(UBS_OK, empty.Init());
    EXPECT_TRUE(empty.inited_);
    EXPECT_TRUE(empty.SortedContexts().empty());

    /* 候选全部被过滤（空指针 context）：排序结果为空，且选路得不到可用口 */
    UrmaContextPool filtered;
    filtered.contexts_[{"udmac0", 1}] = nullptr;
    filtered.contexts_[{"udmac1", 1}] = nullptr;
    filtered.InitSortedContexts();
    EXPECT_TRUE(filtered.SortedContexts().empty());
    int32_t pathId = 0;
    int32_t activeIndex = -1;
    EXPECT_EQ(nullptr, filtered.SelectPath(0, 0, &pathId, &activeIndex).Get());
}

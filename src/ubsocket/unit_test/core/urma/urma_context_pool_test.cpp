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

TEST_F(UrmaContextPoolTest, SelectContextHandlesHealthPolicyAndIndex)
{
    UrmaContextPool pool;
    context1_->SetAffinity(true);
    context2_->SetAffinity(false);
    pool.sorted_contexts_ = {context1_, context2_};
    UrmaContextHealthEntry health[2]{};
    health[0].eid_index = 1;
    health[1].eid_index = 2;
    int32_t selected = -1;
    EXPECT_EQ(context1_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 2).Get());
    EXPECT_EQ(0, selected);

    health[0].is_bad = true;
    EXPECT_EQ(context2_.Get(), pool.SelectContext(PSP_RANDOM, &selected, health, 2).Get());
    EXPECT_EQ(1, selected);
    health[1].is_bad = true;
    EXPECT_EQ(nullptr, pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 2).Get());
}

TEST_F(UrmaContextPoolTest, SelectContextRoundRobinAndInvalidPolicy)
{
    UrmaContextPool pool;
    context1_->SetAffinity(true);
    context2_->SetAffinity(true);
    pool.sorted_contexts_ = {context1_, context2_};
    UrmaContextHealthEntry health[2]{};
    int32_t selected = -1;
    EXPECT_EQ(context1_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 2).Get());
    EXPECT_EQ(context2_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 2).Get());
    EXPECT_EQ(nullptr, pool.SelectContext(PSP_COUNT, &selected, health, 2).Get());
}

/* 严格亲和: 本 chip 有健康口时异 chip 不参与, 全坏才收满异 chip 两口, 四个位置全坏返回
 * nullptr。index 始终是原始位置, 不能因跳过坏口而压缩。 */
TEST_F(UrmaContextPoolTest, SelectContextPrefersSameChipThenFallsBackToCrossChip)
{
    UrmaContextPool pool;
    context1_->SetAffinity(true);
    context2_->SetAffinity(true);
    context3_->SetAffinity(false);
    context4_->SetAffinity(false);
    pool.sorted_contexts_ = {context1_, context2_, context3_, context4_};
    UrmaContextHealthEntry health[4]{};
    int32_t selected = -1;

    context1_->RecordPortError(1); /* 位置 0 坏: 只选位置 1 */
    EXPECT_EQ(context2_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
    EXPECT_EQ(1, selected);

    context2_->RecordPortError(1); /* 本 chip 全坏: 异 chip 两个口都要进候选 */
    EXPECT_EQ(context3_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
    EXPECT_EQ(2, selected);
    EXPECT_EQ(context4_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
    EXPECT_EQ(3, selected);

    context3_->RecordPortError(1); /* 四个位置全坏: 没有兜底路径 */
    context4_->RecordPortError(1);
    EXPECT_EQ(nullptr, pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
}

/* 对端上报的冷却与本端等价: 位置 0 被对端标坏时位置 1 仍是 index 1;
 * 位置 0(对端) + 位置 1(本端) 同时失效才退异 chip, index 仍是 2。 */
TEST_F(UrmaContextPoolTest, SelectContextMergesPeerBadPortWithoutShiftingIndex)
{
    UrmaContextPool pool;
    context1_->SetAffinity(true);
    context2_->SetAffinity(true);
    context3_->SetAffinity(false);
    context4_->SetAffinity(false);
    pool.sorted_contexts_ = {context1_, context2_, context3_, context4_};
    UrmaContextHealthEntry health[4]{};
    health[0].is_bad = true;

    int32_t selected = -1;
    EXPECT_EQ(context2_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
    EXPECT_EQ(1, selected);

    context2_->RecordPortError(1);
    EXPECT_EQ(context3_.Get(), pool.SelectContext(PSP_ROUND_ROBIN, &selected, health, 4).Get());
    EXPECT_EQ(2, selected);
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
    crossOnly.select_point_ = 7;
    crossOnly.contexts_[{"udmac0", 1}] = context1_;
    crossOnly.contexts_[{"udmac1", 2}] = context2_;
    crossOnly.InitSortedContexts();
    EXPECT_FALSE(context1_->IsAffinity());
    EXPECT_EQ(0u, crossOnly.select_point_); /* 无同 chip 候选时轮询游标重置为 0 */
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

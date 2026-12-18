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

#include <sstream>

#include "fc/urma_fc_event_adapter.h"
#include "urma_poller_agg.h"
#include "urma_setting.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
int g_pollReturns[8]{};
uint32_t g_pollIndex = 0;
uint32_t g_pollCount = 0;
uint32_t g_rearmCount = 0;
uint32_t g_pollCountAtRearm = 0;
uint32_t g_handlerCount = 0;
uint32_t g_handlerCqeCount = 0;
urma_jfce_t g_createdJfce{};
urma_jfc_t g_createdJfc[2]{};
uint32_t g_createdJfcCount = 0;
bool g_failCreateJfce = false;
bool g_failCreateJfc = false;
urma_status_t g_rearmReturn = URMA_SUCCESS;
int g_waitReturn = 0;

int MockPollJfc(urma_jfc_t *, int, urma_cr_t *)
{
    ++g_pollCount;
    return g_pollReturns[g_pollIndex < 8 ? g_pollIndex++ : 7];
}

urma_status_t MockRearmJfc(urma_jfc_t *, bool)
{
    g_pollCountAtRearm = g_pollCount;
    ++g_rearmCount;
    return g_rearmReturn;
}

int MockWaitJfc(urma_jfce_t *, uint32_t, int, urma_jfc_t *[])
{
    return g_waitReturn;
}

void MockAckJfc(urma_jfc_t *[], uint32_t[], uint32_t) {}

urma_status_t MockDeleteJfc(urma_jfc_t *)
{
    return URMA_SUCCESS;
}

urma_status_t MockDeleteJfce(urma_jfce_t *)
{
    return URMA_SUCCESS;
}

urma_status_t MockDeleteContext(urma_context_t *)
{
    return URMA_SUCCESS;
}

urma_jfce_t *MockCreateJfce(urma_context_t *)
{
    return g_failCreateJfce ? nullptr : &g_createdJfce;
}

urma_jfc_t *MockCreateJfc(urma_context_t *, urma_jfc_cfg_t *)
{
    if (g_failCreateJfc || g_createdJfcCount >= 2) {
        return nullptr;
    }
    return &g_createdJfc[g_createdJfcCount++];
}

ock::ubs::Result HandleCqe(uint32_t, int count, urma_cr_t *, const UrmaContextPtr &)
{
    ++g_handlerCount;
    g_handlerCqeCount += static_cast<uint32_t>(count);
    return UBS_OK;
}
} // namespace

class UrmaPollerAggTest : public testing::Test {
protected:
    void SetUp() override
    {
        savedApiLoaded_ = UrmaApi::LOADED;
        savedSpinUs_ = UrmaSetting::UBS_POLLER_SPIN_US;
        UrmaSetting::UBS_POLLER_SPIN_US = 0;
        UrmaApi::LOADED = true;
        g_pollIndex = 0;
        g_pollCount = 0;
        g_rearmCount = 0;
        g_pollCountAtRearm = 0;
        g_handlerCount = 0;
        g_handlerCqeCount = 0;
        g_createdJfcCount = 0;
        g_failCreateJfce = false;
        g_failCreateJfc = false;
        g_rearmReturn = URMA_SUCCESS;
        g_waitReturn = 0;
        for (auto &value : g_pollReturns) {
            value = 0;
        }
        UrmaApi::urma_poll_jfc_ptr = MockPollJfc;
        UrmaApi::urma_rearm_jfc_ptr = MockRearmJfc;
        UrmaApi::urma_wait_jfc_ptr = MockWaitJfc;
        UrmaApi::urma_ack_jfc_ptr = MockAckJfc;
        UrmaApi::urma_delete_jfc_ptr = MockDeleteJfc;
        UrmaApi::urma_delete_jfce_ptr = MockDeleteJfce;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;
        UrmaApi::urma_create_jfce_ptr = MockCreateJfce;
        UrmaApi::urma_create_jfc_ptr = MockCreateJfc;

        device_ = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
        context_ = MakeRef<UrmaContext>(&raw_context_, device_, urma_eid_info_t{});
        context_->context_id_ = 7;
        raw_jfce_.fd = 91;
        jfce_ = MakeRef<UrmaJfce>(&raw_jfce_, context_);
        jfc1_ = MakeRef<UrmaJfc>(EVENT_POLLING, &raw_jfc_[0], &raw_jfce_, context_);
        jfc2_ = MakeRef<UrmaJfc>(EVENT_POLLING, &raw_jfc_[1], &raw_jfce_, context_);
    }

    void TearDown() override
    {
        jfc2_ = nullptr;
        jfc1_ = nullptr;
        jfce_ = nullptr;
        context_ = nullptr;
        device_ = nullptr;
        UrmaApi::urma_poll_jfc_ptr = nullptr;
        UrmaApi::urma_rearm_jfc_ptr = nullptr;
        UrmaApi::urma_wait_jfc_ptr = nullptr;
        UrmaApi::urma_ack_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfce_ptr = nullptr;
        UrmaApi::urma_delete_context_ptr = nullptr;
        UrmaApi::urma_create_jfce_ptr = nullptr;
        UrmaApi::urma_create_jfc_ptr = nullptr;
        GlobalMockObject::verify();
        UrmaSetting::UBS_POLLER_SPIN_US = savedSpinUs_;
        UrmaApi::LOADED = savedApiLoaded_;
    }

    UrmaAppPollerStartOptions MakeStartOptions()
    {
        UrmaAppPollerStartOptions options;
        options.jfce = jfce_;
        options.handler = HandleCqe;
        options.index = 3;
        options.jfcVector = {jfc1_};
        return options;
    }

    UrmaAggPollerOptions MakeSetOptions()
    {
        UrmaAggPollerOptions options;
        options.cqe_handler = HandleCqe;
        options.context_pool = MakeRef<UrmaContextPool>();
        return options;
    }

    urma_context_t raw_context_{};
    urma_jfce_t raw_jfce_{};
    urma_jfc_t raw_jfc_[2]{};
    UrmaDevicePtr device_{nullptr};
    UrmaContextPtr context_{nullptr};
    UrmaJfcePtr jfce_{nullptr};
    UrmaJfcPtr jfc1_{nullptr};
    UrmaJfcPtr jfc2_{nullptr};
    bool savedApiLoaded_{false};
    uint32_t savedSpinUs_{50};
};

TEST_F(UrmaPollerAggTest, Options_StreamContainsConfiguration)
{
    auto options = MakeSetOptions();
    options.run_in_thread = true;
    options.poller_count_per_context = 2;
    options.jfc_depth = 128;
    std::ostringstream os;
    os << options;
    EXPECT_NE(std::string::npos, os.str().find("jfc per poller: 2"));
    EXPECT_NE(std::string::npos, os.str().find("jfc_depth: 128"));
}

TEST_F(UrmaPollerAggTest, Dedicated_StartSelectStopAndIdempotence)
{
    UrmaDedicatedJfcAggPoller poller;
    UrmaJfcPtr selected;
    EXPECT_EQ(UBS_ERROR, poller.SelectJfc(selected));
    auto options = MakeStartOptions();
    ASSERT_EQ(UBS_OK, poller.Start(options));
    EXPECT_EQ(UBS_OK, poller.Start(options));
    EXPECT_EQ(jfce_.Get(), poller.Jfce().Get());
    ASSERT_EQ(UBS_OK, poller.SelectJfc(selected));
    EXPECT_EQ(jfc1_.Get(), selected.Get());
    poller.Stop();
    poller.Stop();
    EXPECT_EQ(nullptr, poller.Jfce().Get());
}

TEST_F(UrmaPollerAggTest, Dedicated_SelectJfcUsesRoundRobin)
{
    UrmaDedicatedJfcAggPoller poller;
    auto options = MakeStartOptions();
    options.jfcVector.push_back(jfc2_);
    ASSERT_EQ(UBS_OK, poller.Start(options));
    UrmaJfcPtr first;
    UrmaJfcPtr second;
    ASSERT_EQ(UBS_OK, poller.SelectJfc(first));
    ASSERT_EQ(UBS_OK, poller.SelectJfc(second));
    EXPECT_EQ(jfc1_.Get(), first.Get());
    EXPECT_EQ(jfc2_.Get(), second.Get());
}

TEST_F(UrmaPollerAggTest, Dedicated_PollValidatesState)
{
    UrmaDedicatedJfcAggPoller poller;
    EXPECT_EQ(UBS_ERROR, poller.poll());
    auto options = MakeStartOptions();
    options.handler = nullptr;
    ASSERT_EQ(UBS_OK, poller.Start(options));
    EXPECT_EQ(UBS_ERROR, poller.poll());
}

TEST_F(UrmaPollerAggTest, Dedicated_PollDispatchesAndRearms)
{
    g_waitReturn = 1; /* JFCE reports a ready JFC so poll() proceeds to drain */
    g_pollReturns[0] = 2;
    g_pollReturns[1] = 0;
    UrmaDedicatedJfcAggPoller poller;
    ASSERT_EQ(UBS_OK, poller.Start(MakeStartOptions()));
    EXPECT_EQ(UBS_OK, poller.poll());
    EXPECT_EQ(2u, g_pollCount);
    EXPECT_EQ(1u, g_rearmCount);
    EXPECT_EQ(0u, g_pollCountAtRearm);
    EXPECT_EQ(1u, g_handlerCount);
    EXPECT_EQ(2u, g_handlerCqeCount);
}

TEST_F(UrmaPollerAggTest, Dedicated_PollPropagatesDriverFailure)
{
    g_waitReturn = 1; /* reach the jfc poll where the driver failure is injected */
    g_pollReturns[0] = -1;
    UrmaDedicatedJfcAggPoller poller;
    ASSERT_EQ(UBS_OK, poller.Start(MakeStartOptions()));
    EXPECT_EQ(UBS_ERROR, poller.poll());
}

TEST_F(UrmaPollerAggTest, Shared_SelectAndPollCoverStoredState)
{
    UrmaSharedJfcAggPollerWithThread poller;
    UrmaJfcPtr selected;
    EXPECT_EQ(UBS_ERROR, poller.SelectJfc(selected));
    poller.jfce_ = jfce_;
    poller.jfc_vector_ = {jfc1_, jfc2_};
    ASSERT_EQ(UBS_OK, poller.SelectJfc(selected));
    EXPECT_EQ(jfc1_.Get(), selected.Get());
    ASSERT_EQ(UBS_OK, poller.SelectJfc(selected));
    EXPECT_EQ(jfc2_.Get(), selected.Get());
    EXPECT_EQ(jfce_.Get(), poller.Jfce().Get());
    EXPECT_EQ(UBS_OK, poller.poll());
    poller.jfce_ = nullptr;
    poller.jfc_vector_.clear();
}

TEST_F(UrmaPollerAggTest, Shared_StartRejectsNullHandler)
{
    UrmaSharedJfcAggPollerWithThread poller;
    auto options = MakeStartOptions();
    options.handler = nullptr;
    EXPECT_EQ(UBS_ERROR, poller.Start(options));
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UrmaPollerAggTest, Shared_StartAndStopCoversBusyThreadLifecycle)
{
    UrmaSharedJfcAggPollerWithThread poller;
    auto options = MakeStartOptions();
    options.busyPoll = true;

    ASSERT_EQ(UBS_OK, poller.Start(options));
    EXPECT_TRUE(poller.started_.load());
    EXPECT_EQ(UBS_OK, poller.Start(options));
    poller.Stop();
    EXPECT_FALSE(poller.started_.load());
    poller.Stop();
}

TEST_F(UrmaPollerAggTest, Shared_StartAndStopCoversEventThreadLifecycle)
{
    UrmaSharedJfcAggPollerWithThread poller;
    auto options = MakeStartOptions();
    options.busyPoll = false;
    MOCKER_CPP(&UrmaSharedJfcAggPollerWithThread::SetupWakeupJetty)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    /* Wakeup 已虚化 (bool), mockcpp 无法打桩: Stop 走真实实现——jetty 被 mock 掉,
     * 按"已 start 且无 jetty"返回 false 并打 ERR (预期内); 事件线程由 mock 的
     * wait_jfc 立即返回驱动, join 不受影响。 */
    MOCKER_CPP(&UrmaSharedJfcAggPollerWithThread::DestroyWakeupJetty).expects(once());

    ASSERT_EQ(UBS_OK, poller.Start(options));
    EXPECT_TRUE(poller.started_.load());
    poller.Stop();
    EXPECT_FALSE(poller.started_.load());
}

TEST_F(UrmaPollerAggTest, Shared_WakeupSetupFailureDoesNotStartThread)
{
    UrmaSharedJfcAggPollerWithThread poller;
    auto options = MakeStartOptions();
    options.busyPoll = false;
    MOCKER_CPP(&UrmaSharedJfcAggPollerWithThread::SetupWakeupJetty)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));

    EXPECT_EQ(UBS_ERROR, poller.Start(options));
    EXPECT_FALSE(poller.started_.load());
    EXPECT_FALSE(poller.thread_.joinable());
    poller.Stop();
}

TEST_F(UrmaPollerAggTest, Shared_WakeupRegistrationFailureReleasesBuffer)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.jfc_vector_ = {jfc1_};
    MOCKER_CPP(&UrmaApi::urma_register_seg)
        .expects(once())
        .will(returnValue(static_cast<urma_target_seg_t *>(nullptr)));
    MOCKER_CPP(&UrmaContext::CreateJfrJetty).expects(never());

    errno = 0;
    EXPECT_EQ(UBS_ERROR, poller.SetupWakeupJetty());
    EXPECT_EQ(EIO, errno); /* register_seg 指针型失败且驱动未设 errno → RESOURCE 组兜底 EIO */
    EXPECT_EQ(nullptr, poller.wakeup_buf_);
    EXPECT_EQ(nullptr, poller.wakeup_seg_);
    EXPECT_EQ(nullptr, poller.wakeup_jetty_.Get());
}

TEST_F(UrmaPollerAggTest, Shared_DestroyWakeupJettyUnregisterFailureSetsErrno)
{
    urma_target_seg_t segment{};
    UrmaSharedJfcAggPollerWithThread poller;
    poller.wakeup_seg_ = &segment;
    MOCKER_CPP(&UrmaApi::urma_unregister_seg).expects(once()).will(returnValue(URMA_FAIL));

    errno = 0;
    poller.DestroyWakeupJetty();
    EXPECT_EQ(EIO, errno); /* unregister_seg URMA_FAIL → RESOURCE 组兜底 EIO */
    EXPECT_EQ(nullptr, poller.wakeup_seg_);
}

TEST_F(UrmaPollerAggTest, Shared_DrainCqesRearmFailureSetsErrno)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.cqe_handler_ = HandleCqe;
    urma_jfc_t *events[2] = {nullptr, &raw_jfc_[0]};
    g_pollReturns[0] = 1;
    g_pollReturns[1] = 0;
    g_rearmReturn = URMA_FAIL;

    errno = 0;
    EXPECT_EQ(UBS_OK, poller.DrainCqes(events, 2));
    EXPECT_EQ(1u, g_rearmCount);
    EXPECT_EQ(EIO, errno); /* rearm_jfc URMA_FAIL → COMPLETION 组兜底 EIO */
}

TEST_F(UrmaPollerAggTest, Shared_WakeupResourceFailureUnregistersSegment)
{
    urma_target_seg_t segment{};
    UrmaSharedJfcAggPollerWithThread poller;
    poller.jfc_vector_ = {jfc1_};
    MOCKER_CPP(&UrmaApi::urma_register_seg).expects(once()).will(returnValue(&segment));
    MOCKER_CPP(&UrmaContext::CreateJfrJetty)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_ERROR)));
    MOCKER_CPP(&UrmaApi::urma_unregister_seg).expects(once()).will(returnValue(URMA_SUCCESS));

    EXPECT_EQ(UBS_ERROR, poller.SetupWakeupJetty());
    EXPECT_EQ(nullptr, poller.wakeup_buf_);
    EXPECT_EQ(nullptr, poller.wakeup_seg_);
    EXPECT_EQ(nullptr, poller.wakeup_jetty_.Get());
}

TEST_F(UrmaPollerAggTest, Shared_BusyPollDispatchesUntilStopped)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.jfc_vector_ = {jfc1_};
    poller.cqe_handler_ = [&poller](uint32_t, int, urma_cr_t *, const UrmaContextPtr &) {
        ++g_handlerCount;
        poller.stopping_ = true;
        return UBS_OK;
    };
    g_pollReturns[0] = 1;
    poller.BusyPoll();
    EXPECT_EQ(1u, g_handlerCount);
}

TEST_F(UrmaPollerAggTest, Shared_EventPollRejectsInvalidJfcCount)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.EventPoll();
    poller.jfc_vector_.resize(65, jfc1_);
    poller.EventPoll();
    SUCCEED();
}

TEST_F(UrmaPollerAggTest, Shared_DrainCqesHandlesEmptySuccessAndFailure)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.cqe_handler_ = HandleCqe;
    urma_jfc_t *events[2] = {nullptr, &raw_jfc_[0]};
    g_pollReturns[0] = 1;
    g_pollReturns[1] = 0;
    EXPECT_EQ(UBS_OK, poller.DrainCqes(events, 2));
    EXPECT_EQ(1u, g_handlerCount);
    /* 排空 2 次 poll + rearm 后补一轮单次 poll 1 次 = 3 次 */
    EXPECT_EQ(3u, g_pollCount);
    EXPECT_EQ(1u, g_rearmCount);
    /* rearm 从排空前后移到排空后，rearm 时已完成 2 次 poll */
    EXPECT_EQ(2u, g_pollCountAtRearm);

    poller.stopping_ = false;
    g_pollIndex = 0;
    g_pollReturns[0] = -1;
    EXPECT_EQ(UBS_ERROR, poller.DrainCqes(events + 1, 1));
    /* poll 失败只向上返回错误，不再置 stopping_（见 57e333f4） */
    EXPECT_FALSE(poller.stopping_);
    /* 首轮 3 次 + 失败路径 1 次 = 4 次 */
    EXPECT_EQ(4u, g_pollCount);
    EXPECT_EQ(2u, g_rearmCount);
    EXPECT_EQ(4u, g_pollCountAtRearm);
}

TEST_F(UrmaPollerAggTest, PollerSet_VerifyOptionsAndEmptyPoolLifecycle)
{
    UrmaAggPollerSet pollers;
    auto options = MakeSetOptions();
    options.poller_count_per_context = 17;
    EXPECT_EQ(UBS_INVALID_PARAM, pollers.Init(options));
    options.poller_count_per_context = 1;
    options.cqe_handler = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, pollers.Init(options));
    options.cqe_handler = HandleCqe;
    options.context_pool = nullptr;
    EXPECT_EQ(UBS_INVALID_PARAM, pollers.Init(options));

    options = MakeSetOptions();
    EXPECT_EQ(UBS_OK, pollers.Init(options));
    EXPECT_EQ(UBS_OK, pollers.Init(options));
    EXPECT_TRUE(pollers.GetAllPollers().empty());
    pollers.UnInit();
    pollers.UnInit();
}

TEST_F(UrmaPollerAggTest, PollerSet_CreateDedicatedPollerAndSelectJfc)
{
    UrmaAggPollerSet pollers;
    auto options = MakeSetOptions();
    options.poller_count_per_context = 2;
    options.context_pool->sorted_contexts_.push_back(context_);
    ASSERT_EQ(UBS_OK, pollers.Init(options));
    ASSERT_EQ(1u, pollers.GetAllPollers().size());
    UrmaJfcPtr selected;
    EXPECT_EQ(UBS_OK, pollers.SelectJfc(context_, selected));
    EXPECT_NE(nullptr, selected.Get());
    auto *firstJfc = selected->Handle();
    EXPECT_EQ(UBS_OK, pollers.SelectJfc(context_, selected));
    EXPECT_NE(nullptr, selected.Get());
    /* per-jetty creation in the shared pool relies on this round-robin to spread jetties
     * across all jfcs of the ctx when UBS_POLLER_COUNT > 1 */
    EXPECT_NE(firstJfc, selected->Handle());
    EXPECT_EQ(2u, g_createdJfcCount);
}

TEST_F(UrmaPollerAggTest, PollerSet_CreateThreadedPollerAndStop)
{
    UrmaAggPollerSet pollers;
    auto options = MakeSetOptions();
    options.run_in_thread = true;
    options.polling_type = BUSY_POLLING;
    options.context_pool->sorted_contexts_.push_back(context_);

    ASSERT_EQ(UBS_OK, pollers.Init(options));
    ASSERT_EQ(1U, pollers.GetAllPollers().size());
    UrmaJfcPtr selected;
    EXPECT_EQ(UBS_OK, pollers.SelectJfc(context_, selected));
    EXPECT_NE(nullptr, selected.Get());
    pollers.UnInit();
    EXPECT_TRUE(pollers.GetAllPollers().empty());
}

TEST_F(UrmaPollerAggTest, PollerSet_CreatePollerRollsBackDriverFailures)
{
    auto options = MakeSetOptions();
    options.context_pool->sorted_contexts_.push_back(context_);
    UrmaAggPollerSet jfceFailure;
    g_failCreateJfce = true;
    EXPECT_EQ(UBS_ERROR, jfceFailure.Init(options));
    EXPECT_TRUE(jfceFailure.GetAllPollers().empty());

    g_failCreateJfce = false;
    g_failCreateJfc = true;
    UrmaAggPollerSet jfcFailure;
    EXPECT_EQ(UBS_ERROR, jfcFailure.Init(options));
    EXPECT_TRUE(jfcFailure.GetAllPollers().empty());
}

TEST_F(UrmaPollerAggTest, PollerSet_SelectJfcValidatesContextAndPoller)
{
    UrmaAggPollerSet pollers;
    UrmaJfcPtr selected;
    EXPECT_EQ(UBS_INVALID_PARAM, pollers.SelectJfc(nullptr, selected));
    EXPECT_EQ(UBS_ERROR, pollers.SelectJfc(context_, selected));
    pollers.pollers_[context_->Id()] = nullptr;
    EXPECT_EQ(UBS_ERROR, pollers.SelectJfc(context_, selected));
}

TEST_F(UrmaPollerAggTest, FcEventPollWaitMs_BoundedOnlyForPollerModeWithFc)
{
    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;

    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    EXPECT_EQ(200, FcEventPollWaitMs(true)); /* POLLER + 流控开: 有界兜底 */

    UrmaSetting::UBS_EPOLL_MODE = EPOLL;
    EXPECT_EQ(-1, FcEventPollWaitMs(true)); /* EPOLL: notify 钩子兜底, 无限期阻塞 */

    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    EXPECT_EQ(-1, FcEventPollWaitMs(false)); /* 流控关: 无 parked 链, 无限期阻塞 */

    UrmaSetting::UBS_EPOLL_MODE = savedMode;
}

/* ===================== 定向唤醒 (WakeOwners / Wakeup 协议) ===================== */

namespace {
/* Wakeup 已虚化, mockcpp 无法打桩虚函数: 计数子类断言 Set::WakeOwners 的匹配语义。 */
class WakeCountingPoller : public UrmaSharedJfcAggPollerWithThread {
public:
    bool Wakeup() noexcept override
    {
        ++wake_count_;
        return wake_result_;
    }

    int wake_count_ = 0;
    bool wake_result_ = true;
};
} // namespace

TEST_F(UrmaPollerAggTest, WakeOwners_MatchesOwnerThreadOnly)
{
    UrmaAggPollerSet pollers;
    auto owned = MakeRef<WakeCountingPoller>();
    pollers.pollers_[0] = RefStaticCast<UrmaAggPoller>(owned);

    /* 未启动线程的 poller 其 OwnerThread 为默认 id: 命中属主定向唤醒。 */
    std::vector<std::thread::id> owners{std::thread::id()};
    EXPECT_TRUE(pollers.WakeOwners(owners));
    EXPECT_EQ(1, owned->wake_count_);

    /* 映射不到的属主: 不唤醒, 返回 false 交调用方回滚 (由空闲节拍兜底)。 */
    std::vector<std::thread::id> unknown{std::this_thread::get_id()};
    EXPECT_FALSE(pollers.WakeOwners(unknown));
    EXPECT_EQ(1, owned->wake_count_);

    /* 命中但唤醒失败: 整体 false。 */
    owned->wake_result_ = false;
    EXPECT_FALSE(pollers.WakeOwners(owners));
    EXPECT_EQ(2, owned->wake_count_);
}

namespace {
urma_jetty_t g_wakeupDummyJetty{};
urma_target_seg_t g_wakeupDummySeg{};
int g_wakeupSendCalls = 0;
int g_wakeupRecvCalls = 0;
bool g_failWakeupSend = false;
bool g_failWakeupRecv = false;

urma_status_t MockWakeupSend(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    ++g_wakeupSendCalls;
    return g_failWakeupSend ? static_cast<urma_status_t>(1) : URMA_SUCCESS;
}

urma_status_t MockWakeupRecv(urma_jetty_t *, urma_jfr_wr_t *, urma_jfr_wr_t **)
{
    ++g_wakeupRecvCalls;
    return g_failWakeupRecv ? static_cast<urma_status_t>(1) : URMA_SUCCESS;
}

/* 真实 poller + 假 jetty: PostSendWr/PostRecvWr 为 ALWAYS_INLINE, 在 UrmaApi
 * 函数指针层拦截 (与本套件 poll/wait 的 mock 方式一致)。 */
class WakeupApiMockGuard {
public:
    WakeupApiMockGuard()
    {
        g_wakeupSendCalls = 0;
        g_wakeupRecvCalls = 0;
        g_failWakeupSend = false;
        g_failWakeupRecv = false;
        UrmaApi::urma_post_jetty_send_wr_ptr = &MockWakeupSend;
        UrmaApi::urma_post_jetty_recv_wr_ptr = &MockWakeupRecv;
    }
    ~WakeupApiMockGuard()
    {
        UrmaApi::urma_post_jetty_send_wr_ptr = nullptr;
        UrmaApi::urma_post_jetty_recv_wr_ptr = nullptr;
    }
};
} // namespace

TEST_F(UrmaPollerAggTest, Wakeup_SendsAndRepostsRecvWr)
{
    WakeupApiMockGuard guard;
    UrmaSharedJfcAggPollerWithThread poller;
    poller.wakeup_jetty_ =
        MakeRef<UrmaJetty>(URMA_UTP, 1, &g_wakeupDummyJetty, context_, UrmaJfrPtr());
    poller.wakeup_seg_ = &g_wakeupDummySeg;
    poller.wakeup_buf_ = &g_wakeupDummySeg;
    /* 桩掉 Destroy: 析构会经 LOADED=true 的 API 指针删除假 jetty。 */
    MOCKER_CPP(&UrmaJetty::Destroy).stubs();

    EXPECT_TRUE(poller.Wakeup());
    EXPECT_EQ(1, g_wakeupSendCalls); /* 环回投递一次 */
    EXPECT_EQ(1, g_wakeupRecvCalls); /* 消耗即补投一个 recv WR (深度恒 1) */

    EXPECT_TRUE(poller.Wakeup()); /* 在途未收割: 敲门合并, 返回 true 但不再投递 */
    EXPECT_EQ(1, g_wakeupSendCalls);
    EXPECT_EQ(1, g_wakeupRecvCalls);

    poller.wake_in_flight_.store(false); /* 属主收割轮清闸后 */
    EXPECT_TRUE(poller.Wakeup()); /* 可再次真实投递 */
    EXPECT_EQ(2, g_wakeupSendCalls);
    EXPECT_EQ(2, g_wakeupRecvCalls);
}

TEST_F(UrmaPollerAggTest, Wakeup_SendFailReturnsFalseRecvSkipped)
{
    WakeupApiMockGuard guard;
    g_failWakeupSend = true;
    UrmaSharedJfcAggPollerWithThread poller;
    poller.wakeup_jetty_ =
        MakeRef<UrmaJetty>(URMA_UTP, 1, &g_wakeupDummyJetty, context_, UrmaJfrPtr());
    poller.wakeup_seg_ = &g_wakeupDummySeg;
    poller.wakeup_buf_ = &g_wakeupDummySeg;
    MOCKER_CPP(&UrmaJetty::Destroy).stubs();

    EXPECT_FALSE(poller.Wakeup()); /* 未送达: 调用方回滚重试 */
    EXPECT_EQ(1, g_wakeupSendCalls);
    EXPECT_EQ(0, g_wakeupRecvCalls); /* send 未落地: 不补投 */

    g_failWakeupSend = false;
    EXPECT_TRUE(poller.Wakeup()); /* 在途标记已随失败回滚: 重试真实投递 */
    EXPECT_EQ(2, g_wakeupSendCalls);
    EXPECT_EQ(1, g_wakeupRecvCalls);
}

TEST_F(UrmaPollerAggTest, Wakeup_RepostFailureStillDelivered)
{
    WakeupApiMockGuard guard;
    g_failWakeupRecv = true; /* send 成功但补投失败: 唤醒已送达, 只记日志 */
    UrmaSharedJfcAggPollerWithThread poller;
    poller.wakeup_jetty_ =
        MakeRef<UrmaJetty>(URMA_UTP, 1, &g_wakeupDummyJetty, context_, UrmaJfrPtr());
    poller.wakeup_seg_ = &g_wakeupDummySeg;
    poller.wakeup_buf_ = &g_wakeupDummySeg;
    MOCKER_CPP(&UrmaJetty::Destroy).stubs();

    EXPECT_TRUE(poller.Wakeup()); /* send 已落地: 返回 true */
    EXPECT_EQ(1, g_wakeupSendCalls);
    EXPECT_EQ(1, g_wakeupRecvCalls); /* 补投尝试过但失败 */

    EXPECT_TRUE(poller.Wakeup()); /* 在途 send 未收割: 敲门合并, 不再投递 */
    EXPECT_EQ(1, g_wakeupSendCalls);
}

TEST_F(UrmaPollerAggTest, Shared_DrainCqes_PostRearmProgressLoopsBackToDrain)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.cqe_handler_ = HandleCqe;
    urma_jfc_t *events[1] = {&raw_jfc_[0]};
    g_pollReturns[0] = 1;
    g_pollReturns[1] = 0;
    g_pollReturns[2] = 2; /* post-rearm catches 2 CQEs and loops back into DrainCqes */
    g_pollReturns[3] = 0;
    g_pollReturns[4] = 0;

    EXPECT_EQ(UBS_OK, poller.DrainCqes(events, 1));
    EXPECT_EQ(2u, g_handlerCount);
    EXPECT_EQ(3u, g_handlerCqeCount);
    EXPECT_EQ(2u, g_rearmCount);
}

TEST_F(UrmaPollerAggTest, Shared_DrainCqes_AdaptiveSpinCatchesDelayedCqeWithoutRearm)
{
    UrmaSetting::UBS_POLLER_SPIN_US = 500;
    UrmaSharedJfcAggPollerWithThread poller;
    poller.cqe_handler_ = HandleCqe;
    urma_jfc_t *events[1] = {&raw_jfc_[0]};
    g_pollReturns[0] = 1;
    g_pollReturns[1] = 0;
    g_pollReturns[2] = 0;
    g_pollReturns[3] = 2; /* caught inside spin window before RearmJfcs */
    g_pollReturns[4] = 0;

    EXPECT_EQ(UBS_OK, poller.DrainCqes(events, 1));
    EXPECT_EQ(2u, g_handlerCount);
    EXPECT_EQ(3u, g_handlerCqeCount);
    EXPECT_EQ(1u, g_rearmCount);
    EXPECT_GE(g_pollCountAtRearm, 5u);
}

/* ============ UrmaPollerTest: 轮询循环的故障态退出与 busy-poll 空转停机 ============ */

#include <atomic>

namespace {
std::atomic<int> g_aggWaitCalls{0};
std::atomic<int> g_aggWaitTimeoutCalls{0};
std::atomic<int> g_aggEmptyPollCalls{0};
std::atomic<int> g_aggCycleCalls{0};
int g_aggWaitErrno = EINVAL;
UrmaSharedJfcAggPollerWithThread *g_aggCyclePoller = nullptr;

static int AggMockWaitJfcNegative(urma_jfce_t *, uint32_t, int, urma_jfc_t *[])
{
    g_aggWaitCalls.fetch_add(1);
    errno = g_aggWaitErrno;
    return -1;
}

static int AggMockPollJfcEmpty(urma_jfc_t *, int, urma_cr_t *)
{
    g_aggEmptyPollCalls.fetch_add(1);
    return 0;
}

static void AggMockOnWaitTimeout()
{
    g_aggWaitTimeoutCalls.fetch_add(1);
}

static void AggMockOnPollCycleStopAfter3()
{
    if (g_aggCycleCalls.fetch_add(1) + 1 >= 3) {
        g_aggCyclePoller->stopping_.store(true); /* 第 3 个 64 轮周期边界收到停机请求 */
    }
}
} // namespace

class UrmaPollerTest : public testing::Test {
protected:
    void SetUp() override
    {
        savedApiLoaded_ = UrmaApi::LOADED;
        UrmaApi::LOADED = true;
        g_aggWaitCalls.store(0);
        g_aggWaitTimeoutCalls.store(0);
        g_aggEmptyPollCalls.store(0);
        g_aggCycleCalls.store(0);
        g_aggWaitErrno = EINVAL;
        g_aggCyclePoller = nullptr;
        g_handlerCount = 0;
        g_handlerCqeCount = 0;
        UrmaApi::urma_wait_jfc_ptr = AggMockWaitJfcNegative;
        UrmaApi::urma_ack_jfc_ptr = MockAckJfc;
        UrmaApi::urma_poll_jfc_ptr = AggMockPollJfcEmpty;
        UrmaApi::urma_delete_jfc_ptr = MockDeleteJfc;
        UrmaApi::urma_delete_jfce_ptr = MockDeleteJfce;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;

        device_ = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
        context_ = MakeRef<UrmaContext>(&raw_context_, device_, urma_eid_info_t{});
        context_->context_id_ = 7;
        raw_jfce_.fd = 91;
        jfce_ = MakeRef<UrmaJfce>(&raw_jfce_, context_);
        jfc1_ = MakeRef<UrmaJfc>(EVENT_POLLING, &raw_jfc_[0], &raw_jfce_, context_);
        jfc2_ = MakeRef<UrmaJfc>(EVENT_POLLING, &raw_jfc_[1], &raw_jfce_, context_);
    }

    void TearDown() override
    {
        jfc2_ = nullptr;
        jfc1_ = nullptr;
        jfce_ = nullptr;
        context_ = nullptr;
        device_ = nullptr;
        UrmaApi::urma_wait_jfc_ptr = nullptr;
        UrmaApi::urma_ack_jfc_ptr = nullptr;
        UrmaApi::urma_poll_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfc_ptr = nullptr;
        UrmaApi::urma_delete_jfce_ptr = nullptr;
        UrmaApi::urma_delete_context_ptr = nullptr;
        GlobalMockObject::verify();
        UrmaApi::LOADED = savedApiLoaded_;
    }

    urma_context_t raw_context_{};
    urma_jfce_t raw_jfce_{};
    urma_jfc_t raw_jfc_[2]{};
    UrmaDevicePtr device_{nullptr};
    UrmaContextPtr context_{nullptr};
    UrmaJfcePtr jfce_{nullptr};
    UrmaJfcPtr jfc1_{nullptr};
    UrmaJfcPtr jfc2_{nullptr};
    bool savedApiLoaded_{false};
};

TEST_F(UrmaPollerTest, PersistentNegativePollEntersFaultStateWithoutTightLoop)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.jfce_ = jfce_;
    poller.jfc_vector_ = {jfc1_};
    poller.tick_hooks_.wait_timeout_ms = -1;
    poller.tick_hooks_.on_wait_timeout = AggMockOnWaitTimeout;
    g_aggWaitErrno = EINVAL; /* 不可恢复错误: 每次等待都持续返回负值 */

    poller.EventPoll();

    EXPECT_TRUE(poller.stopping_.load());       /* 硬错误: 进入故障停机态, 循环退出 */
    EXPECT_EQ(1, g_aggWaitCalls.load());       /* 首个负返回即退出, 不在循环内紧循环重试 */
    EXPECT_EQ(0, g_aggWaitTimeoutCalls.load()); /* 负返回不是超时, 不驱动超时钩子 */
    EXPECT_EQ(0u, g_handlerCount);
}

TEST_F(UrmaPollerTest, BusyPollHandlesEmptyPollAndStops)
{
    UrmaSharedJfcAggPollerWithThread poller;
    poller.jfc_vector_ = {jfc1_, jfc2_};
    poller.cqe_handler_ = HandleCqe;
    poller.tick_hooks_.on_poll_cycle = AggMockOnPollCycleStopAfter3;
    g_aggCyclePoller = &poller;

    poller.BusyPoll();

    EXPECT_TRUE(poller.stopping_.load());
    EXPECT_EQ(3, g_aggCycleCalls.load());
    EXPECT_EQ(0u, g_handlerCount); /* 全程 0 CQE: handler 从未被调用 */
    /* 钩子每 64 轮触发一次, 第 3 次触发 (第 129 轮) 置停机: 至少 129 轮 × 2 个 jfc 次空轮询 */
    EXPECT_GE(g_aggEmptyPollCalls.load(), 2 * (2 * 64 + 1));
}

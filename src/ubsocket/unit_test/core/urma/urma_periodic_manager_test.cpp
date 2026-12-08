/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <gtest/gtest.h>

#include "profiling/ubsocket_prof.h"
#include "tx_rx/urma_data_tx_ops.h"
#include "urma_socket.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

class TestUrmaPeriodicManager : public testing::Test {
protected:
    void SetUp() override
    {
        timeout_ms_ = UrmaSetting::UBS_TX_ACK_TIMEOUT_MS;
        UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = 1000;
        socket_->create_type_ = SOCK_CREATE_TYPE_CONNECT;
        socket_->State(SOCK_STAT_ESTABLISHED);
        socket_->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    }

    void TearDown() override
    {
        UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = timeout_ms_;
    }

    UrmaSocketPtr socket_{MakeRef<UrmaSocket>(100)};
    uint32_t timeout_ms_{0};
};

TEST_F(TestUrmaPeriodicManager, EarlyAckConsumesPrecount)
{
    EXPECT_EQ(URMA_SUCCESS, socket_->PostTrackedData([&] {
        EXPECT_EQ(1U, socket_->tx_ack_timer_.tx_inflight_count_.load());
        socket_->OnDataAck();
        return URMA_SUCCESS;
    }));
    EXPECT_EQ(0U, socket_->tx_ack_timer_.tx_inflight_count_.load());
    EXPECT_GT(socket_->tx_ack_timer_.tx_ack_time_.load(), 0U);
}

TEST_F(TestUrmaPeriodicManager, AcceptedSocketTimesOutWithoutRecordingBrokenConn)
{
    socket_->create_type_ = SOCK_CREATE_TYPE_ACCEPT;
    socket_->SetPeerAddrId(11);
    socket_->SetConnId(22);
    auto &timer = socket_->tx_ack_timer_;
    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    ASSERT_EQ(1U, timer.tx_inflight_count_.load());
    socket_->OnDataAck();
    EXPECT_EQ(0U, timer.tx_inflight_count_.load());

    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    const auto expired = ubsocket_get_timeNs() - 2 * UBSOCKET_MS_TO_NS;
    timer.tx_last_time_.store(expired);
    timer.tx_ack_time_.store(expired);
    timer.tx_timer_added_.store(true);
    socket_->IncreaseRef();

    PeriodicManager manager;
    manager.timeout_ms_ = 1;
    UrmaSocket *active = socket_.Get();
    EXPECT_EQ(nullptr, manager.Scan(active));
    EXPECT_EQ(nullptr, active);
    EXPECT_EQ(SOCK_STAT_BROKEN, socket_->State());

    auto &backend = UrmaBackend::Instance();
    EXPECT_EQ(0U, backend.TakeBrokenConnId(socket_->GetPeerAddrId()));
    backend.EraseBrokenConn(socket_->GetPeerAddrId());
}

TEST_F(TestUrmaPeriodicManager, FailedPostRollsBackWithoutAckProgress)
{
    auto &timer = socket_->tx_ack_timer_;
    EXPECT_EQ(URMA_FAIL, socket_->PostTrackedData([&] {
        EXPECT_EQ(1U, timer.tx_inflight_count_.load());
        timer.tx_last_time_.store(1);
        return URMA_FAIL;
    }));
    EXPECT_EQ(0U, timer.tx_inflight_count_.load());
    EXPECT_EQ(1U, timer.tx_last_time_.load());
    EXPECT_EQ(0U, timer.tx_ack_time_.load());
}

TEST_F(TestUrmaPeriodicManager, StopClearsRegistration)
{
    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    auto &manager = PeriodicManager::Instance();
    ASSERT_EQ(UBS_OK, manager.Start(1000));
    socket_->RecordLastTxTime();
    EXPECT_TRUE(socket_->tx_ack_timer_.tx_timer_added_.load());
    manager.Stop();
    EXPECT_FALSE(socket_->tx_ack_timer_.tx_timer_added_.load());
    EXPECT_EQ(nullptr, socket_->tx_ack_timer_.next_for_tx_timer_);
}

TEST_F(TestUrmaPeriodicManager, NewBatchBeforeUnlinkStartsFreshTimer)
{
    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    auto &timer = socket_->tx_ack_timer_;
    timer.tx_timer_added_.store(true);
    socket_->IncreaseRef();
    socket_->OnDataAck();
    const auto expired = ubsocket_get_timeNs() - 2 * UBSOCKET_MS_TO_NS;
    timer.tx_last_time_.store(expired);
    timer.tx_ack_time_.store(expired);

    PeriodicManager manager;
    manager.timeout_ms_ = 1;
    UrmaSocket *active = socket_.Get();
    EXPECT_EQ(URMA_SUCCESS, socket_->PostTrackedData([&] {
        EXPECT_EQ(0U, timer.tx_last_time_.load());
        EXPECT_EQ(socket_.Get(), manager.Scan(active));
        return URMA_SUCCESS;
    }));
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, socket_->State());
    socket_->OnDataAck();
    EXPECT_EQ(nullptr, manager.Scan(active));
    EXPECT_FALSE(timer.tx_timer_added_.load());

    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    ASSERT_EQ(UBS_OK, manager.Start(20));
    manager.Register(*socket_.Get());
    EXPECT_TRUE(timer.tx_timer_added_.load());
    manager.Stop();
}

TEST_F(TestUrmaPeriodicManager, ExpiredConnectionBreaksAndLeavesFollowingNode)
{
    ASSERT_EQ(URMA_SUCCESS, socket_->PostTrackedData([] { return URMA_SUCCESS; }));
    socket_->tx_ack_timer_.tx_ack_time_.store(1);
    socket_->tx_ack_timer_.tx_timer_added_ = true;
    socket_->IncreaseRef();
    PeriodicManager manager;
    manager.timeout_ms_ = 1000;
    UrmaSocket *active = socket_.Get();
    EXPECT_EQ(socket_.Get(), manager.Scan(active));

    socket_->RecordLastTxTime();
    EXPECT_EQ(socket_.Get(), manager.Scan(active));

    auto pending = MakeRef<UrmaSocket>(101);
    pending->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    pending->tx_ack_timer_.tx_inflight_count_.store(1);
    pending->tx_ack_timer_.tx_timer_added_ = true;
    pending->IncreaseRef();
    socket_->tx_ack_timer_.next_for_tx_timer_ = pending.Get();

    manager.timeout_ms_ = 1;
    socket_->tx_ack_timer_.tx_last_time_.store(ubsocket_get_timeNs() - 2 * UBSOCKET_MS_TO_NS);
    EXPECT_EQ(pending.Get(), manager.Scan(active));
    EXPECT_EQ(pending.Get(), active);
    EXPECT_EQ(SOCK_STAT_BROKEN, socket_->State());
    EXPECT_FALSE(socket_->IsClosed());
    EXPECT_FALSE(socket_->tx_ack_timer_.tx_timer_added_.load());
    EXPECT_EQ(1U, socket_->tx_ack_timer_.tx_inflight_count_.load());

    char payload = 0;
    const iovec iov{&payload, sizeof(payload)};
    UrmaTxOps tx(socket_->Fd());
    EXPECT_EQ(-1, tx.WriteV(RefStaticCast<Socket>(socket_), &iov, 1, 0));
    EXPECT_EQ(EPIPE, errno);

    socket_->OnDataAck();
    EXPECT_EQ(0U, socket_->tx_ack_timer_.tx_inflight_count_.load());
    EXPECT_EQ(SOCK_STAT_BROKEN, socket_->State());
    pending->tx_ack_timer_.tx_inflight_count_.store(0);
    EXPECT_EQ(nullptr, manager.Scan(active));
    EXPECT_EQ(nullptr, active);
}

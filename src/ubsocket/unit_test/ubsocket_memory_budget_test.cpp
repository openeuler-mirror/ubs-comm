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

#include "common/ubsocket_memory_budget.h"

#include <gtest/gtest.h>
#include <atomic>
#include <mockcpp/mockcpp.hpp>
#include <thread>
#include <vector>

using namespace ock::ubs;
namespace {
constexpr uint64_t BLOCK_BYTES = 65664;
constexpr uint64_t PAYLOAD_BYTES = 8192;
constexpr unsigned WORKERS = 4;
constexpr unsigned ITERATIONS = 200;

class MemoryBudgetTest : public ::testing::Test {
protected:
    void TearDown() override
    {
        GlobalMockObject::verify();
    }
};

TEST_F(MemoryBudgetTest, TryChargeTx_Oversize_IsPermanentAndDoesNotCreateWaiter)
{
    auto b = MemoryBudget::Create(BLOCK_BYTES, BLOCK_BYTES);
    EXPECT_EQ(b->TryChargeTx(BLOCK_BYTES + 1), MemoryAdmission::OVERSIZE);
    EXPECT_FALSE(b->tx_waiting_.load());
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
    EXPECT_EQ(b->CheckRxAdmission(BLOCK_BYTES + 1), MemoryAdmission::OVERSIZE);
}

TEST_F(MemoryBudgetTest, TryChargeTx_ZeroLimitAndOverflow_PreservesQuota)
{
    auto b = MemoryBudget::Create(0, 0);
    EXPECT_EQ(b->TryChargeTx(0), MemoryAdmission::OVERSIZE);
    ASSERT_EQ(b->TryChargeTx(UINT64_MAX), MemoryAdmission::ACCEPTED);
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::WAIT);
    EXPECT_EQ(b->tx_pinned_bytes_.load(), UINT64_MAX);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(0, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(1, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::ACCEPTED);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(UINT64_MAX, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
}

TEST_F(MemoryBudgetTest, UnchargeTx_SmallLimit_ClampsWatermarkToLimit)
{
    auto b = MemoryBudget::Create(BLOCK_BYTES, 0);
    ASSERT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::ACCEPTED);
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::WAIT);
    EXPECT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::WAIT);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES - 1, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_TRUE(b->tx_waiting_.load());
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(1, notify_writable));
        EXPECT_TRUE(notify_writable);
    }
    EXPECT_FALSE(b->tx_waiting_.load());
    EXPECT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::ACCEPTED);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
}

TEST_F(MemoryBudgetTest, UnchargeTx_WatermarkBoundaryAndRearm_NotifiesOnlyWaitingWriter)
{
    constexpr uint64_t watermark = 512ULL * 1024;
    constexpr uint64_t limit = 16ULL * 1024 * 1024;
    auto b = MemoryBudget::Create(limit, 0);
    ASSERT_EQ(b->TryChargeTx(limit), MemoryAdmission::ACCEPTED);
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::WAIT);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(watermark - 1, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_TRUE(b->tx_waiting_.load());
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(1, notify_writable));
        EXPECT_TRUE(notify_writable);
    }
    EXPECT_FALSE(b->tx_waiting_.load());
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(1, notify_writable));
        EXPECT_FALSE(notify_writable);
    } // No waiter, even above the watermark.
    // A larger request can still fail after a notification. Later releases must notify again.
    EXPECT_EQ(b->TryChargeTx(2 * watermark), MemoryAdmission::WAIT);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(1, notify_writable));
        EXPECT_TRUE(notify_writable);
    } // Already above watermark: no new threshold crossing needed.
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(limit - watermark - 2, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
}

TEST_F(MemoryBudgetTest, ConcurrentTxAcquisitionAndRelease_NoOverLimitOrLostQuota)
{
    auto b = MemoryBudget::Create(2 * BLOCK_BYTES, 0);
    std::atomic<bool> start{false};
    std::atomic<unsigned> owners{0}, errors{0}, accepted{0};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < WORKERS; ++i) {
        threads.emplace_back([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            for (unsigned j = 0; j < ITERATIONS; ++j) {
                const auto result = b->TryChargeTx(BLOCK_BYTES);
                if (result == MemoryAdmission::ACCEPTED) {
                    ++accepted;
                    if (owners.fetch_add(1) >= 2 || b->tx_pinned_bytes_.load() > 2 * BLOCK_BYTES) {
                        ++errors;
                    }
                    std::this_thread::yield();
                    owners.fetch_sub(1);
                    bool notify_writable = false;
                    if (!b->UnchargeTx(BLOCK_BYTES, notify_writable)) {
                        ++errors;
                    }
                } else if (result != MemoryAdmission::WAIT) {
                    ++errors;
                }
            }
        });
    }
    start.store(true);
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_GT(accepted.load(), 0u);
    EXPECT_EQ(errors.load(), 0u);
    EXPECT_EQ(owners.load(), 0u);
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
    EXPECT_FALSE(b->tx_waiting_.load());
}

TEST_F(MemoryBudgetTest, ConcurrentTxReleases_WakeRegisteredWriterOnce)
{
    auto b = MemoryBudget::Create(WORKERS * BLOCK_BYTES, 0);
    ASSERT_EQ(b->TryChargeTx(WORKERS * BLOCK_BYTES), MemoryAdmission::ACCEPTED);
    ASSERT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::WAIT);
    std::atomic<bool> start{false};
    std::atomic<unsigned> notifications{0};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < WORKERS; ++i) {
        threads.emplace_back([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            bool notify_writable = false;
            EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES, notify_writable));
            if (notify_writable) {
                ++notifications;
            }
        });
    }
    start.store(true);
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_EQ(notifications.load(), 1u);
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
    EXPECT_FALSE(b->tx_waiting_.load());
}

TEST_F(MemoryBudgetTest, TxWaitRegistrationRacingLastRelease_AcceptsOrGetsWakeup)
{
    for (unsigned i = 0; i < ITERATIONS; ++i) {
        auto b = MemoryBudget::Create(BLOCK_BYTES, 0);
        ASSERT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::ACCEPTED);
        std::atomic<bool> start{false};
        MemoryAdmission result = MemoryAdmission::WAIT;
        bool notified = false;
        std::thread writer([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            result = b->TryChargeTx(BLOCK_BYTES);
        });
        std::thread releaser([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES, notified));
        });
        start.store(true);
        writer.join();
        releaser.join();
        // With no subsequent release, a WAIT result must have a matching notification.
        ASSERT_TRUE(result == MemoryAdmission::ACCEPTED || (result == MemoryAdmission::WAIT && notified));
        if (result == MemoryAdmission::ACCEPTED) {
            bool notify_writable = false;
            EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES, notify_writable));
        }
        EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
        EXPECT_FALSE(b->tx_waiting_.load());
    }
}

TEST_F(MemoryBudgetTest, RxAdmission_PayloadBoundaryAndActualRounding_WaitsWithoutReservation)
{
    auto b = MemoryBudget::Create(0, PAYLOAD_BYTES);
    EXPECT_EQ(b->CheckRxAdmission(0), MemoryAdmission::OVERSIZE);
    EXPECT_EQ(b->CheckRxAdmission(PAYLOAD_BYTES + 1), MemoryAdmission::OVERSIZE);
    {
        const auto guard = b->CheckRxAdmission(PAYLOAD_BYTES);
        ASSERT_EQ(guard, MemoryAdmission::ACCEPTED);
        EXPECT_EQ(b->RxLiveBytes(), 0u);
        const auto busy = b->CheckRxAdmission(1);
        EXPECT_EQ(busy, MemoryAdmission::ACCEPTED);
        ASSERT_TRUE(b->ChargeRx(BLOCK_BYTES)); // Actual allocation may cross the limit.
    }
    EXPECT_EQ(b->RxLiveBytes(), BLOCK_BYTES);
    EXPECT_EQ(b->CheckRxAdmission(1), MemoryAdmission::WAIT);
    ASSERT_TRUE(b->UnchargeRx(BLOCK_BYTES - PAYLOAD_BYTES + 1));
    EXPECT_EQ(b->CheckRxAdmission(2), MemoryAdmission::WAIT);
    {
        const auto guard = b->CheckRxAdmission(1);
        EXPECT_EQ(guard, MemoryAdmission::ACCEPTED); // Exact remaining payload room.
    }
    ASSERT_TRUE(b->UnchargeRx(PAYLOAD_BYTES - 1));
    EXPECT_EQ(b->RxLiveBytes(), 0u);
}

TEST_F(MemoryBudgetTest, RxAdmission_ZeroLimit_PreservesOutstandingCost)
{
    auto b = MemoryBudget::Create(0, 0);
    {
        const auto guard = b->CheckRxAdmission(BLOCK_BYTES);
        ASSERT_EQ(guard, MemoryAdmission::ACCEPTED);
        ASSERT_TRUE(b->ChargeRx(2 * BLOCK_BYTES));
        EXPECT_EQ(b->CheckRxAdmission(1), MemoryAdmission::ACCEPTED);
        ASSERT_TRUE(b->UnchargeRx(BLOCK_BYTES)); // Return only the released portion.
    }
    EXPECT_EQ(b->CheckRxAdmission(1), MemoryAdmission::ACCEPTED);
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::ACCEPTED);
    EXPECT_EQ(b->RxLiveBytes(), BLOCK_BYTES);
    ASSERT_TRUE(b->UnchargeRx(BLOCK_BYTES));
    EXPECT_EQ(b->RxLiveBytes(), 0u);
}

TEST_F(MemoryBudgetTest, RxAccounting_OverflowAndUnderflow_LeaveCounterUnchanged)
{
    auto b = MemoryBudget::Create(0, 0);
    const auto guard = b->CheckRxAdmission(1);
    ASSERT_EQ(guard, MemoryAdmission::ACCEPTED);
    EXPECT_FALSE(b->UnchargeRx(1));
    ASSERT_TRUE(b->ChargeRx(UINT64_MAX));
    EXPECT_FALSE(b->ChargeRx(1));
    EXPECT_EQ(b->RxLiveBytes(), UINT64_MAX);
    ASSERT_TRUE(b->UnchargeRx(UINT64_MAX));
    EXPECT_FALSE(b->UnchargeRx(1));
    EXPECT_EQ(b->RxLiveBytes(), 0u);
}

TEST_F(MemoryBudgetTest, ReleaseRxCharge_MixedSizes_UsesOriginalBudgetAndMarker)
{
    auto b = MemoryBudget::Create(0, PAYLOAD_BYTES);
    auto next = MemoryBudget::Create(0, PAYLOAD_BYTES);
    umq_buf_t small{}, large{};
    small.buf_size = 4224;
    large.buf_size = BLOCK_BYTES;
    small.rsvd1 = 2; // Preserve another reserved bit.
    {
        const auto guard = b->CheckRxAdmission(PAYLOAD_BYTES);
        ASSERT_EQ(guard, MemoryAdmission::ACCEPTED);
        ASSERT_TRUE(b->ChargeRx(small.buf_size));
        MarkRxCharged(&small); // READ targets can be small; size is not the classifier.
    }
    ReleaseRxCharge(nullptr, &large); // Large but uncharged: not a READ charge.
    ReleaseRxCharge(b, &small);
    ReleaseRxCharge(b, &small); // Serial repeated accounting, not repeated free.
    EXPECT_EQ(static_cast<unsigned>(small.rsvd1), 2u);
    EXPECT_EQ(b->RxLiveBytes(), 0u);
    EXPECT_EQ(next->RxLiveBytes(), 0u);
}

TEST_F(MemoryBudgetTest, SingleRxAdderAndConcurrentReleases_NoLostUpdates)
{
    auto b = MemoryBudget::Create(0, 0);
    ASSERT_TRUE(b->ChargeRx(WORKERS * ITERATIONS * BLOCK_BYTES));
    std::atomic<bool> start{false};
    std::atomic<unsigned> errors{0};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < WORKERS; ++i) {
        threads.emplace_back([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            for (unsigned j = 0; j < ITERATIONS; ++j) {
                if (!b->UnchargeRx(BLOCK_BYTES)) {
                    ++errors;
                }
                std::this_thread::yield();
            }
        });
    }
    start.store(true);
    for (unsigned i = 0; i < ITERATIONS; ++i) {
        if (b->CheckRxAdmission(BLOCK_BYTES) != MemoryAdmission::ACCEPTED || !b->ChargeRx(BLOCK_BYTES)) {
            ++errors;
        }
        std::this_thread::yield();
    }
    for (auto &t : threads) {
        t.join();
    }
    EXPECT_EQ(errors.load(), 0u);
    EXPECT_EQ(b->RxLiveBytes(), ITERATIONS * BLOCK_BYTES);
    EXPECT_TRUE(b->UnchargeRx(b->RxLiveBytes()));
    EXPECT_EQ(b->RxLiveBytes(), 0u);
}

TEST_F(MemoryBudgetTest, UnchargeTx_OverRelease_PreservesBalanceAndWakesWriterWhenQuotaReturns)
{
    auto b = MemoryBudget::Create(BLOCK_BYTES, 0);
    ASSERT_EQ(b->TryChargeTx(BLOCK_BYTES), MemoryAdmission::ACCEPTED);
    {
        bool notify_writable = true;
        EXPECT_FALSE(b->UnchargeTx(BLOCK_BYTES + 1, notify_writable));
        EXPECT_FALSE(notify_writable);
    }
    EXPECT_EQ(b->tx_pinned_bytes_.load(), BLOCK_BYTES);
    ASSERT_EQ(b->TryChargeTx(1), MemoryAdmission::WAIT);
    EXPECT_EQ(b->TryChargeTx(1), MemoryAdmission::WAIT);
    EXPECT_EQ(b->CheckRxAdmission(1), MemoryAdmission::ACCEPTED);
    {
        bool notify_writable = true;
        EXPECT_TRUE(b->UnchargeTx(BLOCK_BYTES, notify_writable));
        EXPECT_TRUE(notify_writable);
    }
    EXPECT_EQ(b->tx_pinned_bytes_.load(), 0u);
    EXPECT_FALSE(b->tx_waiting_.load());
}
} // namespace

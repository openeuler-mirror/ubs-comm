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

#include <array>
#include <bitset>
#include <cerrno>
#include <cstring>
#include <thread>
#include <vector>

#include "core/urma/urma_socket.h"
#include "core/urma/urma_time_page.h"
#include "profiling/ubsocket_prof.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
constexpr int TEST_FD = 120;

class TimePageTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        std::memset(buf_, 0, sizeof(buf_));
        page_.enabled_ = true;
        page_.base_ = reinterpret_cast<uintptr_t>(buf_);
    }

    alignas(4096) unsigned char buf_[UrmaTimePage::kPageSize];
    UrmaTimePage page_; /* page_ member stays null: destructor does not munmap the stack buffer */
};
} // namespace

TEST_F(TimePageTest, AllocUniqueWithinRangeAndExhausts)
{
    std::bitset<UrmaTimePage::kSlotCount> seen;
    for (uint32_t i = 0; i < UrmaTimePage::kDataSlotCount; ++i) {
        const int slot = page_.AllocSlot();
        ASSERT_GE(slot, static_cast<int>(UrmaTimePage::kFirstDataSlot));
        ASSERT_LT(slot, static_cast<int>(UrmaTimePage::kSlotCount));
        ASSERT_FALSE(seen.test(static_cast<size_t>(slot))) << "slot allocated twice: " << slot;
        seen.set(static_cast<size_t>(slot));
    }
    EXPECT_EQ(-1, page_.AllocSlot());
}

TEST_F(TimePageTest, ConcurrentAllocIsUniqueAndExhausts)
{
    constexpr uint32_t kThreads = 8;
    std::array<std::vector<int>, kThreads> results;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        workers.emplace_back([this, &results, t] {
            for (;;) {
                const int slot = page_.AllocSlot();
                if (slot < 0) {
                    return;
                }
                results[t].push_back(slot);
            }
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }

    std::bitset<UrmaTimePage::kSlotCount> seen;
    size_t total = 0;
    for (const auto &perThread : results) {
        for (const int slot : perThread) {
            ASSERT_GE(slot, static_cast<int>(UrmaTimePage::kFirstDataSlot));
            ASSERT_LT(slot, static_cast<int>(UrmaTimePage::kSlotCount));
            ASSERT_FALSE(seen.test(static_cast<size_t>(slot))) << "duplicate slot under contention: " << slot;
            seen.set(static_cast<size_t>(slot));
            ++total;
        }
    }
    EXPECT_EQ(UrmaTimePage::kDataSlotCount, total);
    EXPECT_EQ(-1, page_.AllocSlot());
}

TEST_F(TimePageTest, FreeSlotAllowsReuseAndReservedSlotNeverAllocated)
{
    page_.FreeSlot(UrmaTimePage::kTimeSlotIndex); /* reserved, no-op */
    page_.FreeSlot(UrmaTimePage::kSlotCount);     /* out of range, no-op */
    EXPECT_EQ(static_cast<int>(UrmaTimePage::kFirstDataSlot), page_.AllocSlot());
    page_.FreeSlot(static_cast<uint32_t>(UrmaTimePage::kFirstDataSlot));
    EXPECT_EQ(static_cast<int>(UrmaTimePage::kFirstDataSlot), page_.AllocSlot());
}

TEST_F(TimePageTest, OnPollCycleWritesClockSlot)
{
    page_.OnPollCycle();
    EXPECT_GT(
        __atomic_load_n(reinterpret_cast<uint64_t *>(page_.SlotAddr(UrmaTimePage::kTimeSlotIndex)), __ATOMIC_ACQUIRE),
        0U);
}

TEST_F(TimePageTest, OnPollCycleDisabledDoesNotWrite)
{
    page_.enabled_ = false;
    page_.OnPollCycle();
    EXPECT_EQ(0U, __atomic_load_n(reinterpret_cast<uint64_t *>(page_.SlotAddr(UrmaTimePage::kTimeSlotIndex)),
                                  __ATOMIC_ACQUIRE));
}

TEST_F(TimePageTest, ComputePeerTimeStalenessNeverNegative)
{
    UrmaSocket sock(TEST_FD);
    sock.time_offset_ns_ = 0;
    const uint64_t now = ubsocket_get_timeNs();
    EXPECT_LT(sock.ComputePeerTimeStaleness(now), 1000000ULL);

    /* A peer value ahead of the mapped local clock must clamp to zero. */
    EXPECT_EQ(0U, sock.ComputePeerTimeStaleness(now + 10ULL * 1000 * 1000 * 1000));

    /* A stale peer value must produce a positive staleness. */
    EXPECT_GT(sock.ComputePeerTimeStaleness(now > 1000000ULL ? now - 1000000ULL : 0ULL), 0U);
}

TEST_F(TimePageTest, ReadPeerTimeUnsupportedWhenFeatureDisabled)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_EQ(-ENOTSUP, sock.ReadPeerTime());
}

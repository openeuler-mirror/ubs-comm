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

#include "urma_inter_buf_pool.h"

#include <atomic>
#include <cstdint>
#include <thread>

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include "urma_io_buf_pool.h"
#include "urma_setting.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
constexpr uint32_t TEST_PAGE_SIZE_KB = 2; /* 2 KiB, matches the default UBS_CONN_BUF_PAGE_SIZE */
constexpr uint32_t TEST_TOTAL_PAGES = (1U << 20) / (TEST_PAGE_SIZE_KB * SIZE_1K); /* exactly 1 MiB */
constexpr uint32_t TEST_SEND_LIMIT = TEST_TOTAL_PAGES / 4;

alignas(4096) uint8_t g_arena[1U << 20];

void *MockDirectAllocate(size_t)
{
    return g_arena;
}

void MockDirectRelease(void *) {}

/* The static allocator's thread cache is thread-local. Run all Acquire/Free work in a fresh
 * worker thread so each test binds a fresh cache and every test starts with an empty cache. */
template <typename F>
void RunInWorker(F &&body)
{
    std::thread t(std::forward<F>(body));
    t.join();
}
} // namespace

class IntermediateBufPoolTest : public testing::Test {
protected:
    void SetUp() override
    {
        MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
        MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
        io_pool_ = MakeRef<UrmaIoBufferPool>();
        EXPECT_NE(nullptr, io_pool_.Get());
        io_pool_->options_.block_size_mb = 1;
        pool_ = MakeRef<IntermediateBufPool>();
        ASSERT_NE(nullptr, pool_.Get());
        ASSERT_EQ(UBS_OK, pool_->Init(TEST_PAGE_SIZE_KB, TEST_TOTAL_PAGES, io_pool_));
    }

    void TearDown() override
    {
        if (pool_ != nullptr) {
            pool_->UnInit();
        }
        io_pool_ = nullptr;
        pool_ = nullptr;
        GlobalMockObject::verify();
    }

    UrmaIoBufferPoolPtr io_pool_;
    IntermediateBufPoolPtr pool_;
};

TEST_F(IntermediateBufPoolTest, InitInitializesSendQuota)
{
    EXPECT_EQ(TEST_TOTAL_PAGES, pool_->GetBufCount());
    EXPECT_EQ(TEST_SEND_LIMIT, pool_->GetSendLimit());
    EXPECT_EQ(0U, pool_->GetSendInUse());
    EXPECT_TRUE(pool_->SendQuotaAvailable());
}

TEST_F(IntermediateBufPoolTest, SendAllocationStopsAtQuarter)
{
    uint32_t allocated = 0;
    bool overLimitSucceeded = false;
    RunInWorker([&]() {
        for (; allocated < TEST_SEND_LIMIT; ++allocated) {
            uint32_t index = 0;
            void *page = nullptr;
            if (!pool_->AllocateBuf(BufDirection::SEND, index, page)) {
                break;
            }
        }
        uint32_t index = 0;
        void *page = nullptr;
        overLimitSucceeded = pool_->AllocateBuf(BufDirection::SEND, index, page);
    });
    EXPECT_EQ(TEST_SEND_LIMIT, allocated);
    EXPECT_FALSE(overLimitSucceeded);
    EXPECT_EQ(TEST_SEND_LIMIT, pool_->GetSendInUse());
    EXPECT_FALSE(pool_->SendQuotaAvailable());
}

TEST_F(IntermediateBufPoolTest, RecvAllocationIgnoresSendQuota)
{
    bool filled = false;
    bool recvOk = false;
    RunInWorker([&]() {
        filled = true;
        for (uint32_t i = 0; i < TEST_SEND_LIMIT; ++i) {
            uint32_t index = 0;
            void *page = nullptr;
            if (!pool_->AllocateBuf(BufDirection::SEND, index, page)) {
                filled = false;
                return;
            }
        }
        uint32_t index = 0;
        void *page = nullptr;
        recvOk = pool_->AllocateBuf(BufDirection::RECV, index, page);
    });
    EXPECT_TRUE(filled);
    EXPECT_TRUE(recvOk);
    EXPECT_EQ(TEST_SEND_LIMIT, pool_->GetSendInUse());
}

TEST_F(IntermediateBufPoolTest, FreeSendReplenishesQuota)
{
    bool allOk = false;
    RunInWorker([&]() {
        uint32_t firstIndex = 0;
        void *firstPage = nullptr;
        if (!pool_->AllocateBuf(BufDirection::SEND, firstIndex, firstPage)) {
            return;
        }
        for (uint32_t i = 1; i < TEST_SEND_LIMIT; ++i) {
            uint32_t index = 0;
            void *page = nullptr;
            if (!pool_->AllocateBuf(BufDirection::SEND, index, page)) {
                return;
            }
        }
        if (pool_->SendQuotaAvailable()) {
            return;
        }
        pool_->FreeBuf(BufDirection::SEND, firstIndex);
        if (pool_->GetSendInUse() != TEST_SEND_LIMIT - 1 || !pool_->SendQuotaAvailable()) {
            return;
        }
        uint32_t index = 0;
        void *page = nullptr;
        allOk = pool_->AllocateBuf(BufDirection::SEND, index, page) && pool_->GetSendInUse() == TEST_SEND_LIMIT;
    });
    EXPECT_TRUE(allOk);
}

TEST_F(IntermediateBufPoolTest, FreeRecvDoesNotChangeSendQuota)
{
    bool ok = false;
    RunInWorker([&]() {
        uint32_t sendIndex = 0;
        void *sendPage = nullptr;
        uint32_t recvIndex = 0;
        void *recvPage = nullptr;
        if (!pool_->AllocateBuf(BufDirection::SEND, sendIndex, sendPage) ||
            !pool_->AllocateBuf(BufDirection::RECV, recvIndex, recvPage)) {
            return;
        }
        if (pool_->GetSendInUse() != 1U) {
            return;
        }
        pool_->FreeBuf(BufDirection::RECV, recvIndex);
        ok = pool_->GetSendInUse() == 1U;
    });
    EXPECT_TRUE(ok);
}

TEST_F(IntermediateBufPoolTest, FreeSendByAddrReplenishesQuota)
{
    bool ok = false;
    RunInWorker([&]() {
        uint32_t index = 0;
        void *page = nullptr;
        if (!pool_->AllocateBuf(BufDirection::SEND, index, page) || pool_->GetSendInUse() != 1U) {
            return;
        }
        if (!pool_->FreeBufByAddr(BufDirection::SEND, page) || pool_->GetSendInUse() != 0U) {
            return;
        }
        uint32_t nextIndex = 0;
        void *nextPage = nullptr;
        ok = pool_->AllocateBuf(BufDirection::SEND, nextIndex, nextPage) && pool_->GetSendInUse() == 1U;
    });
    EXPECT_TRUE(ok);
}

TEST_F(IntermediateBufPoolTest, AllocateBufsStopsAtSendQuota)
{
    bool ok = false;
    RunInWorker([&]() {
        uint32_t indices[TEST_SEND_LIMIT]{};
        void *pages[TEST_SEND_LIMIT]{};
        if (pool_->AllocateBufs(BufDirection::SEND, indices, pages, TEST_SEND_LIMIT) != TEST_SEND_LIMIT) {
            return;
        }
        uint32_t moreIndices[4]{};
        void *morePages[4]{};
        if (pool_->AllocateBufs(BufDirection::SEND, moreIndices, morePages, 4) != 0U) {
            return;
        }
        pool_->FreeBuf(BufDirection::SEND, indices[0]);
        ok = pool_->AllocateBufs(BufDirection::SEND, moreIndices, morePages, 4) == 1U &&
             pool_->GetSendInUse() == TEST_SEND_LIMIT;
    });
    EXPECT_TRUE(ok);
}

TEST_F(IntermediateBufPoolTest, GrantPathRespectsSendQuota)
{
    bool ok = false;
    RunInWorker([&]() {
        uint32_t firstSendIndex = 0;
        void *firstSendPage = nullptr;
        if (!pool_->AllocateBuf(BufDirection::SEND, firstSendIndex, firstSendPage)) {
            return;
        }
        for (uint32_t i = 1; i < TEST_SEND_LIMIT; ++i) {
            uint32_t index = 0;
            void *page = nullptr;
            if (!pool_->AllocateBuf(BufDirection::SEND, index, page)) {
                return;
            }
        }
        if (pool_->SendQuotaAvailable()) {
            return;
        }

        /* Allocate the RX page before registering: HasWaiters gates all public acquires. */
        uint32_t recvIndex = 0;
        void *recvPage = nullptr;
        if (!pool_->AllocateBuf(BufDirection::RECV, recvIndex, recvPage)) {
            return;
        }

        std::atomic<uint32_t> sink{WAIT_QUEUE_SINK_EMPTY};
        WaitNode node;
        node.grant_sink = &sink;
        if (!pool_->RegisterWaiter(&node) || !pool_->HasWaiters()) {
            pool_->UnregisterWaiter(&node);
            return;
        }

        /* An RX free cannot grant while the SEND quota is full. */
        pool_->FreeBuf(BufDirection::RECV, recvIndex);
        if (sink.load(std::memory_order_acquire) != WAIT_QUEUE_SINK_EMPTY || !pool_->HasWaiters()) {
            pool_->UnregisterWaiter(&node);
            return;
        }

        /* A SEND free releases one quota slot and the grant consumes it again. */
        pool_->FreeBuf(BufDirection::SEND, firstSendIndex);
        ok = sink.load(std::memory_order_acquire) != WAIT_QUEUE_SINK_EMPTY && !pool_->HasWaiters() &&
             pool_->GetSendInUse() == TEST_SEND_LIMIT;
        pool_->UnregisterWaiter(&node);
    });
    EXPECT_TRUE(ok);
}

/* The conn-buf page index is stamped into 17-bit wire fields (data_offset/buffer_offset), so
 * Init must accept up to 2^17 pages and reject anything beyond that. */
TEST(IntermediateBufPoolLimit, RejectsAbove17BitAddressable)
{
    auto io = MakeRef<UrmaIoBufferPool>();
    ASSERT_NE(nullptr, io.Get());
    auto pool = MakeRef<IntermediateBufPool>();
    ASSERT_NE(nullptr, pool.Get());

    EXPECT_EQ(UBS_INVALID_PARAM, pool->Init(TEST_PAGE_SIZE_KB, (1U << 17) + 1U, io));
    pool->UnInit();
}

TEST(IntermediateBufPoolRecvPercent, PrefillDepthUsesConfiguredPercent)
{
    const uint32_t saved = UrmaSetting::UBS_CONN_BUF_RECV_PERCENT;
    UrmaSetting::UBS_CONN_BUF_RECV_PERCENT = 80;
    EXPECT_EQ(80U, CalcConnBufRxPageCount(100U));
    EXPECT_EQ(80U, CalcConnBufRxPrefillDepth(100U, 1000U));
    EXPECT_EQ(60U, CalcConnBufRxPrefillDepth(100U, 60U)); /* capped by jfr depth */
    UrmaSetting::UBS_CONN_BUF_RECV_PERCENT = 60;
    EXPECT_EQ(60U, CalcConnBufRxPageCount(100U));
    UrmaSetting::UBS_CONN_BUF_RECV_PERCENT = saved;
}

TEST(IntermediateBufPoolRecvPercent, SendLimitIsRemainderOfRecvPercent)
{
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    const uint32_t saved = UrmaSetting::UBS_CONN_BUF_RECV_PERCENT;
    UrmaSetting::UBS_CONN_BUF_RECV_PERCENT = 80;

    auto io = MakeRef<UrmaIoBufferPool>();
    ASSERT_NE(nullptr, io.Get());
    io->options_.block_size_mb = 1;
    auto pool = MakeRef<IntermediateBufPool>();
    ASSERT_NE(nullptr, pool.Get());
    ASSERT_EQ(UBS_OK, pool->Init(TEST_PAGE_SIZE_KB, TEST_TOTAL_PAGES, io));
    EXPECT_EQ(TEST_TOTAL_PAGES - TEST_TOTAL_PAGES * 80U / 100U, pool->GetSendLimit());
    pool->UnInit();

    UrmaSetting::UBS_CONN_BUF_RECV_PERCENT = saved;
    GlobalMockObject::verify();
}

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "common/ubsocket_spsc_ring_queue.h"

using namespace ock::ubs;

namespace {

TEST(SPSCRingQueueTest, PowerOfTwoCapacityConstructs)
{
    SPSCRingQueue<int> queue(8);
    EXPECT_TRUE(queue.Empty());
    EXPECT_EQ(queue.Size(), 0u);
}

TEST(SPSCRingQueueTest, NonPowerOfTwoCapacityThrows)
{
    EXPECT_THROW(SPSCRingQueue<int> queue(3), std::invalid_argument);
    EXPECT_THROW(SPSCRingQueue<int> queue(6), std::invalid_argument);
    EXPECT_THROW(SPSCRingQueue<int> queue(100), std::invalid_argument);
}

/* 回归: capacity == 0 时 mask_ 计算下溢为 UINT64_MAX, 原校验 (0 & UINT64_MAX) != 0 不生效 */
TEST(SPSCRingQueueTest, ZeroCapacityThrows)
{
    EXPECT_THROW(SPSCRingQueue<int> queue(0), std::invalid_argument);
}

TEST(SPSCRingQueueTest, PushPopRoundTrip)
{
    SPSCRingQueue<int> queue(4);
    EXPECT_TRUE(queue.Push(10));
    EXPECT_TRUE(queue.Push(20));
    EXPECT_EQ(queue.Size(), 2u);

    int item = 0;
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 10);
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 20);
    EXPECT_TRUE(queue.Empty());
    EXPECT_FALSE(queue.Pop(item));
}

TEST(SPSCRingQueueTest, PushRvalueAndWrapAround)
{
    SPSCRingQueue<int> queue(2);
    EXPECT_TRUE(queue.Push(1));
    EXPECT_TRUE(queue.Push(2));
    EXPECT_FALSE(queue.Push(3)); /* full */

    int item = 0;
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 1);
    EXPECT_TRUE(queue.Push(3)); /* slot freed, wrap mask works */
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 2);
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 3);
}

TEST(SPSCRingQueueTest, MultiPushMultiPop)
{
    SPSCRingQueue<int> queue(4);
    std::vector<int> src = {1, 2, 3, 4, 5};
    EXPECT_EQ(queue.MultiPush(src.begin(), src.end()), 4u); /* only 4 slots */

    std::vector<int> out;
    out.resize(4);
    EXPECT_EQ(queue.MultiPop(out.begin(), 4), 4u);
    EXPECT_EQ(out, (std::vector<int>{1, 2, 3, 4}));
}

} // namespace

/* 最小合法容量: 2^0 = 1, mask_ = 0, Push/Pop 仍须工作 */
TEST(SPSCRingQueueTest, MinCapacityOneWorks)
{
    SPSCRingQueue<int> queue(1);
    EXPECT_TRUE(queue.Push(42));
    EXPECT_FALSE(queue.Push(43)); /* full */
    int item = 0;
    EXPECT_TRUE(queue.Pop(item));
    EXPECT_EQ(item, 42);
    EXPECT_TRUE(queue.Empty());
}

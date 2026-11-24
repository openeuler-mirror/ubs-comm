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

#include "common/ubsocket_lock.h"
#include "common/ubsocket_ring_buffer.h"

using namespace ock::ubs;

class UbsocketRingBufferTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LockRegistry::RegisterDefaultOps();
    }
};

TEST_F(UbsocketRingBufferTest, NotInitializedOpsReturnFalse)
{
    UbsocketRingBuffer<int> ring;
    int value = 0;
    EXPECT_EQ(0U, ring.Capacity());
    EXPECT_FALSE(ring.PushBack(1));
    EXPECT_FALSE(ring.PushFront(1));
    EXPECT_FALSE(ring.PopFront(value));
    EXPECT_FALSE(ring.GetFront(value));
    int items[1] = {0};
    EXPECT_FALSE(ring.PopFrontN(items, 1));
    EXPECT_FALSE(ring.IsFull());
    EXPECT_EQ(0U, ring.Size());
}

TEST_F(UbsocketRingBufferTest, InitializeInvalidAndRepeated)
{
    UbsocketRingBuffer<int> ring;
    EXPECT_EQ(-1, ring.Initialize(0));
    EXPECT_EQ(0, ring.Initialize(3));
    EXPECT_EQ(3U, ring.Capacity());
    /* second initialize keeps the first capacity */
    EXPECT_EQ(0, ring.Initialize(8));
    EXPECT_EQ(3U, ring.Capacity());
}

TEST_F(UbsocketRingBufferTest, PushBackPopFrontWrapAround)
{
    UbsocketRingBuffer<int> ring;
    ASSERT_EQ(0, ring.Initialize(2));
    EXPECT_TRUE(ring.PushBack(1));
    EXPECT_TRUE(ring.PushBack(2));
    EXPECT_TRUE(ring.IsFull());
    EXPECT_EQ(2U, ring.Size());
    EXPECT_FALSE(ring.PushBack(3));

    int value = 0;
    EXPECT_TRUE(ring.GetFront(value));
    EXPECT_EQ(1, value);
    EXPECT_TRUE(ring.PopFront(value));
    EXPECT_EQ(1, value);

    /* tail wraps to slot 0 */
    EXPECT_TRUE(ring.PushBack(3));
    EXPECT_EQ(2U, ring.Size());
    EXPECT_TRUE(ring.PopFront(value));
    EXPECT_EQ(2, value);
    EXPECT_TRUE(ring.PopFront(value));
    EXPECT_EQ(3, value);
    EXPECT_FALSE(ring.PopFront(value));
    EXPECT_FALSE(ring.GetFront(value));
}

TEST_F(UbsocketRingBufferTest, PushFrontAndPopFrontN)
{
    UbsocketRingBuffer<int> ring;
    ASSERT_EQ(0, ring.Initialize(3));
    EXPECT_TRUE(ring.PushBack(1));
    EXPECT_TRUE(ring.PushBack(2));
    EXPECT_TRUE(ring.PushFront(0));
    EXPECT_EQ(3U, ring.Size());

    int value = 0;
    EXPECT_TRUE(ring.GetFront(value));
    EXPECT_EQ(0, value);

    int items[3] = {0};
    EXPECT_TRUE(ring.PopFrontN(items, 3));
    EXPECT_EQ(0, items[0]);
    EXPECT_EQ(1, items[1]);
    EXPECT_EQ(2, items[2]);
    EXPECT_EQ(0U, ring.Size());

    /* not enough elements: fail without consuming */
    EXPECT_TRUE(ring.PushBack(3));
    EXPECT_FALSE(ring.PopFrontN(items, 2));
    EXPECT_EQ(1U, ring.Size());
    EXPECT_TRUE(ring.PopFrontN(items, 1));
    EXPECT_EQ(3, items[0]);
    EXPECT_EQ(0U, ring.Size());
}

TEST_F(UbsocketRingBufferTest, UnInitializeAndReInitialize)
{
    UbsocketRingBuffer<int> ring;
    ASSERT_EQ(0, ring.Initialize(2));
    EXPECT_TRUE(ring.PushBack(1));
    ring.UnInitialize();
    EXPECT_EQ(0U, ring.Size());
    EXPECT_FALSE(ring.PushBack(2));
    /* idempotent */
    ring.UnInitialize();

    ASSERT_EQ(0, ring.Initialize(2));
    int value = 0;
    EXPECT_TRUE(ring.PushBack(3));
    EXPECT_TRUE(ring.PopFront(value));
    EXPECT_EQ(3, value);
}

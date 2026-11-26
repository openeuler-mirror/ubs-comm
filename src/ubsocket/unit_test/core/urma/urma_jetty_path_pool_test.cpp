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
#include <atomic>
#include <thread>
#include <vector>

#include "urma_jetty_path_pool.h"

using namespace ock::ubs::urma;

namespace {
constexpr int32_t EXPECTED_LOCAL[URMA_MAX_PATH_NUM] = {6, 7, 15, 16, 6, 7, 15, 16};
constexpr int32_t EXPECTED_TARGET[URMA_MAX_PATH_NUM] = {6, 7, 15, 16, 15, 16, 6, 7};
constexpr uint8_t TEST_STATUS = 9;
constexpr uint32_t TEST_IP_A = 0x0a100001;
constexpr uint32_t TEST_IP_B = 0x0a100002;
constexpr uint32_t TEST_IP_EXPIRY = 0x0a100003;
constexpr uint32_t TEST_IP_INVALID = 0x0a100004;
constexpr uint32_t TEST_IP_CONCURRENT_A = 0x0a100005;
constexpr uint32_t TEST_IP_CONCURRENT_B = 0x0a100015;
} // namespace

TEST(UrmaJettyPathTopologyTest, ActiveIndex_MapsChipAndPort)
{
    EXPECT_EQ(6, UrmaJettyPathPool::ActiveIndex(1, 4));
    EXPECT_EQ(7, UrmaJettyPathPool::ActiveIndex(1, 5));
    EXPECT_EQ(15, UrmaJettyPathPool::ActiveIndex(2, 4));
    EXPECT_EQ(16, UrmaJettyPathPool::ActiveIndex(2, 5));
}

TEST(UrmaJettyPathTopologyTest, PathIndices_FixedEightLinks)
{
    for (uint32_t i = 0; i < URMA_MAX_PATH_NUM; ++i) {
        int32_t local_index = -1;
        int32_t target_index = -1;
        ASSERT_TRUE(UrmaJettyPathPool::PathIndices(i + 1, &local_index, &target_index));
        EXPECT_EQ(EXPECTED_LOCAL[i], local_index);
        EXPECT_EQ(EXPECTED_TARGET[i], target_index);
    }
}

TEST(UrmaJettyPathTopologyTest, FindPathId_RoundTrip)
{
    for (uint32_t i = 0; i < URMA_MAX_PATH_NUM; ++i) {
        EXPECT_EQ(static_cast<int32_t>(i + 1),
                  UrmaJettyPathPool::FindPathId(EXPECTED_LOCAL[i], EXPECTED_TARGET[i]));
    }
    /* cross-plane paths are distinct links, the reversed pair must not alias path 5 with 7 */
    EXPECT_EQ(7, UrmaJettyPathPool::FindPathId(15, 6));
    EXPECT_EQ(5, UrmaJettyPathPool::FindPathId(6, 15));
}

TEST(UrmaJettyPathTopologyTest, FindPathId_RejectsInvalidPairs)
{
    EXPECT_EQ(-1, UrmaJettyPathPool::FindPathId(0, 6));  /* local base below 2 */
    EXPECT_EQ(-1, UrmaJettyPathPool::FindPathId(6, 16)); /* different ports */
    EXPECT_EQ(-1, UrmaJettyPathPool::FindPathId(6, 17)); /* port 6 is not active */
    EXPECT_EQ(-1, UrmaJettyPathPool::FindPathId(26, 6)); /* chip out of range */
}

TEST(UrmaJettyPathTopologyTest, BuildActiveOrder_SamePlaneHardFiltersCrossPaths)
{
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    EXPECT_EQ(2, UrmaJettyPathPool::BuildActiveOrder(0, 0, order, tier));
    const uint8_t expected_order[4] = {1, 2, 3, 4};
    const uint8_t expected_tier[4] = {0, 0, 1, 1};
    for (uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(expected_order[i], order[i]);
        EXPECT_EQ(expected_tier[i], tier[i]);
    }
    EXPECT_EQ(0, order[4]);
}

TEST(UrmaJettyPathTopologyTest, BuildActiveOrder_SamePlaneOnChip2)
{
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    EXPECT_EQ(2, UrmaJettyPathPool::BuildActiveOrder(1, 1, order, tier));
    const uint8_t expected_order[4] = {3, 4, 1, 2};
    for (uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(expected_order[i], order[i]);
        EXPECT_EQ(i < 2 ? 0 : 1, tier[i]);
    }
    EXPECT_EQ(0, order[4]);
}

TEST(UrmaJettyPathTopologyTest, BuildActiveOrder_CrossPlaneHardFiltersSamePaths)
{
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    EXPECT_EQ(2, UrmaJettyPathPool::BuildActiveOrder(0, 1, order, tier));
    const uint8_t expected_order[4] = {5, 6, 7, 8};
    for (uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(expected_order[i], order[i]);
        EXPECT_EQ(i < 2 ? 0 : 1, tier[i]);
    }
    EXPECT_EQ(0, order[4]);
}

TEST(UrmaJettyPathTopologyTest, BuildActiveOrder_ReversedCrossPlaneDirection)
{
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    EXPECT_EQ(2, UrmaJettyPathPool::BuildActiveOrder(1, 0, order, tier));
    const uint8_t expected_order[4] = {7, 8, 5, 6};
    for (uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(expected_order[i], order[i]);
        EXPECT_EQ(i < 2 ? 0 : 1, tier[i]);
    }
}

TEST(UrmaJettyPathTopologyTest, FormatPathList_ShowsReadableLocalPeerPairs)
{
    char path[URMA_PATH_TEXT_SIZE] = {};
    UrmaJettyPathPool::FormatPath(5, path, sizeof(path));
    EXPECT_STREQ("path=5(client_index=6,server_index=15)", path);

    char paths[URMA_PATH_LIST_TEXT_SIZE] = {};
    UrmaJettyPathPool::FormatPathList(0x21, paths, sizeof(paths));
    EXPECT_STREQ("path=1(client_index=6,server_index=6),path=6(client_index=7,server_index=16)", paths);
    UrmaJettyPathPool::FormatPathList(0, paths, sizeof(paths));
    EXPECT_STREQ("none", paths);
}

TEST(UrmaJettyPathTopologyTest, BuildActiveOrder_UnknownCpuReturnsNoCandidate)
{
    uint8_t order[URMA_MAX_PATH_NUM] = {};
    uint8_t tier[URMA_MAX_PATH_NUM] = {};
    EXPECT_EQ(0, UrmaJettyPathPool::BuildActiveOrder(-1, 0, order, tier));
    EXPECT_EQ(0, UrmaJettyPathPool::BuildActiveOrder(0, 2, order, tier));
    EXPECT_EQ(0, order[0]);
}

class UrmaJettyPathCoolingTest : public testing::Test {
protected:
    void SetUp() override
    {
        saved_ttl_ = UrmaSetting::UBS_PATH_COOLING_TTL;
        UrmaSetting::UBS_PATH_COOLING_TTL = 300;
    }

    void TearDown() override
    {
        UrmaSetting::UBS_PATH_COOLING_TTL = 0;
        for (uint32_t dst_ip : peers_) {
            (void)UrmaJettyPathPool::CooledMask(dst_ip);
        }
        UrmaSetting::UBS_PATH_COOLING_TTL = saved_ttl_;
    }

    void UsePeer(uint32_t dst_ip)
    {
        peers_.push_back(dst_ip);
    }

    std::vector<uint32_t> peers_;
    uint64_t saved_ttl_{300};
};

TEST_F(UrmaJettyPathCoolingTest, CoolingIsScopedByDstIpAndPath)
{
    UsePeer(TEST_IP_A);
    UsePeer(TEST_IP_B);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_A, 1, TEST_STATUS);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_A, 5, TEST_STATUS);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_B, 1, TEST_STATUS);

    EXPECT_EQ(0x11, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_A)));
    EXPECT_EQ(0x01, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_B)));
    EXPECT_TRUE(UrmaJettyPathPool::IsPathCooling(TEST_IP_A, 1));
    EXPECT_TRUE(UrmaJettyPathPool::IsPathCooling(TEST_IP_A, 5));
    EXPECT_FALSE(UrmaJettyPathPool::IsPathCooling(TEST_IP_A, 2));
    EXPECT_FALSE(UrmaJettyPathPool::IsPathCooling(TEST_IP_B, 5));
    EXPECT_EQ(0, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_EXPIRY)));
}

TEST_F(UrmaJettyPathCoolingTest, TtlExpiryRecoversCoolingLazily)
{
    UsePeer(TEST_IP_EXPIRY);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_EXPIRY, 3, TEST_STATUS);
    ASSERT_TRUE(UrmaJettyPathPool::IsPathCooling(TEST_IP_EXPIRY, 3));

    UrmaSetting::UBS_PATH_COOLING_TTL = 0;
    EXPECT_EQ(0, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_EXPIRY)));
    EXPECT_FALSE(UrmaJettyPathPool::IsPathCooling(TEST_IP_EXPIRY, 3));
}

TEST_F(UrmaJettyPathCoolingTest, InvalidInputDoesNotCreateCooling)
{
    UsePeer(TEST_IP_INVALID);
    UrmaJettyPathPool::MarkPathCooling(0, 1, TEST_STATUS);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_INVALID, 0, TEST_STATUS);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_INVALID, 9, TEST_STATUS);
    UrmaJettyPathPool::MarkPathCooling(TEST_IP_INVALID, -1, TEST_STATUS);

    EXPECT_EQ(0, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_INVALID)));
    EXPECT_FALSE(UrmaJettyPathPool::IsPathCooling(TEST_IP_INVALID, 0));
    EXPECT_FALSE(UrmaJettyPathPool::IsPathCooling(TEST_IP_INVALID, 9));
}

TEST_F(UrmaJettyPathCoolingTest, ConcurrentWritersAndReadersKeepConsistentMask)
{
    UsePeer(TEST_IP_CONCURRENT_A);
    UsePeer(TEST_IP_CONCURRENT_B);
    std::atomic<bool> start{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (uint32_t worker = 0; worker < 4; ++worker) {
        writers.emplace_back([&, worker]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t path_id = worker * 2 + 1; path_id <= worker * 2 + 2; ++path_id) {
                UrmaJettyPathPool::MarkPathCooling(TEST_IP_CONCURRENT_A, path_id, TEST_STATUS);
                UrmaJettyPathPool::MarkPathCooling(TEST_IP_CONCURRENT_B, path_id, TEST_STATUS);
            }
        });
    }
    for (uint32_t worker = 0; worker < 4; ++worker) {
        readers.emplace_back([&]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < 50; ++i) {
                (void)UrmaJettyPathPool::CooledMask(TEST_IP_CONCURRENT_A);
                (void)UrmaJettyPathPool::CooledMask(TEST_IP_CONCURRENT_B);
                (void)UrmaJettyPathPool::IsPathCooling(TEST_IP_CONCURRENT_A, (i % 8) + 1);
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto &thread : writers) {
        thread.join();
    }
    for (auto &thread : readers) {
        thread.join();
    }

    EXPECT_EQ(0xff, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_CONCURRENT_A)));
    EXPECT_EQ(0xff, static_cast<unsigned>(UrmaJettyPathPool::CooledMask(TEST_IP_CONCURRENT_B)));
}

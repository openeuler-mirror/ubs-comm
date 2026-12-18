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

#include "urma_io_buf_pool.h"

#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size.h"
#include "urma_socket_types.h"

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static urma_target_seg_t g_targetSeg;
static urma_token_id_t g_tokenId{};
static urma_seg_cfg_t g_lastSegCfg{};
static urma_target_seg_t *g_registerResult = nullptr;
static urma_status_t g_unregisterResult = URMA_SUCCESS;
static uint32_t g_registerCalls = 0;
static uint32_t g_unregisterCalls = 0;

static urma_target_seg_t *MockRegisterSeg(urma_context_t *, urma_seg_cfg_t *cfg)
{
    ++g_registerCalls;
    if (cfg != nullptr) {
        g_lastSegCfg = *cfg;
    }
    return g_registerResult;
}

static urma_status_t MockUnregisterSeg(urma_target_seg_t *)
{
    ++g_unregisterCalls;
    return g_unregisterResult;
}

static urma_status_t MockDeleteContext(urma_context_t *)
{
    return URMA_SUCCESS;
}

IdentifyNode MakeNode(uint64_t prefix, uint64_t interfaceId, uint32_t pid, const char *name)
{
    urma_eid_t eid{};
    eid.in6.subnet_prefix = prefix;
    eid.in6.interface_id = interfaceId;
    return IdentifyNode(eid, pid, name);
}
} // namespace

class UrmaIoBufPoolTest : public testing::Test {
protected:
    void SetUp() override
    {
        previousShrink_ = UrmaSetting::UBS_BUF_SHRINK_MODE;
        UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::DISABLED;
        memset(&g_targetSeg, 0, sizeof(g_targetSeg));
        memset(rawContexts_, 0, sizeof(rawContexts_));
        g_registerResult = nullptr;
        g_unregisterResult = URMA_SUCCESS;
        g_registerCalls = 0;
        g_unregisterCalls = 0;
        g_lastSegCfg = urma_seg_cfg_t{};

        UrmaApi::urma_register_seg_ptr = MockRegisterSeg;
        UrmaApi::urma_unregister_seg_ptr = MockUnregisterSeg;
        UrmaApi::urma_delete_context_ptr = MockDeleteContext;

        urma_device_attr_t attr{};
        device_ = MakeRef<UrmaDevice>("test_dev", "/sys/test", attr);
        urma_eid_info_t eidInfo{};
        ctx_ = MakeRef<UrmaContext>(&rawContexts_[0], device_, eidInfo);
        ctx_->context_id_ = 7;
        otherCtx_ = MakeRef<UrmaContext>(&rawContexts_[1], device_, eidInfo);
        otherCtx_->context_id_ = 9;

        pool_.options_.block_size_mb = 1;
        pool_.options_.mini_block_size_kb = 4;
        pool_.options_.pool_space_size_gb = 1;
        pool_.local_start_addr_ = 0x10000000;
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        pool_.un_init();
        otherCtx_ = nullptr;
        ctx_ = nullptr;
        device_ = nullptr;
        UrmaSetting::UBS_BUF_SHRINK_MODE = previousShrink_;
    }

    BufShrinkMode previousShrink_ = BufShrinkMode::DISABLED;
    UrmaIoBufferPool pool_;
    urma_context_t rawContexts_[2]{};
    UrmaDevicePtr device_;
    UrmaContextPtr ctx_;
    UrmaContextPtr otherCtx_;
};

TEST_F(UrmaIoBufPoolTest, IdentifyNodeEqualityAndHashUseAllFields)
{
    auto first = MakeNode(1, 2, 3, "node");
    auto same = MakeNode(1, 2, 3, "node");
    auto different = MakeNode(1, 2, 4, "node");
    RemoteNodeHash hash;

    EXPECT_TRUE(first == same);
    EXPECT_FALSE(first == different);
    EXPECT_EQ(hash(first), hash(same));
}

TEST_F(UrmaIoBufPoolTest, SizeAccessorsReturnConfiguredValues)
{
    EXPECT_EQ(0x10000000U, pool_.get_local_start_addr());
    EXPECT_EQ(4U * SIZE_1K, pool_.get_mini_block_size());
    EXPECT_EQ(1U * SIZE_1M, pool_.get_block_size());
}

TEST_F(UrmaIoBufPoolTest, InitAllocateAndReleaseUseRealFixedAllocator)
{
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 100;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    auto contextPool = MakeRef<UrmaContextPool>();

    ASSERT_EQ(UBS_OK, pool_.init(options, contextPool));
    EXPECT_NE(0U, pool_.get_local_start_addr());
    EXPECT_FALSE(pool_.shrink_enabled());

    EXPECT_EQ(nullptr, pool_.allocate(9 * SIZE_1K));
    void *miniBlock = pool_.allocate(128);
    ASSERT_NE(nullptr, miniBlock);
    pool_.deallocate(miniBlock);

    void *directBlock = pool_.direct_allocate(SIZE_4K);
    ASSERT_NE(nullptr, directBlock);
    pool_.direct_release(directBlock);

    constexpr uint16_t batchSize = 2;
    allocator::FixedLinkedBlock *blocks = nullptr;
    ASSERT_TRUE(pool_.multi_allocate(batchSize, blocks));
    ASSERT_NE(nullptr, blocks);
    ASSERT_NE(nullptr, blocks->next);
    pool_.deallocate(blocks->next);
    pool_.deallocate(blocks);
    EXPECT_EQ(0U, pool_.GetPoolStats().mini_failures);

    blocks = nullptr;
    MOCKER_CPP(&allocator::FixedAllocator::BatchAllocateWithLinkList).expects(once()).will(returnValue(false));
    EXPECT_FALSE(pool_.multi_allocate(batchSize, blocks));
    EXPECT_EQ(1U, pool_.GetPoolStats().mini_failures);
    GlobalMockObject::verify();
}

TEST_F(UrmaIoBufPoolTest, ShrinkModeSelectsItsOwnAllocatorForThePoolLifetime)
{
    UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::ENABLED;
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 100;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    const auto contexts = MakeRef<UrmaContextPool>();
    contexts->contexts_.emplace(std::make_pair("test_dev", 0), ctx_);
    pool_.local_start_addr_ = 0;
    g_registerResult = &g_targetSeg;

    ASSERT_EQ(UBS_OK, pool_.init(options, contexts));
    ASSERT_TRUE(pool_.shrink_enabled());
    EXPECT_EQ(2U, g_registerCalls);

    UrmaSetting::UBS_BUF_SHRINK_MODE = BufShrinkMode::DISABLED;
    EXPECT_EQ(UBS_OK, pool_.init(options, contexts));
    EXPECT_TRUE(pool_.shrink_enabled());
    EXPECT_EQ(2U, g_registerCalls);

    const auto capacity = pool_.GetPoolStats().memory;
    EXPECT_TRUE(capacity.reserved_valid);
    EXPECT_EQ(2ULL * SIZE_1G, capacity.reserved_bytes);
    EXPECT_TRUE(capacity.mini_valid);
    EXPECT_EQ(256U, capacity.mini_total_blocks);
    EXPECT_EQ(capacity.mini_total_blocks, capacity.mini_global_free_blocks);
    EXPECT_TRUE(capacity.direct_valid);
    EXPECT_EQ(2U * SIZE_1M, capacity.direct_total_bytes);
    EXPECT_EQ(capacity.direct_total_bytes, capacity.direct_free_bytes);

    auto *block = pool_.allocate(1024);
    ASSERT_NE(nullptr, block);
    const auto address = reinterpret_cast<uintptr_t>(block);
    EXPECT_TRUE(pool_.InRange(address, 1024));
    EXPECT_EQ(address, pool_.get_mini_block_head(address + 128));
    EXPECT_EQ(&g_targetSeg, pool_.get_local_target_seg(ctx_, address));
    pool_.deallocate(block);

    allocator::FixedLinkedBlock *batch = nullptr;
    ASSERT_TRUE(pool_.multi_allocate(2, batch));
    ASSERT_NE(nullptr, batch);
    ASSERT_NE(nullptr, batch->next);
    auto *next = batch->next;
    pool_.deallocate(batch);
    pool_.deallocate(next);
    EXPECT_EQ(0U, pool_.GetPoolStats().mini_failures);

    batch = nullptr;
    MOCKER_CPP(&shrink_allocator::FixedAllocator::BatchAllocateWithLinkList).expects(once()).will(returnValue(false));
    EXPECT_FALSE(pool_.multi_allocate(2, batch));
    EXPECT_EQ(1U, pool_.GetPoolStats().mini_failures);
    GlobalMockObject::verify();

    auto *direct = pool_.direct_allocate(SIZE_4K);
    ASSERT_NE(nullptr, direct);
    const auto afterAllocate = pool_.GetPoolStats().memory;
    EXPECT_TRUE(afterAllocate.direct_valid);
    EXPECT_EQ(capacity.direct_total_bytes, afterAllocate.direct_total_bytes);
    EXPECT_EQ(capacity.direct_free_bytes, afterAllocate.direct_free_bytes + SIZE_4K);
    pool_.direct_release(direct);
    const auto afterRelease = pool_.GetPoolStats().memory;
    EXPECT_TRUE(afterRelease.direct_valid);
    EXPECT_EQ(capacity.direct_free_bytes, afterRelease.direct_free_bytes);
    pool_.un_init();
    EXPECT_EQ(2U, g_unregisterCalls);
    EXPECT_FALSE(pool_.shrink_enabled());
}

TEST_F(UrmaIoBufPoolTest, GetLocalTargetSegHandlesBoundsMissingContextAndHit)
{
    pool_.target_segments_.local_target_segs_[ctx_->Id()] = {&g_targetSeg, nullptr};

    EXPECT_EQ(&g_targetSeg, pool_.get_local_target_seg(ctx_, pool_.local_start_addr_));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(otherCtx_, pool_.local_start_addr_));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, pool_.local_start_addr_ + SIZE_1G));

    /* 空 context（对端无可用 path 时 client 未绑定 context）必须安全返回，而非解引用崩溃 */
    UrmaContextPtr nullCtx;
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(nullCtx, pool_.local_start_addr_));
}

TEST_F(UrmaIoBufPoolTest, RegisterMemSkipsNullContextAndStoresSegment)
{
    auto contextPool = MakeRef<UrmaContextPool>();
    contextPool->contexts_[{"null", 0}] = nullptr;
    contextPool->contexts_[{"test", 1}] = ctx_;
    pool_.target_segments_.local_target_segs_[ctx_->Id()].resize(2);
    pool_.local_start_addr_ = 0;
    g_registerResult = &g_targetSeg;

    EXPECT_EQ(UBS_OK, pool_.register_mem(contextPool, 0x40000000, SIZE_1M));
    EXPECT_EQ(0x40000000U, pool_.local_start_addr_);
    EXPECT_EQ(1U, g_registerCalls);
    EXPECT_EQ(&g_targetSeg, pool_.target_segments_.local_target_segs_[ctx_->Id()][0]);
    EXPECT_EQ(nullptr, g_lastSegCfg.token_id);
    EXPECT_EQ(URMA_TOKEN_ID_INVALID, g_lastSegCfg.flag.bs.token_id_valid);

    g_registerResult = nullptr;
    errno = 0;
    EXPECT_EQ(UBS_ERROR, pool_.register_mem(contextPool, 0x40100000, SIZE_1M));
    EXPECT_EQ(EIO, errno); /* register_seg 指针型失败且驱动未设 errno → RESOURCE 组兜底 EIO */
}

TEST_F(UrmaIoBufPoolTest, RegisterMemReusesContextTokenId)
{
    ctx_ = MakeRef<UrmaContext>(&rawContexts_[0], device_, urma_eid_info_t{}, &g_tokenId);
    ctx_->context_id_ = 7;
    auto contextPool = MakeRef<UrmaContextPool>();
    contextPool->contexts_[{"test", 1}] = ctx_;
    pool_.target_segments_.local_target_segs_[ctx_->Id()].resize(2);
    pool_.local_start_addr_ = 0;
    g_registerResult = &g_targetSeg;

    EXPECT_EQ(UBS_OK, pool_.register_mem(contextPool, 0x40000000, SIZE_1M));
    EXPECT_EQ(&g_tokenId, g_lastSegCfg.token_id);
    EXPECT_EQ(URMA_TOKEN_ID_VALID, g_lastSegCfg.flag.bs.token_id_valid);
}

TEST_F(UrmaIoBufPoolTest, DeregisterMemCoversBoundsNullFailureAndSuccess)
{
    auto contextPool = MakeRef<UrmaContextPool>();
    pool_.target_segments_.local_target_segs_[ctx_->Id()] = {};
    EXPECT_EQ(UBS_ERROR, pool_.deregister_mem(contextPool, pool_.local_start_addr_, SIZE_1M));

    pool_.target_segments_.local_target_segs_[ctx_->Id()].resize(1);
    EXPECT_EQ(UBS_ERROR, pool_.deregister_mem(contextPool, pool_.local_start_addr_, SIZE_1M));

    pool_.target_segments_.local_target_segs_[ctx_->Id()][0] = &g_targetSeg;
    g_unregisterResult = URMA_FAIL;
    errno = 0;
    EXPECT_EQ(UBS_ERROR, pool_.deregister_mem(contextPool, pool_.local_start_addr_, SIZE_1M));
    EXPECT_EQ(EIO, errno); /* unregister_seg URMA_FAIL → RESOURCE 组兜底 EIO */

    g_unregisterResult = URMA_SUCCESS;
    EXPECT_EQ(UBS_OK, pool_.deregister_mem(contextPool, pool_.local_start_addr_, SIZE_1M));
    EXPECT_EQ(2U, g_unregisterCalls);
}

TEST_F(UrmaIoBufPoolTest, RemoteAddressBelowPoolBaseRejectedBeforeIndexConversion)
{
    pool_.target_segments_.local_target_segs_[ctx_->Id()] = {&g_targetSeg, nullptr};
    const uintptr_t base = pool_.local_start_addr_;

    /* 低于池基址的地址 (含 0 与 base-1): 无符号偏移回绕后仍必须被拒绝, 不得别名到块 0 */
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, 0));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base - 1));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base - SIZE_1M));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base - 2 * SIZE_1M));

    pool_.options_.block_size_mb = 2;
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base - 1));
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base - SIZE_1M));
    EXPECT_EQ(&g_targetSeg, pool_.get_local_target_seg(ctx_, base)); /* 基址本身仍是合法命中 */
}

TEST_F(UrmaIoBufPoolTest, GetRemoteTargetSegHandlesNullUnsetBoundsAndHit)
{
    constexpr uint32_t blockCount = static_cast<uint32_t>(SIZE_1G / SIZE_1M); /* 1GB / 1MB */
    auto &segs = pool_.target_segments_.local_target_segs_[ctx_->Id()];
    segs.assign(blockCount, nullptr);
    segs[0] = &g_targetSeg;
    segs[blockCount - 1] = &g_targetSeg;
    const uintptr_t base = pool_.local_start_addr_;

    UrmaContextPtr nullCtx;
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(nullCtx, base));      /* 空 context */
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(otherCtx_, base));    /* context 未注册任何段 */
    EXPECT_EQ(&g_targetSeg, pool_.get_local_target_seg(ctx_, base));    /* 首块命中 */
    EXPECT_EQ(&g_targetSeg, pool_.get_local_target_seg(ctx_, base + (blockCount - 1) * SIZE_1M)); /* 末块命中 */
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base + SIZE_1M)); /* 范围内但未注册 */
    EXPECT_EQ(nullptr, pool_.get_local_target_seg(ctx_, base + blockCount * SIZE_1M)); /* 上界 (含) */
}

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

#include "umq_huge_qbuf_pool.h"
#include "umq_qbuf_pool.h"

#include <cstdlib>
#include <cstring>
#include <set>

#include <gtest/gtest.h>

namespace {
constexpr size_t NORMAL_BYTES = 6 * 1024 * 1024;
constexpr size_t HUGE_BYTES = 2 * (16384 + sizeof(umq_buf_t));
constexpr uint16_t DIRTY_RESERVED = 0x1fff;

int AllocateHugeMemory(uint16_t, huge_qbuf_pool_size_type_t, void **addr)
{
    int ret = posix_memalign(addr, 16384, HUGE_BYTES);
    if (ret == 0) {
        std::memset(*addr, 0xff, HUGE_BYTES);
    }
    return -ret;
}

void FreeHugeMemory(uint16_t, void *addr)
{
    std::free(addr);
}

std::set<umq_buf_t *> CheckAndDirty(umq_buf_list_t &list)
{
    std::set<umq_buf_t *> nodes;
    for (auto *buf = QBUF_LIST_FIRST(&list); buf != nullptr; buf = buf->qbuf_next) {
        EXPECT_EQ(static_cast<uint16_t>(buf->rsvd1), 0u);
        nodes.insert(buf);
        buf->rsvd1 = DIRTY_RESERVED;
    }
    return nodes;
}

class UmqQbufHeaderTest : public ::testing::TestWithParam<umq_buf_mode_t> {
protected:
    void TearDown() override
    {
        umq_huge_qbuf_pool_uninit();
        umq_qbuf_pool_uninit();
        std::free(normalMemory_);
    }

    void InitNormal(umq_buf_mode_t mode)
    {
        ASSERT_EQ(umq_buf_size_pow_small_set(BLOCK_SIZE_4K), UMQ_SUCCESS);
        ASSERT_EQ(posix_memalign(&normalMemory_, 2 * 1024 * 1024, NORMAL_BYTES), 0);
        std::memset(normalMemory_, 0xff, NORMAL_BYTES);
        qbuf_pool_cfg_t cfg = {};
        cfg.buf_addr = normalMemory_;
        cfg.total_size = NORMAL_BYTES;
        cfg.data_size = 4096;
        cfg.mode = mode;
        cfg.size_class_count = 1;
        cfg.explicit_block_sizes[0] = 4096;
        cfg.per_sc_block_counts[0] = 64;
        cfg.per_sc_tls_qbuf_pool_depth[0] = 64;
        cfg.tls_qbuf_pool_depth = 64;
        cfg.disable_scale_cap = true;
        ASSERT_EQ(umq_qbuf_pool_init(&cfg), UMQ_SUCCESS);
    }

    void *normalMemory_ = nullptr;
};

TEST_P(UmqQbufHeaderTest, NormalAlloc_ReusedChain_ClearsReservedBitsOnEveryNode)
{
    ASSERT_NO_FATAL_FAILURE(InitNormal(GetParam()));
    umq_buf_list_t list = {};
    ASSERT_EQ(umq_normal_qbuf_alloc(128, 2, nullptr, &list), UMQ_SUCCESS);
    auto nodes = CheckAndDirty(list);
    ASSERT_EQ(nodes.size(), 2u);
    umq_qbuf_free(&list);
    list = {};
    ASSERT_EQ(umq_normal_qbuf_alloc(128, 2, nullptr, &list), UMQ_SUCCESS);
    EXPECT_EQ(CheckAndDirty(list), nodes);
    umq_qbuf_free(&list);
}

TEST_P(UmqQbufHeaderTest, HugeAlloc_NewAndReusedChain_ClearsReservedBitsOnEveryNode)
{
    ASSERT_EQ(umq_buf_size_pow_small_set(BLOCK_SIZE_4K), UMQ_SUCCESS);
    huge_qbuf_pool_cfg_t cfg = {};
    cfg.total_size = HUGE_BYTES;
    cfg.mode = GetParam();
    cfg.memory_init_callback = AllocateHugeMemory;
    cfg.memory_uninit_callback = FreeHugeMemory;
    for (int i = 0; i < HUGE_QBUF_POOL_SIZE_TYPE_MAX; ++i) {
        cfg.type = static_cast<huge_qbuf_pool_size_type_t>(i);
        ASSERT_EQ(umq_huge_qbuf_config_init(&cfg), UMQ_SUCCESS);
    }
    umq_huge_qbuf_pool_ctx_common_cfg_set(&cfg);
    umq_buf_list_t list = {};
    ASSERT_EQ(umq_huge_qbuf_alloc(HUGE_QBUF_POOL_SIZE_TYPE_MID, 128, 2, nullptr, &list), UMQ_SUCCESS);
    auto nodes = CheckAndDirty(list);
    ASSERT_EQ(nodes.size(), 2u);
    umq_huge_qbuf_free(&list);
    list = {};
    ASSERT_EQ(umq_huge_qbuf_alloc(HUGE_QBUF_POOL_SIZE_TYPE_MID, 128, 2, nullptr, &list), UMQ_SUCCESS);
    EXPECT_EQ(CheckAndDirty(list), nodes);
    umq_huge_qbuf_free(&list);
}

TEST_F(UmqQbufHeaderTest, EscapeAlloc_InitializesHeaderAndCanBeFreed)
{
    ASSERT_NO_FATAL_FAILURE(InitNormal(UMQ_BUF_SPLIT));
    // Use the real allocator: patching libc memalign can corrupt callee-saved registers on ARM64.
    umq_buf_list_t list = {};
    ASSERT_EQ(umq_qbuf_escape_alloc(128, 1, nullptr, &list), UMQ_SUCCESS);
    auto *buf = QBUF_LIST_FIRST(&list);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(buf->qbuf_next, nullptr);
    EXPECT_EQ(static_cast<uint16_t>(buf->rsvd1), 0u);
    EXPECT_EQ(buf->alloc_state, 1u);
    EXPECT_EQ(buf->buf_size, 4096u + sizeof(umq_buf_t));
    EXPECT_EQ(buf->data_size, 4096u);
    EXPECT_NE(buf->buf_data, nullptr);
    umq_qbuf_free(&list);
}

INSTANTIATE_TEST_SUITE_P(Layouts, UmqQbufHeaderTest, ::testing::Values(UMQ_BUF_SPLIT, UMQ_BUF_COMBINE));
} // namespace

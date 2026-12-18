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
#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mockcpp/mockcpp.hpp>
#include <vector>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_scope_exit.h"
#include "core/ubsocket_socket.h"
#include "core/urma/jetty/urma_jetty_dedicated.h"
#include "core/urma/tx_rx/urma_data_rx_ops.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_io_buf_pool.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_types.h"
#include "iobuf/ubsocket_iobuf.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;
static const size_t BUF_SIZE = 4 * 1024 * 1024;
static const size_t ZC_BLOCK_SIZE = 8192;
const size_t CTRL_OFF1 = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
const size_t CTRL_OFF2 = 2 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
static uint8_t g_recv_buf[BUF_SIZE];
/* 默认分配器：保持未初始化，用于验证降级/失败路径。 */
static UrmaIoBufferPool g_dummy_alloc;
/* 真实初始化的小池子：MiniBlockHead / InRange 已是头文件内联实现，mock 拦不到，
 * 零拷贝用例必须让目标块真实落在池内。 */
static UrmaIoBufferPool g_zc_pool;
static UrmaIoBufferPool *g_alloc = &g_dummy_alloc;
static urma_target_seg_t g_target_seg;

static urma_status_t MockPostReadWrSuccess(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    return URMA_SUCCESS;
}

static UrmaIoBufferPool *CurrentAllocator()
{
    return g_alloc;
}

/* 池子扩容回调：UT 不做 NIC 注册，直接返回成功。 */
static int32_t NoopExpandCallback(uintptr_t, uint64_t, uint32_t)
{
    return UBS_OK;
}

static void InitZcPoolOnce()
{
    static bool inited = false;
    if (inited) {
        return;
    }
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 120;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = static_cast<uint32_t>(ZC_BLOCK_SIZE / 1024);
    options.expanded_callback = NoopExpandCallback;
    ASSERT_EQ(UBS_OK, g_zc_pool.fixed_allocator_.Init(options));
    g_zc_pool.options_ = options;
    inited = true;
}

static Block *AllocZcBlock()
{
    InitZcPoolOnce();
    uintptr_t addr = 0;
    if (!g_zc_pool.fixed_allocator_.Allocate(addr)) {
        return nullptr;
    }
    auto *block = new (reinterpret_cast<void *>(addr))
        Block(reinterpret_cast<char *>(addr + sizeof(Block)), ZC_BLOCK_SIZE - sizeof(Block));
    block->nshared.store(100, std::memory_order_relaxed);
    return block;
}

/* The fixture selects the array layout; its geometry is private state of the concrete store. */
const ArraySlotQueue &ArrayStore(const UrmaRxOps &rx)
{
    return *static_cast<const ArraySlotQueue *>(rx.slots_);
}

/* Receive slot storage built the way UrmaBackend::CreateRxOps() builds it, for tests that create
 * the connection directly. */
SlotQueue *MakeSlotQueue() noexcept
{
    SlotQueue *slots = SlotQueue::Create();
    (void)slots->Init();
    return slots;
}
} // namespace

class UrmaDataRxTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        savedSlotMode_ = UrmaSetting::UBS_RX_QUEUE_TYPE;
        /* Tests stay deterministic whatever the ambient environment says: the base fixture runs on
         * the array layout and UrmaDataRxListTest switches to the list layout. */
        UrmaSetting::UBS_RX_QUEUE_TYPE = RxQueueType::ARRAY;
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;

        memset(g_recv_buf, 0, BUF_SIZE);

        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_recv_buf);
        {
            urma_sock->send_buf_ = UrmaSockBufPtr(new UrmaSockRingBuf(BUF_SIZE));
            urma_sock->send_buf_addr_ = reinterpret_cast<uintptr_t>(g_recv_buf);
        }
        urma_sock->conn_buf_size_ = static_cast<uint32_t>(BUF_SIZE);
        sock_ = RefConvert<UrmaSocket, Socket>(urma_sock);

        MOCKER(::eventfd_write).stubs().will(returnValue(0));
        MOCKER(::eventfd).stubs().will(returnValue(42));
        MOCKER_CPP(&UrmaRxOps::ResponseCtrlMessage).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
        MOCKER_CPP(&UrmaBackend::GetAllocator).stubs().will(invoke(CurrentAllocator));
    }

    void TearDown() override
    {
        g_alloc = &g_dummy_alloc;
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        sock_ = nullptr;
        UrmaSetting::UBS_RX_QUEUE_TYPE = savedSlotMode_;
    }

    void PrepareSlot(uint64_t seq_no, uint64_t write_imm)
    {
        UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
        rx.DataReached(sock_, seq_no, write_imm);
    }

    SocketPtr sock_{nullptr};
    RxQueueType savedSlotMode_ = RxQueueType::ARRAY;
};

/* Runs the same environment with the list layout (UBS_RX_QUEUE_TYPE=list): slots are pooled nodes
 * on a sorted per-connection chain instead of entries of a fixed array. */
class UrmaDataRxListTest : public UrmaDataRxTest {
protected:
    void SetUp() override
    {
        UrmaDataRxTest::SetUp();
        UrmaSetting::UBS_RX_QUEUE_TYPE = RxQueueType::LIST;
    }
};

TEST_F(UrmaDataRxTest, DataReached_SlotFree_ReturnsOk)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    auto result = rx.DataReached(sock_, 0, imm.data);
    EXPECT_EQ(UBS_OK, result);
}

TEST_F(UrmaDataRxTest, DataReached_DuplicateInFlightSequence_ReturnsPrefillRx)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm{};
    imm.ubsocket.opcode = WRITE_IN_BAND;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));
    auto result = rx.DataReached(sock_, 0, imm.data);
    EXPECT_EQ(UBS_PREFILL_RX, result);
}

TEST_F(UrmaDataRxTest, DataReached_OutOfOrder_ReturnsDataOrder)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    auto result = rx.DataReached(sock_, 1, imm.data);
    EXPECT_EQ(UBS_LATER_SEQ, result);
}

TEST_F(UrmaDataRxTest, DataReached_StaleSlot_ReturnsOk)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));
    rx.consume_seq_no_.store(1, std::memory_order_release);

    auto result = rx.DataReached(sock_, 0, imm.data);
    EXPECT_EQ(UBS_LATER_SEQ, result);
}

TEST_F(UrmaDataRxTest, DataReached_SameSeqAsConsumed_ReturnsOk)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    auto result = rx.DataReached(sock_, 0, imm.data);
    EXPECT_EQ(UBS_OK, result);
}

TEST_F(UrmaDataRxTest, ReadV_NullIov_ReturnsEINVAL)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    errno = 0;
    auto ret = rx.ReadV(sock_, nullptr, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaDataRxTest, ReadV_ZeroIovcnt_ReturnsEINVAL)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    struct iovec iov;
    iov.iov_base = g_recv_buf + 128;
    iov.iov_len = 128;
    errno = 0;
    auto ret = rx.ReadV(sock_, &iov, 0, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(UrmaDataRxTest, ReadV_NoData_ReturnsEAGAIN)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[128];
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    errno = 0;
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaDataRxTest, ReadV_ClosedNoData_ReturnsZeroEof)
{
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    ASSERT_EQ(0, urma_sock->NotifyClosed());

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[128];
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    errno = 0;
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(0, ret);
}

TEST_F(UrmaDataRxTest, ReadV_ClosedWithData_DrainsThenEof)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body_size = 10;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    ctrl->head.data_count = body_size;
    const char test_data[] = "0123456789";
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), test_data, body_size);

    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));

    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    ASSERT_EQ(0, urma_sock->NotifyClosed());

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    EXPECT_EQ(static_cast<ssize_t>(body_size), rx.ReadV(sock_, &iov, 1, 0));

    errno = 0;
    EXPECT_EQ(0, rx.ReadV(sock_, &iov, 1, 0));
}

TEST_F(UrmaDataRxTest, ReadV_SingleMsgSingleIov_ReturnsFullData)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body_size = 10;
    const uint32_t buf_unit = 1; /* ctrl 消息按 UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT 对齐放置 */
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl->head.data_count = body_size;
    const char test_data[] = "0123456789";
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), test_data, body_size);

    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = buf_unit;

    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(body_size, ret);
    EXPECT_EQ(0, memcmp(buf, test_data, body_size));
}

TEST_F(UrmaDataRxTest, ReadV_MultiMsgMultiIov_ReturnsTotalData)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body1 = 5;
    const uint32_t body2 = 5;
    const uint32_t buf_unit1 = 1;
    const uint32_t buf_unit2 = 2;
    auto *ctrl1 = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit1 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl1->head.data_count = body1;
    memcpy((reinterpret_cast<char *>(ctrl1) + URMA_INLINE_MESSAGE_CTRL_COST), "hello", body1);
    WriteImmData imm1;
    imm1.ubsocket.opcode = WRITE_IN_BAND;
    imm1.ubsocket.buffer_offset = buf_unit1;

    auto *ctrl2 = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit2 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl2->head.data_count = body2;
    memcpy((reinterpret_cast<char *>(ctrl2) + URMA_INLINE_MESSAGE_CTRL_COST), "world", body2);
    WriteImmData imm2;
    imm2.ubsocket.opcode = WRITE_IN_BAND;
    imm2.ubsocket.buffer_offset = buf_unit2;

    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm1.data));
    ASSERT_EQ(UBS_LATER_SEQ, rx.DataReached(sock_, 1, imm2.data));

    uint8_t buf1[3] = {};
    uint8_t buf2[64] = {};
    struct iovec iov[2];
    iov[0].iov_base = buf1;
    iov[0].iov_len = sizeof(buf1);
    iov[1].iov_base = buf2;
    iov[1].iov_len = sizeof(buf2);

    auto ret = rx.ReadV(sock_, iov, 2, 0);
    EXPECT_EQ(static_cast<ssize_t>(body1 + body2), ret);
    EXPECT_EQ(0, memcmp(buf1, "hel", 3));
    EXPECT_EQ(0, memcmp(buf2, "loworld", 7));
}

TEST_F(UrmaDataRxTest, ReadV_PartialRead_ReturnsPartialData)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body_size = 20;
    const uint32_t buf_unit = 1;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl->head.data_count = body_size;
    const char test_data[] = "0123456789ABCDEFGHIJ";
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), test_data, body_size);

    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = buf_unit;

    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));

    uint8_t buf[10] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(10, ret);
    EXPECT_EQ(0, memcmp(buf, test_data, 10));
}

TEST_F(UrmaDataRxTest, ReadV_LaterSeqArrivedFirst_ReturnsEAGAIN)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body_size = 10;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF2);
    ctrl->head.data_count = body_size;
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), "ABCDEFGHIJ", body_size);
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = CTRL_OFF2 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;

    ASSERT_EQ(UBS_LATER_SEQ, rx.DataReached(sock_, 1, imm.data));

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    errno = 0;
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaDataRxTest, ZeroCopyRead_Success_LinksBlocksAndSendsPostWrite)
{
    g_alloc = &g_zc_pool;
    auto *cache_block = AllocZcBlock();
    auto *iov_block = AllocZcBlock();
    const char test_data[] = "hello_zero_copy!";
    memcpy(cache_block->data, test_data, sizeof(test_data));
    cache_block->size = sizeof(test_data);
    cache_block->cap = sizeof(test_data);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    auto *slot = rx.InsertSlot(0);
    ASSERT_NE(slot, nullptr);
    WriteImmData imm;
    imm.ubsocket.opcode = PRE_WRITE;
    imm.ubsocket.buffer_offset = 0;
    slot->write_imm = imm.data;
    slot->data_block = cache_block;
    slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    rx.consume_seq_no_.store(0, std::memory_order_relaxed);

    struct iovec zc_iov;
    zc_iov.iov_base = iov_block->data;
    zc_iov.iov_len = 64;

    auto zc_ret = rx.ReadV(sock_, &zc_iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK);
    EXPECT_GT(zc_ret, 0);
    EXPECT_NE(iov_block->GetNext(), static_cast<void *>(nullptr));
    /* fully drained: the head slot is retired and the sequence advances */
    EXPECT_EQ(rx.FindSlot(0), nullptr);
    EXPECT_EQ(rx.consume_seq_no_.load(), 1ULL);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, DestructorFlushesPartiallyConsumedBlockCache)
{
    /* Two blocks are handed to the zero-copy cache, then only part of the first one is cut out:
     * the first block ends up split (one ref in the brpc chain, one kept by BlockCache::partial_block_)
     * and the second one stays entirely in the cache. Both cache-held refs must be released when the
     * owner dies, otherwise the blocks never return to the iobuf pool. */
    g_alloc = &g_zc_pool;
    auto *cut_source = AllocZcBlock();
    auto *cached_source = AllocZcBlock();
    auto *iov_block = AllocZcBlock();
    constexpr uint32_t source_cap = 4096;
    constexpr size_t read_size = 1024;
    /* Keep refcounts above zero after the flush: the test only observes the cache releasing its
     * own references, so it must not depend on the process-wide iobuf allocator being initialized. */
    constexpr int ref_floor = 100;
    cut_source->cap = source_cap;
    cached_source->cap = source_cap;
    memcpy(cut_source->data, "0123456789abcdef", 16);
    (void)cut_source->SetNext(cached_source);

    /* Bound the read to the iov length so the cut stops inside the first block. */
    const bool saved_readv_unlimited = GlobalSetting::UBS_READV_UNLIMITED;
    GlobalSetting::UBS_READV_UNLIMITED = false;
    auto restore_readv_unlimited =
        MakeScopeExit([saved_readv_unlimited]() { GlobalSetting::UBS_READV_UNLIMITED = saved_readv_unlimited; });

    {
        UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
        auto *slot = rx.InsertSlot(0);
        ASSERT_NE(slot, nullptr);
        WriteImmData imm;
        imm.ubsocket.opcode = PRE_WRITE;
        imm.ubsocket.buffer_offset = 0;
        slot->write_imm = imm.data;
        slot->data_block = cut_source;
        slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
        rx.consume_seq_no_.store(0, std::memory_order_relaxed);

        struct iovec zc_iov;
        zc_iov.iov_base = iov_block->data;
        zc_iov.iov_len = read_size;
        auto zc_ret = rx.ReadV(sock_, &zc_iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK);
        EXPECT_EQ(static_cast<ssize_t>(read_size), zc_ret);
        /* partial consumption leaves payload behind in the cache */
        EXPECT_NE(0ULL, rx.block_cache_.GetCacheLen());
        /* the split block is referenced twice: once by the brpc chain just filled, once by the cache */
        EXPECT_EQ(2, cut_source->nshared.load());
        cached_source->nshared.store(ref_floor);
    }

    /* refcount 2 -> 1: the cache released its own reference, brpc still owns the cut part */
    EXPECT_EQ(1, cut_source->nshared.load());
    /* refcount ref_floor -> ref_floor - 1: the block that stayed entirely in the cache was released */
    EXPECT_EQ(ref_floor - 1, cached_source->nshared.load());
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, ZeroCopyRead_NotDataReady_ReturnsEagain)
{
    auto *iov_block = AllocZcBlock();

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = PRE_WRITE;
    auto *slot = rx.InsertSlot(0);
    ASSERT_NE(slot, nullptr);
    slot->write_imm = imm.data;
    slot->rx_state.store(URMA_RX_STS_IDLE, std::memory_order_release);
    rx.consume_seq_no_.store(0, std::memory_order_relaxed);

    struct iovec zc_iov;
    zc_iov.iov_base = iov_block->data;
    zc_iov.iov_len = 64;

    errno = 0;
    auto zc_ret = rx.ReadV(sock_, &zc_iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK);
    EXPECT_EQ(-1, zc_ret);
    EXPECT_EQ(EAGAIN, errno);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, ZeroCopyRead_DstNotInPool_FallsBackToCopy)
{
    /* 目标 buffer 不在 ubsocket 池内（brpc escape block 或普通堆/栈内存）时，按 mini block 掩码出来的
     * Block* 是野指针，必须退回 ConsumeBlockData 拷贝路径。 */
    auto *cache_block = AllocZcBlock();
    const char test_data[] = "fallback_to_copy!";
    memcpy(cache_block->data, test_data, sizeof(test_data));
    cache_block->size = sizeof(test_data);
    cache_block->cap = sizeof(test_data);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot = rx.InsertSlot(0);
    ASSERT_NE(slot, nullptr);
    WriteImmData imm;
    imm.ubsocket.opcode = PRE_WRITE;
    imm.ubsocket.buffer_offset = 0;
    slot->write_imm = imm.data;
    slot->data_block = cache_block;
    slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    rx.consume_seq_no_.store(0, std::memory_order_relaxed);

    char dst[64] = {0};
    struct iovec zc_iov;
    zc_iov.iov_base = dst;
    zc_iov.iov_len = sizeof(dst);

    auto zc_ret = rx.ReadV(sock_, &zc_iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK);
    EXPECT_EQ(static_cast<ssize_t>(sizeof(test_data)), zc_ret);
    EXPECT_STREQ(test_data, dst);
    /* 拷贝路径同样要把消息消费完并推进 seq */
    EXPECT_EQ(rx.FindSlot(0), nullptr);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, DataReadFinished_WrongState_ReturnsError)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    ASSERT_NE(rx.InsertSlot(0), nullptr); /* defaults to IDLE */

    auto result = rx.DataReadFinished(sock_, 0);
    EXPECT_EQ(UBS_ERROR, result);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, DataReadFinished_SeqMatchesConsumed_ReturnsOk)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    rx.consume_seq_no_.store(5, std::memory_order_relaxed);
    auto *slot = rx.InsertSlot(5);
    ASSERT_NE(slot, nullptr);
    slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot->held = 1; /* 模拟已提交的 READ 批: CQE 归还该批信用 */

    auto result = rx.DataReadFinished(sock_, 5);
    EXPECT_EQ(UBS_OK, result);
    EXPECT_EQ(URMA_RX_STS_DATA_READY, slot->rx_state.load());
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, DataReadFinished_BatchedRead_CountsOnceAfterFinalBatch)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot = rx.InsertSlot(0);
    ASSERT_NE(nullptr, slot);
    slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot->held = 1;
    slot->wr_ctx = new BuildReadWrCtx(&g_dummy_alloc, static_cast<UrmaSocket *>(sock_.Get()), 0);
    MOCKER_CPP(&UrmaRxOps::FcTryPostReadChain).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    auto &stats = static_cast<SocketBase *>(sock_.Get())->GetStatistics();

    EXPECT_EQ(UBS_LATER_SEQ, rx.DataReadFinished(sock_, 0));
    EXPECT_EQ(URMA_RX_STS_READING, slot->rx_state.load());
    EXPECT_EQ(0u, stats.counters_[StatCounters::RX_PACKET_COUNT].load());
    EXPECT_EQ(0u, stats.counters_[StatCounters::LARGE_RX_COUNT].load());

    delete slot->wr_ctx;
    slot->wr_ctx = nullptr;
    slot->held = 1;
    EXPECT_EQ(UBS_OK, rx.DataReadFinished(sock_, 0));
    EXPECT_EQ(URMA_RX_STS_DATA_READY, slot->rx_state.load());
    EXPECT_EQ(1u, stats.counters_[StatCounters::RX_PACKET_COUNT].load());
    EXPECT_EQ(1u, stats.counters_[StatCounters::LARGE_RX_COUNT].load());

    EXPECT_EQ(UBS_ERROR, rx.DataReadFinished(sock_, 0));
    EXPECT_EQ(1u, stats.counters_[StatCounters::RX_PACKET_COUNT].load());
    EXPECT_EQ(1u, stats.counters_[StatCounters::LARGE_RX_COUNT].load());
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, DataReadFinished_SeqNotConsumed_ReturnsLaterSeq)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    rx.consume_seq_no_.store(3, std::memory_order_relaxed);
    auto *slot = rx.InsertSlot(7);
    ASSERT_NE(slot, nullptr);
    slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot->held = 1; /* 模拟已提交的 READ 批: CQE 归还该批信用 */

    auto result = rx.DataReadFinished(sock_, 7);
    EXPECT_EQ(UBS_LATER_SEQ, result);
    EXPECT_EQ(URMA_RX_STS_DATA_READY, slot->rx_state.load());
    GlobalMockObject::verify();
}

/*
 * Regression for the READ completion token wrap: SenderCRContext::seq_no only carries the low
 * URMA_SEQ_WIRE_BITS of the 64-bit slot sequence. Once seq_gen_ reaches 2^23 the token wraps to 0,
 * so ProcessDataReadFinished / FcAbortRead must re-expand it through RecoverSeqNo (the same rule used
 * for wire messages) before matching a slot. A wrapped token must hit the in-flight slot exactly
 * once, must never match another epoch, and a duplicate completion must not release the slot twice.
 */
TEST_F(UrmaDataRxTest, ReadCompletionAboveThirtyBitsMatchesSlotByCompletionToken)
{
    constexpr uint64_t WRAP_POINT = URMA_SEQ_WIRE_MOD; /* first seq the 23-bit token truncates */

    /* Half-space expansion anchored at the consumer cursor: a zero token on the boundary stays in
     * the current epoch, a value behind consumed is returned as-is, and an early next-epoch token
     * whose candidate lags by more than half rolls forward. */
    EXPECT_EQ(WRAP_POINT, UrmaRxOps::RecoverSeqNo(0, WRAP_POINT));
    EXPECT_EQ(WRAP_POINT + 50, UrmaRxOps::RecoverSeqNo(50, WRAP_POINT + 100));
    EXPECT_EQ(3ULL * WRAP_POINT + 10, UrmaRxOps::RecoverSeqNo(10, 3ULL * WRAP_POINT - 50));

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    rx.consume_seq_no_.store(WRAP_POINT, std::memory_order_release);

    /* Two in-flight READ slots above 2^23; their completion tokens carry only low bits 0 and 1. */
    auto *head_slot = rx.InsertSlot(WRAP_POINT);
    auto *next_slot = rx.InsertSlot(WRAP_POINT + 1);
    ASSERT_NE(head_slot, nullptr);
    ASSERT_NE(next_slot, nullptr);
    head_slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    next_slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    head_slot->held = 1;
    next_slot->held = 1;

    /* token 1 expands to WRAP_POINT+1 and completes only that slot; the head slot stays READING. */
    EXPECT_EQ(UBS_LATER_SEQ, rx.DataReadFinished(sock_, 1));
    EXPECT_EQ(URMA_RX_STS_READING, head_slot->rx_state.load());
    EXPECT_EQ(URMA_RX_STS_DATA_READY, next_slot->rx_state.load());

    /* token 0 expands to WRAP_POINT (== consumed) and completes the head slot exactly once. */
    EXPECT_EQ(UBS_OK, rx.DataReadFinished(sock_, 0));
    EXPECT_EQ(URMA_RX_STS_DATA_READY, head_slot->rx_state.load());

    /* Duplicate completion for the same token is rejected: the slot is no longer READING, so the
     * eventual Release/DecRef/delete can only run once per pending READ. */
    EXPECT_EQ(UBS_ERROR, rx.DataReadFinished(sock_, 0));
    GlobalMockObject::verify();
}

/* Error CQEs carry the same truncated token: FcAbortRead must re-expand it to tear down a READ
 * chain whose slot sequence is already above the wrap point, otherwise its batch credits leak. */
TEST_F(UrmaDataRxTest, FcAbortReadAboveWrapFindsSlotByCompletionToken)
{
    constexpr uint64_t WRAP_POINT = URMA_SEQ_WIRE_MOD;

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    rx.consume_seq_no_.store(WRAP_POINT, std::memory_order_release);
    auto *slot = rx.InsertSlot(WRAP_POINT + 5);
    ASSERT_NE(slot, nullptr);
    slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);

    /* The error CQE only carries the low 23 bits (= 5); expansion must resolve the full seq. */
    rx.FcAbortRead(5);

    EXPECT_EQ(nullptr, rx.FindSlot(WRAP_POINT + 5));
    GlobalMockObject::verify();
}

/*
 * Dispatcher (QueueRxDispatcher) mode: poller-side entries only enqueue + wake (UBS_DEFERRED);
 * ReadV drains the queue and performs the real processing on the consumer thread.
 */
class UrmaDataRxDispatcherTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;

        memset(g_recv_buf, 0, BUF_SIZE);

        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_recv_buf);
        {
            urma_sock->send_buf_ = UrmaSockBufPtr(new UrmaSockRingBuf(BUF_SIZE));
            urma_sock->send_buf_addr_ = reinterpret_cast<uintptr_t>(g_recv_buf);
        }
        urma_sock->conn_buf_size_ = static_cast<uint32_t>(BUF_SIZE);
        sock_ = RefConvert<UrmaSocket, Socket>(urma_sock);

        saved_mode_ = UrmaSetting::UBS_EPOLL_MODE;
        UrmaSetting::UBS_EPOLL_MODE = EPOLL;

        MOCKER(::eventfd_write).stubs().will(returnValue(0));
        MOCKER(::eventfd).stubs().will(returnValue(42));
        MOCKER_CPP(&UrmaRxOps::ResponseCtrlMessage).stubs().will(returnValue(static_cast<int32_t>(UBS_OK)));
        MOCKER_CPP(&UrmaBackend::GetAllocator).stubs().will(returnValue(&g_dummy_alloc));
    }

    void TearDown() override
    {
        UrmaSetting::UBS_EPOLL_MODE = saved_mode_;
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        sock_ = nullptr;
    }

    EpollHandleMode saved_mode_;
    SocketPtr sock_{nullptr};
};

TEST_F(UrmaDataRxDispatcherTest, DataReached_DefersAndLeavesSlotIdle)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;

    auto result = rx.DataReached(sock_, 0, imm.data);
    EXPECT_EQ(UBS_DEFERRED, result);
    /* poller side never creates the slot: state machine is advanced only by the ReadV drain */
    EXPECT_EQ(rx.FindSlot(0), nullptr);
}

TEST_F(UrmaDataRxDispatcherTest, DataReadFinished_DefersReturnsDeferred)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    auto result = rx.DataReadFinished(sock_, 0);
    EXPECT_EQ(UBS_DEFERRED, result);

    /* drain runs on ReadV; the deferred event has no READING slot, so ReadV yields EAGAIN */
    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    errno = 0;
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaDataRxDispatcherTest, ReadV_DrainsDeferredInlineMessage_ReturnsData)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t body_size = 10;
    const uint32_t buf_unit = 1;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl->head.data_count = body_size;
    ctrl->head.sequence_no = 0; /* seq re-read by the drain from recv_buf */
    const char test_data[] = "0123456789";
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), test_data, body_size);

    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = buf_unit;

    ASSERT_EQ(UBS_DEFERRED, rx.DataReached(sock_, 0, imm.data));
    ASSERT_EQ(rx.FindSlot(0), nullptr);

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(body_size, ret);
    EXPECT_EQ(0, memcmp(buf, test_data, body_size));
}

TEST_F(UrmaDataRxDispatcherTest, ReadV_DrainsMultipleDeferredMessages_InOrder)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    const uint32_t buf_unit1 = 1;
    const uint32_t buf_unit2 = 2;
    auto *ctrl1 = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit1 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl1->head.data_count = 5;
    ctrl1->head.sequence_no = 0;
    memcpy((reinterpret_cast<char *>(ctrl1) + URMA_INLINE_MESSAGE_CTRL_COST), "hello", 5);
    WriteImmData imm1;
    imm1.ubsocket.opcode = WRITE_IN_BAND;
    imm1.ubsocket.buffer_offset = buf_unit1;

    auto *ctrl2 = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + buf_unit2 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl2->head.data_count = 5;
    ctrl2->head.sequence_no = 1;
    memcpy((reinterpret_cast<char *>(ctrl2) + URMA_INLINE_MESSAGE_CTRL_COST), "world", 5);
    WriteImmData imm2;
    imm2.ubsocket.opcode = WRITE_IN_BAND;
    imm2.ubsocket.buffer_offset = buf_unit2;

    ASSERT_EQ(UBS_DEFERRED, rx.DataReached(sock_, 0, imm1.data));
    ASSERT_EQ(UBS_DEFERRED, rx.DataReached(sock_, 1, imm2.data));

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    auto ret = rx.ReadV(sock_, &iov, 1, 0);
    EXPECT_EQ(10, ret);
    EXPECT_EQ(0, memcmp(buf, "helloworld", 10));
}

TEST_F(UrmaDataRxDispatcherTest, ReadV_NoDataThenDeferredData_ReturnsEagainThenPayload)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[64] = {};
    struct iovec iov = {buf, sizeof(buf)};
    errno = 0;
    EXPECT_EQ(-1, rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);

    const uint32_t bufUnit = 1;
    const char testData[] = "0123456789";
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + bufUnit * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    ctrl->head.data_count = sizeof(testData) - 1;
    ctrl->head.sequence_no = 0;
    std::copy_n(testData, sizeof(testData) - 1, (reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST));
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = bufUnit;
    ASSERT_EQ(UBS_DEFERRED, rx.DataReached(sock_, 0, imm.data));

    EXPECT_EQ(static_cast<ssize_t>(sizeof(testData) - 1), rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(0, memcmp(buf, testData, sizeof(testData) - 1));
}

TEST_F(UrmaDataRxTest, ReadV_BlockingFd_NoDataReturnsEagainThenReceivesPayload)
{
    int fdPair[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fdPair));
    auto closeFds = MakeScopeExit([&]() {
        ::syscall(SYS_close, fdPair[0]);
        ::syscall(SYS_close, fdPair[1]);
    });
    ASSERT_EQ(0, ::fcntl(fdPair[0], F_GETFL, 0) & O_NONBLOCK);
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock_);
    urmaSock->raw_socket_ = fdPair[0];
    UrmaRxOps rx(fdPair[0], 0, MakeSlotQueue());
    uint8_t buf[64] = {};
    struct iovec iov = {buf, sizeof(buf)};

    errno = 0;
    EXPECT_EQ(-1, rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);

    const char testData[] = "0123456789";
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    ctrl->head.data_count = sizeof(testData) - 1;
    std::copy_n(testData, sizeof(testData) - 1, (reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST));
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));
    urmaSock->NotifySocketReadable();

    EXPECT_EQ(static_cast<ssize_t>(sizeof(testData) - 1), rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(0, memcmp(buf, testData, sizeof(testData) - 1));
}

TEST_F(UrmaDataRxTest, ReadV_LocalClose_ReturnsEbadf)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    sock_->State(SOCK_STAT_CLOSE);
    sock_->OnLocalClose();
    uint8_t buf[64] = {};
    struct iovec iov = {buf, sizeof(buf)};

    errno = 0;
    EXPECT_EQ(-1, rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(EBADF, errno);
}

TEST_F(UrmaDataRxTest, ReadV_NoData_ClearsReachEpollIn)
{
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    urma_sock->SetEvents(EPOLLIN); /* 模拟已注册 EPOLLIN */
    urma_sock->SetReachEpollEvents(EPOLLIN);
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[128];
    struct iovec iov {
        buf, sizeof(buf)
    };
    errno = 0;
    EXPECT_EQ(-1, rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);
    /* 无数据：EPOLLIN 达位被清，LT 不再空转 */
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents() & EPOLLIN);
}

TEST_F(UrmaDataRxTest, ReadV_ConsumeAll_ClearsReachEpollIn)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    const uint32_t body_size = 10;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    ctrl->head.data_count = body_size;
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), "0123456789", body_size);
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));

    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    urma_sock->SetEvents(EPOLLIN);
    urma_sock->SetReachEpollEvents(EPOLLIN);

    uint8_t buf[64] = {};
    struct iovec iov {
        buf, sizeof(buf)
    };
    EXPECT_EQ(static_cast<ssize_t>(body_size), rx.ReadV(sock_, &iov, 1, 0));
    /* 一次读完：EPOLLIN 达位被清 */
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents() & EPOLLIN);
}

TEST_F(UrmaDataRxTest, ReadV_PartialRead_KeepsReachEpollIn)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    const uint32_t body_size = 20;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    ctrl->head.data_count = body_size;
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), "0123456789ABCDEFGHIJ", body_size);
    WriteImmData imm;
    imm.ubsocket.opcode = WRITE_IN_BAND;
    imm.ubsocket.buffer_offset = CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, imm.data));

    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    urma_sock->SetEvents(EPOLLIN);
    urma_sock->SetReachEpollEvents(EPOLLIN);

    uint8_t buf[10] = {};
    struct iovec iov {
        buf, sizeof(buf)
    };
    EXPECT_EQ(10, rx.ReadV(sock_, &iov, 1, 0));
    /* 剩余数据未读完：EPOLLIN 达位经复查补灌保留（LT 持续上报直至读完） */
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLIN);
}

TEST_F(UrmaDataRxTest, ReadV_DontWait_ReturnsEagainWithoutWaiting)
{
    int fd_pair[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fd_pair));

    UrmaRxOps rx(fd_pair[0], 0, MakeSlotQueue());
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    urma_sock->raw_socket_ = fd_pair[0]; /* real blocking fd with MSG_DONTWAIT */

    uint8_t buf[64] = {};
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);

    errno = 0;
    ssize_t ret = rx.ReadV(sock_, &iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK | UBS_IO_FLAG_DONT_WAIT);

    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);

    ASSERT_EQ(0, ::close(fd_pair[0]));
    ASSERT_EQ(0, ::close(fd_pair[1]));
}

/* ===================== CLOSE opcode 的 ReadV 语义 ===================== */

/* graceful CLOSE 到达且无数据: readv 返回 0 (对齐 TCP EOF) */
TEST_F(UrmaDataRxTest, ReadV_PeerClosedNoData_ReturnsZeroEof)
{
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    WriteImmData imm;
    imm.ubsocket.opcode = CLOSE;
    urma_sock->HandleRecvCqe(imm);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[64] = {};
    struct iovec iov {
        buf, sizeof(buf)
    };
    errno = 0;
    EXPECT_EQ(0, rx.ReadV(sock_, &iov, 1, 0));
}

/* 有序关闭: CLOSE 前有滞留数据 — 先读尽数据, 再收 EOF (对齐 TCP FIN 语义) */
TEST_F(UrmaDataRxTest, ReadV_PeerClosedWithData_DrainsInOrderThenEof)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());

    /* 数据先到 (seq 0) */
    const uint32_t body_size = 10;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    ctrl->head.data_count = body_size;
    memcpy((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), "0123456789", body_size);
    WriteImmData data_imm;
    data_imm.ubsocket.opcode = WRITE_IN_BAND;
    data_imm.ubsocket.buffer_offset = CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    ASSERT_EQ(UBS_OK, rx.DataReached(sock_, 0, data_imm.data));

    /* CLOSE 后到 (RDMA 队列有序, 必然排在数据之后) */
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    WriteImmData close_imm;
    close_imm.ubsocket.opcode = CLOSE;
    urma_sock->HandleRecvCqe(close_imm);

    uint8_t buf[64] = {};
    struct iovec iov {
        buf, sizeof(buf)
    };
    EXPECT_EQ(static_cast<ssize_t>(body_size), rx.ReadV(sock_, &iov, 1, 0)); /* 先读尽滞留数据 */
    EXPECT_EQ(0, memcmp(buf, "0123456789", body_size));

    errno = 0;
    EXPECT_EQ(0, rx.ReadV(sock_, &iov, 1, 0)); /* 数据排空后 EOF */
}

/* 错误 CQE (reset) 路径: readv 返回 -1/ECONNRESET, 不误报 EOF */
TEST_F(UrmaDataRxTest, ReadV_PeerReset_ReturnsEconnreset)
{
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock_);
    urma_sock->OnPeerReset();

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t buf[64] = {};
    struct iovec iov {
        buf, sizeof(buf)
    };
    errno = 0;
    EXPECT_EQ(-1, rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(ECONNRESET, errno);
}

/*
 * Slot array semantics: an entry is addressed by seq_no & mask_ (ArraySlotQueue) and is occupied while
 * its state is not IDLE, so a claimed (still IDLE) entry is invisible to lookups until it is
 * published, and vacating an entry never frees memory.
 */
TEST_F(UrmaDataRxTest, SlotArray_ClaimLookupResetAndRetireInOrder)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    /* The array covers the in-flight window and its entry count is a power of two. */
    const ArraySlotQueue &store = ArrayStore(rx);
    EXPECT_GE(store.count_, static_cast<uint64_t>(UrmaSetting::UBS_RX_MAX_IN_FLIGHT));
    EXPECT_EQ(0ULL, store.count_ & (store.count_ - 1));
    EXPECT_EQ(store.count_ - 1, store.mask_);
    EXPECT_EQ(nullptr, rx.HeadSlot());

    auto *slot2 = rx.InsertSlot(2);
    auto *slot0 = rx.InsertSlot(0);
    auto *slot1 = rx.InsertSlot(1);
    ASSERT_NE(nullptr, slot0);
    ASSERT_NE(nullptr, slot1);
    ASSERT_NE(nullptr, slot2);
    /* A freshly claimed entry is still IDLE, so no lookup sees it yet. */
    EXPECT_EQ(nullptr, rx.FindSlot(1));
    EXPECT_EQ(nullptr, rx.HeadSlot());
    slot0->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot1->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot2->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    EXPECT_EQ(slot0, rx.HeadSlot());
    EXPECT_EQ(slot1, rx.FindSlot(1));
    /* Claiming an occupied sequence again hands the very same entry back. */
    EXPECT_EQ(slot1, rx.InsertSlot(1));
    EXPECT_EQ(nullptr, rx.FindSlot(3));
    /* Sequences one array apart share an entry: the second claim is refused while the first one
     * still occupies it. */
    EXPECT_EQ(nullptr, rx.InsertSlot(1 + store.count_));

    rx.ResetSlot(*slot1);
    EXPECT_EQ(nullptr, rx.FindSlot(1));
    /* The vacated entry is reusable in place. */
    EXPECT_EQ(slot1, rx.InsertSlot(1));
    EXPECT_EQ(nullptr, rx.FindSlot(1));
    slot1->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    EXPECT_EQ(slot1, rx.FindSlot(1));

    /* Only the entry at the consume cursor may be retired. */
    rx.RetireSlot(*slot2);
    EXPECT_EQ(slot2, rx.FindSlot(2));
    EXPECT_EQ(0ULL, rx.consume_seq_no_.load());
    rx.RetireSlot(*slot0);
    EXPECT_EQ(nullptr, rx.FindSlot(0));
    EXPECT_EQ(1ULL, rx.consume_seq_no_.load());
    EXPECT_EQ(slot1, rx.HeadSlot());
    rx.RetireSlot(*slot1);
    EXPECT_EQ(slot2, rx.HeadSlot());
    EXPECT_EQ(2ULL, rx.consume_seq_no_.load());
    rx.ReleaseAllSlots();
    EXPECT_EQ(nullptr, rx.HeadSlot());
}

TEST_F(UrmaDataRxTest, SlotArray_ReleaseAllVacatesEveryEntryWithoutMovingTheCursor)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot = rx.InsertSlot(4);
    ASSERT_NE(nullptr, slot);
    slot->rx_state.store(URMA_RX_STS_PARKED, std::memory_order_release);
    EXPECT_EQ(slot, rx.FindSlot(4));

    /* Releasing never advances the consume cursor and may be repeated. */
    rx.ReleaseAllSlots();
    EXPECT_EQ(nullptr, rx.FindSlot(4));
    EXPECT_EQ(0ULL, rx.consume_seq_no_.load());
    rx.ReleaseAllSlots();
    /* Every entry is vacant afterwards, so the same sequence can be claimed again. */
    EXPECT_EQ(slot, rx.InsertSlot(4));
    EXPECT_EQ(nullptr, rx.HeadSlot());
}

/* Allocation failure must leave the connection unable to receive instead of crashing: every
 * entry point tolerates the missing array. */
TEST_F(UrmaDataRxTest, SlotArray_AllocationFailureDisablesReceiving)
{
    MOCKER(posix_memalign).stubs().will(returnValue(ENOMEM));
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    EXPECT_EQ(nullptr, ArrayStore(rx).slots_);
    EXPECT_EQ(0ULL, ArrayStore(rx).count_);
    EXPECT_EQ(nullptr, rx.InsertSlot(0));
    EXPECT_EQ(nullptr, rx.FindSlot(0));
    EXPECT_EQ(nullptr, rx.HeadSlot());
    rx.FcAbortRead(0);
    rx.ReleaseAllSlots();
    GlobalMockObject::verify();
}

/*
 * Slot list semantics: a slot is a node taken from UrmaDataSlotPool, kept on a sorted
 * per-connection chain. Lookups and updates match the array layout; the difference is that
 * distant sequences never share storage, while a vacated node serves a later sequence.
 */
TEST_F(UrmaDataRxListTest, SlotList_ClaimLookupResetAndRetireInOrder)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    EXPECT_EQ(nullptr, rx.HeadSlot());

    auto *slot2 = rx.InsertSlot(2);
    auto *slot0 = rx.InsertSlot(0);
    auto *slot1 = rx.InsertSlot(1);
    ASSERT_NE(nullptr, slot0);
    ASSERT_NE(nullptr, slot1);
    ASSERT_NE(nullptr, slot2);
    /* A freshly claimed node is still IDLE, so no lookup sees it yet. */
    EXPECT_EQ(nullptr, rx.FindSlot(1));
    slot0->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot1->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    slot2->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    EXPECT_EQ(slot0, rx.HeadSlot());
    EXPECT_EQ(slot1, rx.FindSlot(1));
    /* Claiming an occupied sequence again hands the very same node back. */
    EXPECT_EQ(slot1, rx.InsertSlot(1));
    EXPECT_EQ(nullptr, rx.FindSlot(3));
    /* Unlike the array, distant sequences never share storage. */
    ASSERT_NE(nullptr, rx.InsertSlot(1 + UrmaSetting::UBS_RX_MAX_IN_FLIGHT));

    rx.ResetSlot(*slot1);
    EXPECT_EQ(nullptr, rx.FindSlot(1));
    /* A removed sequence can be claimed again and gets a node again. */
    ASSERT_NE(nullptr, rx.InsertSlot(1));
    EXPECT_EQ(nullptr, rx.FindSlot(1));

    /* Only the node at the consume cursor may be retired. */
    rx.RetireSlot(*slot2);
    EXPECT_EQ(slot2, rx.FindSlot(2));
    EXPECT_EQ(0ULL, rx.consume_seq_no_.load());
    rx.RetireSlot(*slot0);
    EXPECT_EQ(nullptr, rx.FindSlot(0));
    EXPECT_EQ(1ULL, rx.consume_seq_no_.load());
    rx.ReleaseAllSlots();
    EXPECT_EQ(nullptr, rx.HeadSlot());
    EXPECT_EQ(nullptr, rx.FindSlot(2));
}

TEST_F(UrmaDataRxListTest, SlotList_ReleaseAllVacatesEveryNodeWithoutMovingTheCursor)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot = rx.InsertSlot(4);
    ASSERT_NE(nullptr, slot);
    slot->rx_state.store(URMA_RX_STS_PARKED, std::memory_order_release);
    EXPECT_EQ(slot, rx.FindSlot(4));

    /* Releasing never advances the consume cursor and may be repeated. */
    rx.ReleaseAllSlots();
    EXPECT_EQ(nullptr, rx.FindSlot(4));
    EXPECT_EQ(0ULL, rx.consume_seq_no_.load());
    rx.ReleaseAllSlots();
    /* Every node is gone afterwards, so the same sequence can be claimed again. */
    ASSERT_NE(nullptr, rx.InsertSlot(4));
    EXPECT_EQ(nullptr, rx.HeadSlot());
}

TEST_F(UrmaDataRxListTest, SlotList_AbortReadVacatesInFlightNode)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot = rx.InsertSlot(7);
    ASSERT_NE(nullptr, slot);
    /* A claimed (unpublished) node is not in flight, so there is nothing to abort. */
    rx.FcAbortRead(7);
    slot->rx_state.store(URMA_RX_STS_PARKED, std::memory_order_release);
    rx.FcAbortRead(7);
    EXPECT_EQ(nullptr, rx.FindSlot(7));
    EXPECT_EQ(nullptr, rx.HeadSlot());
}

/*
 * A vacated node is not returned to UrmaDataSlotPool while the connection lives: the next sequence
 * takes it over. A pointer handed out by a lookup therefore stays within this connection's nodes,
 * and the nodes a connection holds are bounded by its sequences in flight.
 */
TEST_F(UrmaDataRxListTest, SlotList_VacatedNodeIsReusedForLaterSequences)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *slot0 = rx.InsertSlot(0);
    auto *slot1 = rx.InsertSlot(1);
    ASSERT_NE(nullptr, slot0);
    ASSERT_NE(nullptr, slot1);
    slot0->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    slot1->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);

    /* One node leaves through the consume cursor, the other through the failure path. */
    rx.RetireSlot(*slot0);
    rx.ResetSlot(*slot1);
    EXPECT_EQ(nullptr, rx.FindSlot(0));
    EXPECT_EQ(nullptr, rx.FindSlot(1));

    /* The node vacated first is taken first, so no new node is needed. */
    auto *slot5 = rx.InsertSlot(5);
    auto *slot6 = rx.InsertSlot(6);
    ASSERT_NE(nullptr, slot5);
    ASSERT_NE(nullptr, slot6);
    EXPECT_EQ(slot0, slot5);
    EXPECT_EQ(slot1, slot6);
    /* A reused node starts over: IDLE, bound to its new sequence and carrying nothing of the old one. */
    EXPECT_EQ(nullptr, rx.FindSlot(5));
    EXPECT_EQ(5ULL, slot5->seq_no);
    EXPECT_EQ(nullptr, slot5->data_block);
    EXPECT_EQ(0ULL, slot5->write_imm);
    slot5->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    EXPECT_EQ(slot5, rx.FindSlot(5));
    EXPECT_EQ(nullptr, rx.FindSlot(0));
    rx.ReleaseAllSlots();
}

TEST_F(UrmaDataRxTest, ConsumeBlockDataSupportsPartialAndFullReads)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    uint8_t source[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    Block block(reinterpret_cast<char *>(source), sizeof(source));
    block.nshared.store(2, std::memory_order_relaxed);
    DataSlot slot;
    slot.seq_no = 0;
    slot.data_block = &block;
    WriteImmData imm{PRE_WRITE, 0};
    slot.write_imm = imm.data;

    uint8_t first[5]{};
    struct iovec firstIov = {first, sizeof(first)};
    UrmaRxOps::IovWriter firstWriter{};
    firstWriter.iov = &firstIov;
    firstWriter.iovcnt = 1;
    EXPECT_FALSE(rx.ConsumeBlockData(sock_, slot, firstWriter, 0));
    EXPECT_EQ(5u, firstWriter.written);
    EXPECT_EQ(5u, rx.consume_offset_);

    uint8_t second[7]{};
    struct iovec secondIov = {second, sizeof(second)};
    UrmaRxOps::IovWriter secondWriter{};
    secondWriter.iov = &secondIov;
    secondWriter.iovcnt = 1;
    EXPECT_TRUE(rx.ConsumeBlockData(sock_, slot, secondWriter, 0));
    EXPECT_EQ(7u, secondWriter.written);
    EXPECT_EQ(0, std::memcmp(source, first, sizeof(first)));
    EXPECT_EQ(0, std::memcmp(source + sizeof(first), second, sizeof(second)));
    slot.data_block = nullptr;
}

TEST_F(UrmaDataRxTest, ConsumeBlockDataRejectsMissingBlock)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    uint8_t output[4]{};
    struct iovec iov = {output, sizeof(output)};
    UrmaRxOps::IovWriter writer{};
    writer.iov = &iov;
    writer.iovcnt = 1;
    EXPECT_FALSE(rx.ConsumeBlockData(sock_, slot, writer, 0));
}

TEST_F(UrmaDataRxTest, ConsumeInlineDataSupportsPartialAndFullReads)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm{WRITE_IN_BAND, 1};
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = 10;
    auto *body = g_recv_buf + CTRL_OFF1 + URMA_INLINE_MESSAGE_CTRL_COST;
    std::memcpy(body, "0123456789", 10);
    DataSlot slot;
    slot.seq_no = 0;
    slot.write_imm = imm.data;

    char first[4]{};
    struct iovec firstIov = {first, sizeof(first)};
    UrmaRxOps::IovWriter firstWriter{};
    firstWriter.iov = &firstIov;
    firstWriter.iovcnt = 1;
    EXPECT_FALSE(rx.ConsumeInlineData(sock_, slot, firstWriter, 0));
    EXPECT_EQ(4u, rx.consume_offset_);

    char second[6]{};
    struct iovec secondIov = {second, sizeof(second)};
    UrmaRxOps::IovWriter secondWriter{};
    secondWriter.iov = &secondIov;
    secondWriter.iovcnt = 1;
    EXPECT_TRUE(rx.ConsumeInlineData(sock_, slot, secondWriter, 0));
    EXPECT_EQ(std::string("0123"), std::string(first, sizeof(first)));
    EXPECT_EQ(std::string("456789"), std::string(second, sizeof(second)));
}

TEST_F(UrmaDataRxTest, TriggerPollInAndTraceTimeCoverStateTransitions)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    EXPECT_EQ(UBS_OK, rx.TriggerPollIn(sock_, 0));
    auto saved = ubsocket_prof_enabled;
    ubsocket_prof_enabled = 1;
    auto *slot = rx.InsertSlot(0);
    ASSERT_NE(nullptr, slot);
    slot->start_read_time = 1234;
    slot->rx_state.store(URMA_RX_STS_DATA_READY, std::memory_order_release);
    EXPECT_EQ(1234u, rx.CurrentTraceNsTime());
    slot->rx_state.store(URMA_RX_STS_READING, std::memory_order_release);
    EXPECT_EQ(0u, rx.CurrentTraceNsTime());
    ubsocket_prof_enabled = saved;
}

TEST_F(UrmaDataRxTest, AllocBlocksForRequestReturnsNullWhenAllocatorIsNotInitialized)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    EXPECT_EQ(nullptr, rx.AllocBlocksForReq(300));
}

TEST_F(UrmaDataRxTest, BuildReadWrsSplitsRemotePagesAcrossLocalBlocks)
{
    using GetLocalSeg = urma_target_seg_t *(UrmaIoBufferPool::*)(UrmaContextPtr, uintptr_t) const noexcept;
    MOCKER_CPP((static_cast<GetLocalSeg>(&UrmaIoBufferPool::get_local_target_seg)))
        .stubs()
        .will(returnValue(&g_target_seg));

    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = 2;
    auto *pages = reinterpret_cast<PageBufferInMessage *>(g_recv_buf + CTRL_OFF1 + sizeof(UrmaMessageHead));
    pages[0].addr = 0x1000;
    pages[0].size = 7;
    pages[1].addr = 0x2000;
    pages[1].size = 5;

    uint8_t localData1[8]{};
    uint8_t localData2[8]{};
    Block block1(reinterpret_cast<char *>(localData1), sizeof(localData1));
    Block block2(reinterpret_cast<char *>(localData2), sizeof(localData2));
    block1.SetNext(&block2);
    block1.nshared.store(100, std::memory_order_relaxed);
    block2.nshared.store(100, std::memory_order_relaxed);

    auto *urmaSocket = static_cast<UrmaSocket *>(sock_.Get());
    BuildReadWrCtx ctx{&g_dummy_alloc, urmaSocket, 123};
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    rx.BuildReadWrs(sock_, 2, CTRL_OFF1, &block1, ctx);

    ASSERT_EQ(3u, ctx.wrs.size());
    EXPECT_EQ(&ctx.wrs[1], ctx.wrs[0].next);
    EXPECT_EQ(&ctx.wrs[2], ctx.wrs[1].next);
    EXPECT_EQ(nullptr, ctx.wrs[2].next);
    EXPECT_EQ(123u, ctx.wrs[2].user_ctx);
    EXPECT_EQ(1u, ctx.wrs[2].flag.bs.complete_enable);
    EXPECT_EQ(12u, ctx.src_sges[0].len + ctx.src_sges[1].len + ctx.src_sges[2].len);
}

TEST_F(UrmaDataRxTest, IssueReadRequestAllocatesBlocksBuildsWrsAndPosts)
{
    using GetLocalSeg = urma_target_seg_t *(UrmaIoBufferPool::*)(UrmaContextPtr, uintptr_t) const noexcept;
    MOCKER_CPP((static_cast<GetLocalSeg>(&UrmaIoBufferPool::get_local_target_seg)))
        .stubs()
        .will(returnValue(&g_target_seg));

    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 104;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    g_dummy_alloc.options_ = options;
    ASSERT_EQ(UBS_OK, g_dummy_alloc.fixed_allocator_.Init(options));

    auto *urmaSocket = static_cast<UrmaSocket *>(sock_.Get());
    auto *rawJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    ASSERT_NE(nullptr, rawJetty);
    memset(rawJetty, 0, sizeof(UrmaJetty));
    rawJetty->ref_count_ = 1;
    /* UrmaJetty::PostSendWr rejects a null raw handle before reaching the mocked SDK entry. */
    static urma_jetty_t dummy_raw_jetty = {};
    rawJetty->raw_jetty_ = &dummy_raw_jetty;
    auto dedicated = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(rawJetty));
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicated);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostReadWrSuccess;

    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = 2;
    /* the sender stamps the control-message length it wrote (rounded up to the alloc unit) */
    message->head.message_size = static_cast<uint16_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    auto *pages = reinterpret_cast<PageBufferInMessage *>(g_recv_buf + CTRL_OFF1 + sizeof(UrmaMessageHead));
    pages[0].addr = 0x100000;
    pages[0].size = 5000;
    pages[1].addr = 0x200000;
    pages[1].size = 5000;

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    EXPECT_EQ(UBS_OK, rx.IssueReadRequest(sock_, 9, imm.data, slot));
    EXPECT_EQ(URMA_RX_STS_READING, slot.rx_state.load(std::memory_order_acquire));
    ASSERT_NE(nullptr, slot.data_block);
    EXPECT_NE(nullptr, slot.data_block->GetNext());

    SlotQueue::ReleaseBlockInSlot(slot);
    urmaSocket->jetty_ = nullptr;
    dedicated = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(rawJetty);
    UrmaApi::urma_post_jetty_send_wr_ptr = nullptr;
}

TEST_F(UrmaDataRxTest, IssueReadRequestRejectsZeroDataCount)
{
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = 0;
    message->head.message_size = static_cast<uint16_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    /* No descriptors at all cannot describe any payload: reject before touching the allocator. */
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 1, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
}

TEST_F(UrmaDataRxTest, IssueReadRequestRejectsDescriptorArrayBeyondMessageSize)
{
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = 4; /* 24 + 4 * 8 = 56 > 48 */
    message->head.message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead) + 3 * sizeof(PageBufferInMessage));

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    /* The descriptor array must fit the message the sender declared, not the whole conn-buf window:
     * a dedicated window is the entire ring, so a window-sized counter would parse other slots. */
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 2, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
}

TEST_F(UrmaDataRxTest, IssueReadRequestCapsDescriptorArrayAtResolvedWindow)
{
    /* The last alloc unit leaves a 128B window while the head claims a 512B message: the tighter of
     * (message_size, window) is the window, so an array that only fits message_size is rejected. */
    const size_t lastOff = BUF_SIZE - UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + lastOff);
    /* 20 descriptors need 24 + 20 * 8 = 184 bytes; the head claims a 512B message. */
    message->head.data_count = 20;
    message->head.message_size = static_cast<uint16_t>(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT * 4U);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, lastOff / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 3, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
}

/* ---------------- PRE_WRITE_COMPOSE slice-chain parsing ---------------- */

namespace {

constexpr uint64_t COMPOSE_TEST_OFFSET = 2 * UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;

void WriteComposeDataSlice(uint8_t *&p, uint32_t size, uint8_t next)
{
    ComposeDataSlice slice{};
    slice.size = static_cast<uint16_t>(size);
    slice.next_slice_type = next;
    std::memcpy(p, &slice, sizeof(slice));
    p += sizeof(slice);
    std::memset(p, 'd', size);
    p += size;
}

void WriteComposePtrSlice(uint8_t *&p, uint32_t size, uint8_t next)
{
    ComposePtrSlice slice{};
    slice.addr = 0x10000000UL + size;
    slice.size = size;
    slice.next_slice_type = next;
    std::memcpy(p, &slice, sizeof(slice));
    p += sizeof(slice);
}

/* Lays out head + body at COMPOSE_TEST_OFFSET; returns the number of message bytes. */
uint32_t BeginComposeMessage(UrmaMessageHead **head_out, uint8_t **body_out, uint32_t data_count, uint8_t first_type)
{
    std::memset(g_recv_buf + COMPOSE_TEST_OFFSET, 0, 256);
    auto *head = reinterpret_cast<UrmaMessageHead *>(g_recv_buf + COMPOSE_TEST_OFFSET);
    std::memset(head, 0, sizeof(*head));
    head->data_count = data_count;
    head->first_slice_type = first_type;
    *head_out = head;
    *body_out = g_recv_buf + COMPOSE_TEST_OFFSET + sizeof(UrmaMessageHead);
    return static_cast<uint32_t>(sizeof(UrmaMessageHead));
}

} // namespace

TEST_F(UrmaDataRxTest, ComposeParse_MixedChainMaterializesOffsets)
{
    UrmaMessageHead *head = nullptr;
    uint8_t *p = nullptr;
    BeginComposeMessage(&head, &p, 3, COMPOSE_SLICE_DATA);
    WriteComposeDataSlice(p, 40, COMPOSE_SLICE_PTR);
    WriteComposePtrSlice(p, 5000, COMPOSE_SLICE_DATA);
    WriteComposeDataSlice(p, 60, COMPOSE_SLICE_END);
    head->message_size = static_cast<uint16_t>(p - reinterpret_cast<uint8_t *>(head));

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *urma_sock = static_cast<UrmaSocket *>(sock_.Get());
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    ASSERT_EQ(UBS_OK, rx.ParseComposeSlices(sock_, urma_sock, 5, COMPOSE_TEST_OFFSET, parsed, total_logical));
    ASSERT_EQ(3U, parsed.size());
    EXPECT_EQ(5100U, total_logical);
    EXPECT_EQ(COMPOSE_SLICE_DATA, parsed[0].type);
    EXPECT_EQ(0U, parsed[0].logical_offset);
    EXPECT_EQ(COMPOSE_SLICE_PTR, parsed[1].type);
    EXPECT_EQ(40U, parsed[1].logical_offset);
    EXPECT_EQ(COMPOSE_SLICE_DATA, parsed[2].type);
    EXPECT_EQ(5040U, parsed[2].logical_offset);
}

TEST_F(UrmaDataRxTest, ComposeParse_RejectsTooSmallMessageSize)
{
    UrmaMessageHead *head = nullptr;
    uint8_t *p = nullptr;
    BeginComposeMessage(&head, &p, 1, COMPOSE_SLICE_DATA);
    head->message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead) - 1);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *urma_sock = static_cast<UrmaSocket *>(sock_.Get());
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    EXPECT_EQ(UBS_ERROR, rx.ParseComposeSlices(sock_, urma_sock, 5, COMPOSE_TEST_OFFSET, parsed, total_logical));
}

TEST_F(UrmaDataRxTest, ComposeParse_RejectsMessageCrossingRecvBufEnd)
{
    const uint64_t offset = BUF_SIZE - 8;
    auto *head = reinterpret_cast<UrmaMessageHead *>(g_recv_buf + offset);
    std::memset(head, 0, sizeof(*head));
    head->data_count = 1;
    head->first_slice_type = COMPOSE_SLICE_DATA;
    head->message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead));

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *urma_sock = static_cast<UrmaSocket *>(sock_.Get());
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    EXPECT_EQ(UBS_ERROR, rx.ParseComposeSlices(sock_, urma_sock, 5, offset, parsed, total_logical));
}

TEST_F(UrmaDataRxTest, ComposeParse_RejectsSliceBeyondMessageSize)
{
    UrmaMessageHead *head = nullptr;
    uint8_t *p = nullptr;
    BeginComposeMessage(&head, &p, 1, COMPOSE_SLICE_DATA);
    /* only 3 payload bytes are covered by message_size, but the slice header claims 100 */
    WriteComposeDataSlice(p, 100, COMPOSE_SLICE_END);
    head->message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead) + sizeof(ComposeDataSlice) + 3);

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *urma_sock = static_cast<UrmaSocket *>(sock_.Get());
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    EXPECT_EQ(UBS_ERROR, rx.ParseComposeSlices(sock_, urma_sock, 5, COMPOSE_TEST_OFFSET, parsed, total_logical));
}

TEST_F(UrmaDataRxTest, ComposeParse_RejectsZeroSliceCount)
{
    UrmaMessageHead *head = nullptr;
    uint8_t *p = nullptr;
    BeginComposeMessage(&head, &p, 0, COMPOSE_SLICE_DATA);
    head->message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead));

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    auto *urma_sock = static_cast<UrmaSocket *>(sock_.Get());
    std::vector<ComposeParsedSlice> parsed;
    size_t total_logical = 0;
    EXPECT_EQ(UBS_ERROR, rx.ParseComposeSlices(sock_, urma_sock, 5, COMPOSE_TEST_OFFSET, parsed, total_logical));
}

TEST_F(UrmaDataRxTest, ComposeMaterialize_RejectsInvalidLogicalSizeBeforeAllocation)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    std::vector<ComposeParsedSlice> parsed;
    std::vector<UrmaRxOps::ComposePtrSliceInfo> ptr_slices;

    EXPECT_EQ(UBS_ERROR, rx.MaterializeComposePayload(sock_, 5, slot, parsed, 0, ptr_slices));
    EXPECT_EQ(UBS_ERROR,
              rx.MaterializeComposePayload(sock_, 5, slot, parsed, URMA_COMPOSE_MAX_LOGICAL_BYTES + 1, ptr_slices));
    EXPECT_EQ(nullptr, slot.data_block);
}
/* ---- 17-bit conn-buf page index widening (was 16-bit) ---- */
TEST(UrmaSocketTypesWidenedIndex, ReceiverContextCarries17BitBufIndex)
{
    constexpr uint32_t kMaxIndex = (1U << 17) - 1U;
    ReceiverCRContext ctx(3U, kMaxIndex);
    EXPECT_EQ(1U, ctx.with_buf.use_buf);
    EXPECT_EQ(3U, ctx.with_buf.jfr_index);
    EXPECT_EQ(kMaxIndex, static_cast<uint32_t>(ctx.with_buf.buf_index));

    auto cmd = EpollDispatchCommandUnion::MakeDataReachedPool(ctx, true);
    EXPECT_EQ(EpollDispatchCommandType::DATA_REACHED_POOL, cmd.Type());
    EXPECT_TRUE(cmd.PoolReposted());
    ReceiverCRContext decoded = cmd.RecvCtx();
    EXPECT_EQ(1U, decoded.with_buf.use_buf);
    EXPECT_EQ(3U, decoded.with_buf.jfr_index);
    EXPECT_EQ(kMaxIndex, static_cast<uint32_t>(decoded.with_buf.buf_index));

    auto plain = EpollDispatchCommandUnion::MakeDataReachedPool(ctx, false);
    EXPECT_EQ(EpollDispatchCommandType::DATA_REACHED_POOL, plain.Type());
    EXPECT_FALSE(plain.PoolReposted());
    EXPECT_EQ(kMaxIndex, static_cast<uint32_t>(plain.RecvCtx().with_buf.buf_index));
}

TEST(UrmaSocketTypesWidenedIndex, WriteImmCarries17BitOffsetAnd7BitGen)
{
    constexpr uint64_t kMaxOffset = (1ULL << 17) - 1ULL;
    WriteImmData imm{static_cast<uint64_t>(WRITE_IN_BAND), kMaxOffset, 123, 456, 127};
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), imm.ubsocket.opcode);
    EXPECT_EQ(kMaxOffset, imm.ubsocket.buffer_offset);
    EXPECT_EQ(123U, imm.ubsocket.seq);
    EXPECT_EQ(456U, imm.ubsocket.fd);
    EXPECT_EQ(127U, imm.ubsocket.gen);
    EXPECT_EQ(0U, imm.ubsocket.reserved);
}

TEST(UrmaSocketTypesWidenedIndex, MessageHeadCarries17BitDataOffset)
{
    UrmaMessageHead head{};
    head.sequence_no = 0x7FFFFF;
    head.data_offset = static_cast<uint64_t>((1U << 17) - 1U);
    head.data_count = 0x3FFFF;
    head.opcode = static_cast<uint64_t>(WRITE_IN_BAND);
    head.first_slice_type = 0;
    EXPECT_EQ(0x7FFFFFU, static_cast<uint32_t>(head.sequence_no));
    EXPECT_EQ((1U << 17) - 1U, static_cast<uint32_t>(head.data_offset));
    EXPECT_EQ(0x3FFFFU, static_cast<uint32_t>(head.data_count));
    EXPECT_EQ(static_cast<uint32_t>(WRITE_IN_BAND), static_cast<uint32_t>(head.opcode));
    EXPECT_EQ(0U, static_cast<uint32_t>(head.first_slice_type));
}

namespace
{
static urma_status_t g_post_read_status = URMA_SUCCESS;
static uint32_t g_post_read_calls = 0;

/* SDK entry behind UrmaJetty::PostSendWr: counts every post (READ batch, ACK, NACK) and replays the status a
 * test chose. */
static urma_status_t ProbePostReadWr(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    ++g_post_read_calls;
    return g_post_read_status;
}

/* Same options as IssueReadRequestAllocatesBlocksBuildsWrsAndPosts (8KB mini blocks); Init is idempotent. */
static void InitDummyAllocatorOnce()
{
    static bool inited = false;
    if (inited) {
        return;
    }
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 104;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    options.expanded_callback = NoopExpandCallback;
    ASSERT_EQ(UBS_OK, g_dummy_alloc.fixed_allocator_.Init(options));
    g_dummy_alloc.options_ = options;
    inited = true;
}

/* Dedicated jetty whose SDK post entry is the probe; hand the returned storage to DetachProbeJetty. */
static UrmaJetty *AttachProbeJetty(const SocketPtr &sock)
{
    auto *rawJetty = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    if (rawJetty == nullptr) {
        return nullptr;
    }
    memset(rawJetty, 0, sizeof(UrmaJetty));
    rawJetty->ref_count_ = 1;
    static urma_jetty_t dummy_raw_jetty = {};
    rawJetty->raw_jetty_ = &dummy_raw_jetty;
    auto dedicated = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(rawJetty));
    auto *urmaSocket = static_cast<UrmaSocket *>(sock.Get());
    urmaSocket->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dedicated);
    UrmaApi::urma_post_jetty_send_wr_ptr = ProbePostReadWr;
    return rawJetty;
}

static void DetachProbeJetty(const SocketPtr &sock, UrmaJetty *rawJetty) noexcept
{
    static_cast<UrmaSocket *>(sock.Get())->jetty_ = nullptr;
    free(rawJetty);
    UrmaApi::urma_post_jetty_send_wr_ptr = nullptr;
}
} // namespace


TEST_F(UrmaDataRxDispatcherTest, PreWriteDescriptorTailOutsideReceiveRingRejectedBeforeImport)
{
    /* The sender declares a long message, but the table starts one unit before the receive ring ends. */
    const uint64_t tail_offset = BUF_SIZE - UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + tail_offset);
    message->head.sequence_no = 7;
    message->head.data_count = 20;
    message->head.message_size = 0xFFFF;
    auto *rawJetty = AttachProbeJetty(sock_);
    ASSERT_NE(nullptr, rawJetty);
    g_post_read_calls = 0;
    MOCKER_CPP(&allocator::FixedAllocator::BatchAllocateWithLinkList).expects(never());

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm{PRE_WRITE, tail_offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    ASSERT_EQ(UBS_DEFERRED, rx.DataReached(sock_, 7, imm.data));

    uint8_t sink[64] = {};
    struct iovec iov;
    iov.iov_base = sink;
    iov.iov_len = sizeof(sink);
    EXPECT_EQ(static_cast<ssize_t>(-1), rx.ReadV(sock_, &iov, 1, 0));
    EXPECT_EQ(nullptr, rx.FindSlot(7));
    EXPECT_EQ(0U, g_post_read_calls);
    DetachProbeJetty(sock_, rawJetty);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxDispatcherTest, PreWriteDescriptorTotalBytesOverflowRejected)
{
    InitDummyAllocatorOnce();
    /* The widest table a 64KB control message can carry; its byte total exceeds the 16-bit block-count range. */
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = (0xFFFF - sizeof(UrmaMessageHead)) / sizeof(PageBufferInMessage);
    message->head.message_size = 0xFFFF;
    auto *pages = reinterpret_cast<PageBufferInMessage *>(g_recv_buf + CTRL_OFF1 + sizeof(UrmaMessageHead));
    for (uint64_t i = 0; i < message->head.data_count; ++i) {
        pages[i].addr = 0x100000;
        pages[i].size = 0xFFFF;
    }
    auto *rawJetty = AttachProbeJetty(sock_);
    ASSERT_NE(nullptr, rawJetty);
    g_post_read_calls = 0;
    MOCKER_CPP(&allocator::FixedAllocator::BatchAllocateWithLinkList).expects(never());

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 7, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
    EXPECT_EQ(0U, g_post_read_calls);
    DetachProbeJetty(sock_, rawJetty);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxDispatcherTest, QueueCapacityTracksMaxInFlightAtInit)
{
    /* ARRAY storage sizes itself from the configured window; list storage grows on demand.
     * A valid larger window must not be rejected merely because the old default was 1024. */
    DataRxOps *ops = nullptr;
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateRxOps(SocketProtocol::URMA, sock_, ops));
    delete ops;

    const auto saved_in_flight = UrmaSetting::UBS_RX_MAX_IN_FLIGHT;
    auto restore_in_flight = MakeScopeExit([saved_in_flight]() {
        UrmaSetting::UBS_RX_MAX_IN_FLIGHT = saved_in_flight;
    });
    UrmaSetting::UBS_RX_MAX_IN_FLIGHT = 2048;

    ops = nullptr;
    EXPECT_EQ(UBS_OK, UrmaBackend::CreateRxOps(SocketProtocol::URMA, sock_, ops));
    EXPECT_NE(nullptr, ops);
    delete ops;
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxDispatcherTest, FullQueueNeverSilentlyDropsDataReached)
{
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    WriteImmData imm{WRITE_IN_BAND, 1};
    uint32_t queued = 0;
    while (queued < 4096 && rx.DataReached(sock_, queued, imm.data) == UBS_DEFERRED) {
        ++queued;
    }
    EXPECT_GT(queued, 0U);
    EXPECT_LT(queued, 4096U);
    /* The overflow must come back as an explicit failure, never as an accepted-but-lost event. */
    EXPECT_EQ(UBS_ERROR, rx.DataReached(sock_, queued, imm.data));
    MOCKER_CPP(&UrmaRxOps::ProcessDataReached)
        .expects(exactly(queued))
        .will(returnValue(static_cast<int>(UBS_OK)));

    uint8_t sink[16] = {};
    struct iovec iov;
    iov.iov_base = sink;
    iov.iov_len = sizeof(sink);
    rx.ReadV(sock_, &iov, 1, 0);
    GlobalMockObject::verify();
}


TEST_F(UrmaDataRxTest, IssueReadRequestRejectsTotalBytesOverflow)
{
    InitDummyAllocatorOnce();
    /* No wire-legal table overflows uint32_t, so the widest one is used to overflow the 16-bit block count. */
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf + CTRL_OFF1);
    message->head.data_count = (0xFFFF - sizeof(UrmaMessageHead)) / sizeof(PageBufferInMessage);
    message->head.message_size = 0xFFFF;
    auto *pages = reinterpret_cast<PageBufferInMessage *>(g_recv_buf + CTRL_OFF1 + sizeof(UrmaMessageHead));
    for (uint64_t i = 0; i < message->head.data_count; ++i) {
        pages[i].addr = 0x100000;
        pages[i].size = 0xFFFF;
    }
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, CTRL_OFF1 / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT};
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 0, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, AllocBlocksRejectsCountAboveUint16)
{
    InitDummyAllocatorOnce();
    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    const uint64_t block_capacity = g_dummy_alloc.get_mini_block_size() - sizeof(Block);
    const uint64_t overflow_bytes = block_capacity * UINT16_MAX + 1;
    MOCKER_CPP(&allocator::FixedAllocator::BatchAllocateWithLinkList).expects(never());

    EXPECT_EQ(nullptr, rx.AllocBlocksForReq(static_cast<uint32_t>(overflow_bytes)));
    GlobalMockObject::verify();
}

TEST_F(UrmaDataRxTest, IssueReadRequest_DescriptorSpanExceedsRecvBuffer_ReturnsError)
{
    InitDummyAllocatorOnce();
    auto *urmaSocket = static_cast<UrmaSocket *>(sock_.Get());
    urmaSocket->conn_buf_size_ = 4096;
    auto restore_buf_size = MakeScopeExit([urmaSocket]() {
        urmaSocket->conn_buf_size_ = static_cast<uint32_t>(BUF_SIZE);
    });
    /* Head + 600 descriptors needs 4824 bytes, past the 4096-byte receive window the table starts in. */
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_recv_buf);
    message->head.data_count = 600;
    message->head.message_size = 0xFFFF;
    auto *rawJetty = AttachProbeJetty(sock_);
    ASSERT_NE(nullptr, rawJetty);
    g_post_read_calls = 0;
    g_post_read_status = URMA_SUCCESS;
    MOCKER_CPP(&allocator::FixedAllocator::BatchAllocateWithLinkList).expects(never());

    UrmaRxOps rx(TEST_FD, 0, MakeSlotQueue());
    DataSlot slot;
    WriteImmData imm{PRE_WRITE, 0};
    EXPECT_EQ(UBS_ERROR, rx.IssueReadRequest(sock_, 0, imm.data, slot));
    EXPECT_EQ(nullptr, slot.data_block);
    EXPECT_EQ(nullptr, slot.wr_ctx);
    EXPECT_EQ(0U, g_post_read_calls);
    DetachProbeJetty(sock_, rawJetty);
    GlobalMockObject::verify();
}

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
#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mockcpp/mockcpp.hpp>
#include <string>
#include <thread>
#include <vector>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_logger.h"
#include "core/ubsocket_socket.h"
#include "core/urma/jetty/urma_jetty_dedicated.h"
#include "core/urma/tx_rx/urma_data_rx_ops.h"
#include "core/urma/tx_rx/urma_data_tx_ops.h"
#include "core/urma/tx_rx/urma_data_tx_plan.h"
#include "core/urma/tx_rx/urma_data_tx_preprocess.h"
#include "core/urma/tx_rx/urma_data_ring_buf.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_event_dispatch.h"
#include "core/urma/urma_io_buf_pool.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_types.h"
#include "core/urma/urma_wrapper.h"
#include "iobuf/ubsocket_iobuf.h"
#include "iobuf/ubsocket_zcopy_adapter.h"
#include "profiling/statistics/stat_data.h"
#include "under_api/dl_libc_api.h"
#include "under_api/urma/dl_urma_api.h"

#include "ubsocket_sock.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;
static constexpr uint64_t TEST_CAPACITY = 256;
static constexpr uint64_t TEST_CHUNK = UrmaSockBuf::kChunkSize;
static char g_mock_buf[256 * 1024];
static UrmaJetty *dummy_jetty_ = nullptr;      /* 文件级: 供匿名 namespace 助手函数共享 */
static UrmaDedicatedJettyPtr dummy_dedicated_; /* dummy 物理 jetty 的 wrapper */
static urma_target_seg_t g_test_seg{};         /* 供 send ring 分配 UT 使用 */

/* all-tiny compose batches never dereference the pool; a non-null pointer passes
 * Build's pool check */
UrmaIoBufferPool g_composePool;

static urma_status_t MockUrmaPostSendWrSuccess(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    return URMA_SUCCESS;
}
static urma_status_t MockUrmaPostRecvWrSuccess(urma_jetty_t *, urma_jfr_wr_t *, urma_jfr_wr_t **)
{
    return URMA_SUCCESS;
}
static void *MockDirectAllocate(size_t)
{
    return g_mock_buf;
}
static void MockDirectRelease(void *) {}

static std::function<void()> g_reuseControlSlot;
static UrmaSockRingBuf *g_releaseRing = nullptr;
static void ReleaseAndReuseControlSlot(uint64_t offset, uint64_t size)
{
    g_releaseRing->Release(offset, size);
    g_reuseControlSlot();
}

/* Build and install a send-buffer bundle for tests that drive the socket directly. */
static void AttachSendBuf(UrmaSocket *sock, UrmaSockBuf *ring, uintptr_t addr, urma_target_seg_t *seg = nullptr)
{
    sock->send_buf_ = UrmaSockBufPtr(ring);
    sock->send_buf_addr_ = addr;
    if (seg != nullptr) {
        sock->local_ctrl_target_seg_ = seg;
    }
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

class UrmaSocketTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        /* UT 直接调用 ubsocket_setsockopt/getsockopt/close/shutdown 等被劫持符号,
         * 其守卫含 !UBS_INITED 透传; 置 true 覆盖受管路径（与 ubsocket_sock_posix_test 一致） */
        GlobalSetting::UBS_INITED = true;
        LockRegistry::RegisterDefaultOps();
        ASSERT_EQ(0, ArraySet<Socket>::GetInstance().Init());
        ASSERT_EQ(UBS_OK, LibcApi::Load());
        UrmaSetting::Init();
        UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE = false;

        UrmaApi::urma_post_jetty_send_wr_ptr = MockUrmaPostSendWrSuccess;
        UrmaApi::urma_post_jetty_recv_wr_ptr = MockUrmaPostRecvWrSuccess;
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();

        UrmaApi::urma_post_jetty_send_wr_ptr = nullptr;
        UrmaApi::urma_post_jetty_recv_wr_ptr = nullptr;
    }
};

TEST_F(UrmaSocketTest, Construct_Destruct_NoCrash)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_EQ(TEST_FD, sock.Fd());
    EXPECT_EQ(SocketProtocol::URMA, sock.Type());
}

TEST_F(UrmaSocketTest, InitBufs_AllocateFail_ReturnsMallocFailed)
{
    /* Initialize no longer allocates the eventfd/ring buffers; the allocation moved to InitBufs.
     * Cover its failure path instead of the removed eventfd dependency. */
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(returnValue(static_cast<void *>(nullptr)));
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    ASSERT_NE(nullptr, sock.Get());
    EXPECT_EQ(UBS_MALLOC_FAILED, sock->InitBufs(16));
    GlobalMockObject::verify();
}

TEST_F(UrmaSocketTest, Initialize_Success_ReturnsOk)
{
    MOCKER_CPP(&UrmaIoBufferPool::direct_allocate).stubs().will(invoke(MockDirectAllocate));
    MOCKER_CPP(&UrmaIoBufferPool::direct_release).stubs().will(invoke(MockDirectRelease));
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    ASSERT_NE(nullptr, sock.Get());
    ock::ubs::Result ret = sock->Initialize();
    EXPECT_EQ(UBS_OK, ret);
    sock->UnInitialize();
    GlobalMockObject::verify();
}

TEST_F(UrmaSocketTest, IsBindRemote_DefaultFalse)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_FALSE(sock.IsBindRemote());
}

TEST_F(UrmaSocketTest, SetBindRemoteFlag_IsBindRemoteReturnsTrue)
{
    UrmaSocket sock(TEST_FD);
    sock.SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    EXPECT_TRUE(sock.IsBindRemote());
}

TEST_F(UrmaSocketTest, ReceiveHandlersDispatchAndNotifyForSuccessfulInlineData)
{
    MOCKER(eventfd_write).expects(never());
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->event_fd_ = 7;
    sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    sock->conn_buf_size_ = sizeof(g_mock_buf);
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_mock_buf);
    message->head.sequence_no = 123;

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    sock->rx_.rx_ops_ = &rxOps;
    MOCKER_CPP(&UrmaRxOps::ProcessDataReached)
        .expects(exactly(2))
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));
    MOCKER_CPP(&UrmaRxOps::ProcessDataReadFinished)
        .expects(once())
        .will(returnValue(static_cast<ock::ubs::Result>(UBS_OK)));

    sock->HandleRecvCqe(WriteImmData{PRE_WRITE, 0});
    EXPECT_FALSE(sock->socket_readable_ready_.load());
    sock->HandleRecvCqe(WriteImmData{WRITE_IN_BAND, 0});
    EXPECT_TRUE(sock->socket_readable_ready_.load());

    sock->socket_readable_ready_.store(false);
    sock->DataReadFinished(456);
    EXPECT_TRUE(sock->socket_readable_ready_.load());
    sock->rx_.rx_ops_ = nullptr;
    sock->event_fd_ = -1;
}

TEST_F(UrmaSocketTest, ReceiveHandlersAcceptDeferredAndErrorResults)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    sock->conn_buf_size_ = sizeof(g_mock_buf);
    auto *message = reinterpret_cast<UrmaCtrlMessage *>(g_mock_buf);
    message->head.sequence_no = 321;

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    sock->rx_.rx_ops_ = &rxOps;
    const ock::ubs::Result results[] = {UBS_LATER_SEQ, UBS_DEFERRED, UBS_ERROR};
    for (auto result : results) {
        SCOPED_TRACE(result);
        MOCKER(eventfd_write).expects(never());
        MOCKER_CPP(&UrmaRxOps::ProcessDataReached).expects(exactly(2)).will(returnValue(result));
        MOCKER_CPP(&UrmaRxOps::ProcessDataReadFinished).expects(once()).will(returnValue(result));
        sock->HandlePreWrite(WriteImmData{PRE_WRITE, 0});
        sock->HandleWriteInBand(WriteImmData{WRITE_IN_BAND, 0});
        sock->DataReadFinished(1);
        EXPECT_FALSE(sock->socket_readable_ready_.load());
        GlobalMockObject::verify();
    }
    sock->rx_.rx_ops_ = nullptr;
}

TEST_F(UrmaSocketTest, HandlePreWriteRejectsOffsetOutsideReceiveBuffer)
{
    UrmaSocket sock(TEST_FD);
    sock.conn_buf_size_ = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    sock.HandlePreWrite(WriteImmData{PRE_WRITE, 1});
}

TEST_F(UrmaSocketTest, SendAcknowledgementsReleaseAllocatedBuffer)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    UrmaSocket sock(TEST_FD);
    sock.event_fd_ = 8;
    sock.conn_buf_size_ = TEST_CAPACITY;
    auto rbTreeBuf = MakeRef<UrmaSockRbTreeBuf>(TEST_CAPACITY);
    AttachSendBuf(&sock, RefConvert<UrmaSockRbTreeBuf, UrmaSockBuf>(rbTreeBuf).Get(),
                  reinterpret_cast<uintptr_t>(g_mock_buf));

    /* An ack releases the slot only when it matches the stamp in the slot head; a data
     * message's user_ctx is a real pointer */
    Block block(nullptr, 0, 2); /* 2 initial refs: 1 held by sender + 1 by the in-flight slot */
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;

    constexpr uint64_t kPostWriteSeq = 100;
    uint64_t offset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    /* Sender-side stamping: seq/message_size/user_ctx all live in the slot head (a data
     * message's user_ctx is a real pointer) */
    auto *dataHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    dataHead->sequence_no = kPostWriteSeq;
    dataHead->message_size = TEST_CHUNK;
    dataHead->user_ctx = reinterpret_cast<uintptr_t>(refs);
    WriteImmData postAck{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    postAck.ubsocket.seq = kPostWriteSeq;
    sock.HandleRecvCqe(postAck);
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    EXPECT_EQ(1, block.nshared.load()); /* block_refs returned and deleted */
    EXPECT_EQ(0U, dataHead->user_ctx);  /* in-flight flag cleared; late ack dropped as slot idle */

    constexpr uint64_t kInBandSeq = 101;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    /* inline/ctrl message: user_ctx stamped with the sentinel, no block_refs */
    auto *ctrlHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    ctrlHead->sequence_no = kInBandSeq;
    ctrlHead->message_size = TEST_CHUNK;
    ctrlHead->user_ctx = URMA_INLINE_USER_CTX_SENTINEL;
    WriteImmData inBandAck{WRITE_IN_BAND_ACK, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    inBandAck.ubsocket.seq = kInBandSeq;
    sock.HandleRecvCqe(inBandAck);
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    EXPECT_EQ(0U, ctrlHead->user_ctx);
}

/* A peer-supplied ACK must never release a slot unless its offset addresses a whole control slot
 * inside the send ring AND the slot is in flight with a matching stamped seq; everything else is
 * dropped without touching send_buf_ accounting or block_refs. */
TEST_F(UrmaSocketTest, SendAcknowledgementsRejectMismatchedOffsetAndSeq)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    UrmaSocket sock(TEST_FD);
    sock.event_fd_ = 8;
    sock.conn_buf_size_ = TEST_CAPACITY;
    auto rbTreeBuf = MakeRef<UrmaSockRbTreeBuf>(TEST_CAPACITY);
    AttachSendBuf(&sock, RefConvert<UrmaSockRbTreeBuf, UrmaSockBuf>(rbTreeBuf).Get(),
                  reinterpret_cast<uintptr_t>(g_mock_buf));

    /* TEST_CAPACITY holds exactly 2 alloc units: slot 2 already starts at the end of the ring */
    const auto outOfRange = static_cast<uint32_t>(TEST_CAPACITY / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    /* Out-of-range offset: dropped, never accesses the send_buf slot via the offset */
    sock.HandleRecvCqe(WriteImmData{POST_WRITE, outOfRange});
    /* 0xFFFF is the wire maximum (16-bit field): 0xFFFF * unit is far beyond the ring */
    sock.HandleRecvCqe(WriteImmData{POST_WRITE, 0xFFFF});
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());

    /* Table-free dedup: identity lives in the slot head; an ack must hit both the
     * in-flight flag and the stamped seq */
    Block block(nullptr, 0, 2);
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;

    uint64_t offset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    constexpr uint64_t kSeq = 7;
    auto *head = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    head->sequence_no = kSeq;
    head->message_size = TEST_CHUNK;
    head->user_ctx = reinterpret_cast<uintptr_t>(refs);

    /* Seq mismatching the slot stamp: the stale ack is dropped and the slot stays
     * in flight (the real ack may still arrive later) */
    WriteImmData stale{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    stale.ubsocket.seq = kSeq + 1;
    sock.HandleRecvCqe(stale);
    /* Misrouted ack: a data slot (real pointer) receives WRITE_IN_BAND_ACK; dropped
     * defensively without touching memory */
    WriteImmData misplaced{WRITE_IN_BAND_ACK, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    misplaced.ubsocket.seq = kSeq;
    sock.HandleRecvCqe(misplaced);
    EXPECT_EQ(TEST_CAPACITY - TEST_CHUNK, sock.send_buf_->Available());
    EXPECT_EQ(2, block.nshared.load());

    /* Only an ack matching the stamp releases the slot */
    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = kSeq;
    sock.HandleRecvCqe(ack);
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    EXPECT_EQ(1, block.nshared.load());
}

TEST_F(UrmaSocketTest, HandlePostWritePreservesDescriptorsWhenReleasedSlotIsReused)
{
    constexpr uint64_t capacity = 131072;
    constexpr uint64_t messageSize = 384;
    const uint64_t newOffsets[] = {37632, 103936};
    const uint32_t affectedPages[] = {14, 30};
    for (size_t index = 0; index < 2; ++index) {
        const uint64_t newOffset = newOffsets[index];
        const uint32_t page = affectedPages[index];
        SCOPED_TRACE(page);
        const uint64_t oldOffset = newOffset + sizeof(UrmaMessageHead) + page * sizeof(PageBufferInMessage) -
                                   offsetof(UrmaMessageHead, ms_ctx);
        std::vector<uint64_t> storage(capacity / sizeof(uint64_t));
        Block block(nullptr, 0, 2);
        auto sock = MakeRef<UrmaSocket>(TEST_FD);
        sock->conn_buf_size_ = capacity;
        auto *ring = new UrmaSockRingBuf(capacity);
        AttachSendBuf(sock.Get(), new UrmaSockContinuousBuf(ring, reinterpret_cast<uintptr_t>(storage.data())),
                      reinterpret_cast<uintptr_t>(storage.data()));

        uint64_t offset = 0;
        ASSERT_TRUE(ring->Allocate(oldOffset, offset));
        ASSERT_TRUE(ring->Allocate(messageSize, offset));
        ASSERT_EQ(oldOffset, offset);
        ring->Release(0, oldOffset);
        const uint64_t remaining = capacity - oldOffset - messageSize;
        ASSERT_TRUE(ring->Allocate(remaining, offset));
        ring->Release(offset, remaining);
        ASSERT_TRUE(ring->Allocate(newOffset, offset));
        ASSERT_EQ(0U, offset);
        ring->Release(offset, newOffset);
        ASSERT_EQ(oldOffset - newOffset, ring->Available());

        auto *oldHead = reinterpret_cast<UrmaMessageHead *>(sock->send_buf_addr_ + oldOffset);
        auto *refs = new std::vector<BlockRef>(1);
        refs->front().block = &block;
        /* Sender-side stamping: seq/user_ctx/message_size all live in the slot head (the
         * head is written exclusively by the CPU; the ack DMA target has moved to the
         * landing area), so the ack is validated against slot content; even if the slot
         * is rewritten/reused by an ack, the block_refs stamped originally are released */
        constexpr uint64_t kSeq = 500;
        oldHead->sequence_no = kSeq;
        oldHead->message_size = messageSize;
        oldHead->user_ctx = reinterpret_cast<uintptr_t>(refs);
        PageBufferInMessage *pages = nullptr;
        g_reuseControlSlot = [&] {
            uint64_t reusedOffset = 0;
            ASSERT_TRUE(sock->send_buf_->Allocate(messageSize, reusedOffset));
            ASSERT_EQ(newOffset, reusedOffset);
            auto *newHead = reinterpret_cast<UrmaMessageHead *>(sock->send_buf_addr_ + reusedOffset);
            newHead->message_size = messageSize;
            newHead->data_count = 32;
            newHead->user_ctx = 0;
            pages = reinterpret_cast<PageBufferInMessage *>(newHead + 1);
            for (uint32_t i = 0; i < 32; ++i) {
                pages[i] = {0x21000000020UL + i * 65536UL, 65504};
            }
            EXPECT_EQ(reinterpret_cast<void *>(&oldHead->ms_ctx), reinterpret_cast<void *>(&pages[page]));
        };
        WriteImmData postAck{POST_WRITE, static_cast<uint32_t>(oldOffset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
        postAck.ubsocket.seq = kSeq;
        sock->HandlePostWrite(postAck);
        /* 槽位已由 HandlePostWrite 释放, 模拟唤醒后的下一次发送复用该槽位 */
        g_reuseControlSlot();
        g_reuseControlSlot = nullptr;
        g_releaseRing = nullptr;
        GlobalMockObject::verify();

        ASSERT_NE(nullptr, pages);
        for (uint32_t i = 0; i < 32; ++i) {
            EXPECT_EQ(0x21000000020UL + i * 65536UL, pages[i].addr);
            EXPECT_EQ(65504U, pages[i].size);
        }
        EXPECT_EQ(1, block.nshared.load());
        EXPECT_EQ(capacity - messageSize, sock->send_buf_->Available());
    }
}

/* 复现 282 连接全 mesh 压测 coredump 场景: 槽位复用后到达的迟到/重复回执。
 * 旧实现按槽位 head 盲释放 —— 回执 DMA 会把旧消息 head 写回已复用槽位, 导致已释放的
 * block_refs 被二次 delete (free(): invalid pointer) 且 RingBuf 记账双释放。
 * Table-free dedup: acks for slots already released (user_ctx cleared) are always
 * dropped; no double release, no second delete. */
TEST_F(UrmaSocketTest, StaleDuplicateAcksAreDroppedWithoutDoubleRelease)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    UrmaSocket sock(TEST_FD);
    sock.event_fd_ = 8;
    sock.conn_buf_size_ = TEST_CAPACITY;
    auto rbTreeBuf = MakeRef<UrmaSockRbTreeBuf>(TEST_CAPACITY);
    AttachSendBuf(&sock, RefConvert<UrmaSockRbTreeBuf, UrmaSockBuf>(rbTreeBuf).Get(),
                  reinterpret_cast<uintptr_t>(g_mock_buf));

    Block block(nullptr, 0, 2);
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;

    uint64_t offset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    constexpr uint64_t kSeq = 42;
    /* Sender-side stamping: identity lives in the slot head, no separate registry */
    auto *head = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    head->sequence_no = kSeq;
    head->message_size = TEST_CHUNK;
    head->user_ctx = reinterpret_cast<uintptr_t>(refs);

    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = kSeq;
    sock.HandleRecvCqe(ack);
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    EXPECT_EQ(1, block.nshared.load());

    /* Late/duplicate ack: the slot is released (user_ctx cleared) -> dropped by the
     * null-check, no memory touched */
    sock.HandleRecvCqe(ack);
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    EXPECT_EQ(1, block.nshared.load());
}

/*
 * Disconnect fallback: ReleasePendingTxMsgs (called in UnInitialize) takes the ring's
 * in-flight accounting window [reclaim, alloc) and walks the in-flight slots chained
 * by message_size, DecRef-ing and deleting the block_refs of data messages holding
 * real pointers (acks never arrive on an abnormal disconnect; without the fallback
 * they leak). Sentinels (inline/ctrl) and released slots (user_ctx=0) are never
 * dereferenced; ring accounting is not released per slot (slots go to the reaper
 * along with the whole send_buf).
 */
TEST_F(UrmaSocketTest, ReleasePendingTxMsgsReclaimsPendingBlockRefsAndSkipsSentinelAndIdleSlots)
{
    UrmaSocket sock(TEST_FD);
    /* The fallback walks the ring's accounting frontiers, so a ring allocator exposing
     * them is required */
    auto ringBuf = MakeRef<UrmaSockRingBuf>(TEST_CAPACITY);
    AttachSendBuf(&sock, RefConvert<UrmaSockRingBuf, UrmaSockBuf>(ringBuf).Get(),
                  reinterpret_cast<uintptr_t>(g_mock_buf));
    sock.conn_buf_size_ = TEST_CAPACITY;

    Block block(nullptr, 0, 2); /* 2 initial refs: 1 held by sender + 1 by the in-flight slot */
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;

    uint64_t inlineOffset = UINT64_MAX;
    uint64_t idleOffset = UINT64_MAX;
    uint64_t dataOffset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, inlineOffset));
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, idleOffset));
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, dataOffset));

    auto *inlineHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + inlineOffset);
    inlineHead->sequence_no = 1;
    inlineHead->message_size = TEST_CHUNK;
    /* inline/ctrl message: sentinel, the fallback must never dereference it */
    inlineHead->user_ctx = URMA_INLINE_USER_CTX_SENTINEL;
    auto *idleHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + idleOffset);
    idleHead->sequence_no = 2;
    idleHead->message_size = TEST_CHUNK;
    idleHead->user_ctx = 0; /* slot already released by an ack: skipped by the fallback */
    /* Data message placed at the chain tail: if the chained advance (message_size
     * rounded up to 64B chunks) breaks midway, the scan cannot reach it */
    auto *dataHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + dataOffset);
    dataHead->sequence_no = 3;
    dataHead->message_size = TEST_CHUNK;
    dataHead->user_ctx = reinterpret_cast<uintptr_t>(refs);

    sock.ReleasePendingTxMsgs();
    EXPECT_EQ(1, block.nshared.load()); /* in-flight block_refs returned and deleted */
    EXPECT_EQ(0U, UnpackUserCtx(dataHead->ms_ctx));
    /* The fallback only reclaims block_refs; slot accounting is not released per slot */
    EXPECT_EQ(TEST_CAPACITY - 3 * TEST_CHUNK, sock.send_buf_->Available());

    /* An ACK may be delivered after the disconnect fallback has already returned the
     * block refs.  The fallback clears user_ctx, so this late ACK must be a no-op:
     * neither the ring nor the refcount may be released a second time. */
    WriteImmData lateAck{POST_WRITE,
                         static_cast<uint32_t>(dataOffset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    lateAck.ubsocket.seq = 3;
    sock.HandlePostWrite(lateAck);
    EXPECT_EQ(1, block.nshared.load());
    EXPECT_EQ(TEST_CAPACITY - 3 * TEST_CHUNK, sock.send_buf_->Available());

    /* Re-entering the disconnect fallback has the same idempotency requirement. */
    sock.ReleasePendingTxMsgs();
    EXPECT_EQ(1, block.nshared.load());
    EXPECT_EQ(TEST_CAPACITY - 3 * TEST_CHUNK, sock.send_buf_->Available());
}

/*
 * Regression of the teardown coredump: a tx error path parks a LaterReleaseNode
 * inside the abandoned ring slot. The node parks past the slot head, so the head
 * must stay a walkable idle head {message_size, user_ctx=0} the whole time — the
 * walk reads it, chain-steps across and keeps reclaiming the in-flight data
 * message chained behind.
 */
TEST_F(UrmaSocketTest, ReleasePendingTxMsgsRestoresDeferredSlotsBeforeWalk)
{
    constexpr uint64_t capacity = 131072;
    constexpr uint64_t deferredOffset = 65536;
    UrmaSocket sock(TEST_FD);
    /* UrmaSockContinuousBuf takes ownership of the ring (deleted in ~UrmaSockContinuousBuf) */
    AttachSendBuf(&sock,
                  new UrmaSockContinuousBuf(new UrmaSockRingBuf(capacity), reinterpret_cast<uintptr_t>(g_mock_buf)),
                  reinterpret_cast<uintptr_t>(g_mock_buf));

    /* [0, 64KB): post-ack idle slots (user_ctx=0, valid message_size) — must be skipped */
    for (uint64_t off = 0; off < deferredOffset; off += TEST_CHUNK) {
        uint64_t slot = UINT64_MAX;
        ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, slot));
        ASSERT_EQ(off, slot);
        auto *head = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + slot);
        head->message_size = TEST_CHUNK;
        head->user_ctx = 0;
    }

    /* the abandoned slot: tx error path stamps user_ctx=0, then DeferRelease parks a
     * node past the slot head (the head itself must stay untouched and walkable) */
    uint64_t deferredSlot = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, deferredSlot));
    ASSERT_EQ(deferredOffset, deferredSlot);
    auto *deferredHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + deferredSlot);
    deferredHead->message_size = TEST_CHUNK;
    deferredHead->user_ctx = 0;
    sock.send_buf_->DeferRelease(deferredSlot, TEST_CHUNK);
    /* precondition: the parked node did NOT alias the head — it stays walkable */
    ASSERT_EQ(0U, UnpackUserCtx(deferredHead->ms_ctx));
    ASSERT_EQ(TEST_CHUNK, deferredHead->message_size);

    /* in-flight data message chained behind the deferred slot: acks never arrive */
    Block block(nullptr, 0, 2);
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;
    uint64_t dataSlot = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, dataSlot));
    ASSERT_EQ(deferredOffset + TEST_CHUNK, dataSlot);
    auto *dataHead = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + dataSlot);
    dataHead->message_size = TEST_CHUNK;
    dataHead->user_ctx = reinterpret_cast<uintptr_t>(refs);

    sock.ReleasePendingTxMsgs();
    /* the in-flight block_refs behind the deferred slot were reclaimed */
    EXPECT_EQ(1, block.nshared.load());
    /* the deferred slot head stayed a walkable idle head */
    EXPECT_EQ(0U, UnpackUserCtx(deferredHead->ms_ctx));
    EXPECT_EQ(TEST_CHUNK, deferredHead->message_size);
    /* flush released the deferred slot accounting; reclaim_tail_ stays at 0 */
    EXPECT_EQ(capacity - deferredOffset - 2 * TEST_CHUNK, sock.send_buf_->Available());
}

TEST_F(UrmaSocketTest, SegmentExchangeHelpersRejectMissingResourcesAndCommitPeer)
{
    UrmaSocket sock(TEST_FD);
    UrmaSockSegExInfo info{};
    EXPECT_EQ(UBS_ERROR, sock.BuildLocalSegExInfo(info));
    EXPECT_EQ(UBS_ERROR, sock.ImportPeerSegments(info));

    info.ex.my_recv_buf.buf = 202;
    info.ex.seg_token = 303;
    /* BindPeerInfo 使对端通告信息生效，但不打开发送闸门 */
    sock.BindPeerInfo(info.ex);
    EXPECT_EQ(202U, sock.rmt_recv_buf_addr_);
    EXPECT_EQ(303U, sock.remote_user_tseg.token_id);
    EXPECT_FALSE(sock.IsBindRemote());
    /* CommitRemotePeer 仅置 bind-remote（发送闸门），不再重复写对端信息 */
    sock.CommitRemotePeer(info);
    EXPECT_EQ(202U, sock.rmt_recv_buf_addr_);
    EXPECT_EQ(303U, sock.remote_user_tseg.token_id);
    EXPECT_TRUE(sock.IsBindRemote());
}

TEST_F(UrmaSocketTest, TransportModeMappingsCoverAllModes)
{
    EXPECT_EQ(URMA_TM_RM, UrmaTransModeOf(RM_CTP));
    EXPECT_EQ(URMA_TM_RM, UrmaTransModeOf(RM_TP));
    EXPECT_EQ(URMA_TM_RC, UrmaTransModeOf(RC_TP));
    EXPECT_EQ(URMA_CTP, UrmaTpTypeOf(RM_CTP));
    EXPECT_EQ(URMA_RTP, UrmaTpTypeOf(RM_TP));
    EXPECT_EQ(URMA_RTP, UrmaTpTypeOf(RC_TP));

    UrmaSocket sock(TEST_FD);
    sock.SetTransMode(RM_TP);
    EXPECT_EQ(URMA_TM_RM, sock.GetUrmaTransMode());
    EXPECT_EQ(URMA_RTP, sock.GetUrmaTpType());
    sock.SetTransMode(RC_TP);
    EXPECT_EQ(URMA_TM_RC, sock.GetUrmaTransMode());
    EXPECT_EQ(URMA_RTP, sock.GetUrmaTpType());
}

TEST_F(UrmaSocketTest, ResourceHelpersHandleMissingContextAndClearReferences)
{
    UrmaSocket sock(TEST_FD);
    EXPECT_EQ(UBS_ERROR, sock.CreateUrmaResources());

    auto device = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
    sock.context_ = MakeRef<UrmaContext>(nullptr, device, urma_eid_info_t{});
    sock.DestroyUrmaResources();
    EXPECT_EQ(nullptr, sock.context_.Get());
}

TEST_F(UrmaSocketTest, CreateUrmaResourcesFailsOnSelectJfcAndMissingJettyPool)
{
    UrmaSocket sock(TEST_FD);
    auto device = MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{});
    sock.context_ = MakeRef<UrmaContext>(nullptr, device, urma_eid_info_t{});
    const auto savedPollerSet = UrmaBackend::Instance().poller_set_;
    const auto savedJettyPool = UrmaBackend::Instance().jetty_pool_;
    UrmaBackend::Instance().poller_set_ = MakeRef<UrmaAggPollerSet>();

    /* SelectJfc failure is propagated before the jetty pool is touched. */
    MOCKER_CPP(&UrmaAggPollerSet::SelectJfc).expects(once()).will(returnValue(static_cast<int32_t>(UBS_ERROR)));
    EXPECT_EQ(UBS_ERROR, sock.CreateUrmaResources());
    EXPECT_EQ(nullptr, sock.jetty_.Get());
    GlobalMockObject::verify();

    /* Jetty pool not initialized: fail after SelectJfc succeeds. */
    MOCKER_CPP(&UrmaAggPollerSet::SelectJfc).expects(once()).will(returnValue(static_cast<int32_t>(UBS_OK)));
    UrmaBackend::Instance().jetty_pool_ = nullptr;
    EXPECT_EQ(UBS_ERROR, sock.CreateUrmaResources());
    EXPECT_EQ(nullptr, sock.jetty_.Get());
    GlobalMockObject::verify();

    UrmaBackend::Instance().poller_set_ = savedPollerSet;
    UrmaBackend::Instance().jetty_pool_ = savedJettyPool;
}

TEST_F(UrmaSocketTest, HandleRecvCqeCoversKeepAliveAndUnknownOpcodes)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    UrmaBackend::Instance().alive_manager_ = MakeRef<UrmaAliveManager>();
    sock->HandleRecvCqe(WriteImmData{KEEP_ALIVE_ACK, 0});
    sock->HandleRecvCqe(WriteImmData{static_cast<IOOpcode>(UINT8_MAX), 0});
    UrmaBackend::Instance().alive_manager_ = nullptr;
}

TEST_F(UrmaSocketTest, WriteV_NullIov_ReturnsEinval)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    errno = 0;
    int ret = sock->WriteV(RefConvert<UrmaSocket, Socket>(sock), nullptr, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EINVAL, errno);
    sock->UnInitialize();
}

TEST_F(UrmaSocketTest, WriteV_NotBound_ReturnsEnotconn)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    sock->Initialize();
    struct iovec iov;
    iov.iov_base = const_cast<char *>("test");
    iov.iov_len = 4;
    errno = 0;
    int ret = sock->WriteV(RefConvert<UrmaSocket, Socket>(sock), &iov, 1);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOTCONN, errno);
    sock->UnInitialize();
}

TEST_F(UrmaSocketTest, ReadV_NoRecvBuf_ReturnsEnotconn)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    struct iovec iov;
    iov.iov_base = const_cast<char *>("");
    iov.iov_len = 4;
    errno = 0;
    int ret = sock->ReadV(RefConvert<UrmaSocket, Socket>(sock), &iov, 1);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOTCONN, errno);
}

TEST_F(UrmaSocketTest, FetchAndReachEpollEvents_ClearsOnlyGivenBits)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->SetReachEpollEvents(EPOLLIN | EPOLLOUT);

    auto old = urma_sock->FetchAndReachEpollEvents(EPOLLIN);

    EXPECT_NE(0u, old & EPOLLIN);
    EXPECT_NE(0u, old & EPOLLOUT);
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents() & EPOLLIN);
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLOUT);
}

TEST_F(UrmaSocketTest, FetchAndReachEpollEvents_CleanBit_ReturnsZeroAndNoop)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->SetReachEpollEvents(0);

    auto old = urma_sock->FetchAndReachEpollEvents(EPOLLIN);

    EXPECT_EQ(0u, old);
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
}

namespace {
/* counts eventfd_write calls so tests can assert NotifyClosed woke the app */
static int g_eventfd_write_count = 0;

static int MockEventfdWriteCounting(int fd, uint64_t value)
{
    (void)fd;
    (void)value;
    g_eventfd_write_count++;
    return 0;
}

static urma_cr_t MakeErrorCr(urma_cr_status_t status, uint64_t user_ctx, uint8_t s_r)
{
    urma_cr_t cr = {};
    cr.status = status;
    cr.user_ctx = user_ctx;
    cr.flag.bs.s_r = s_r;
    cr.opcode = URMA_CR_OPC_WRITE_WITH_IMM;
    return cr;
}

/* 给测试 socket 挂空 jetty: 通过 CQE 入口 JettyReady() 资源就绪校验,
 * recv WR 回填动作由 SetUp 的 MockUrmaPostRecvWrSuccess 承接, 不触达真实硬件.
 * 定义见本文件后方 CLOSE opcode 用例块, 复用文件级 dummy_jetty_ */
static void AttachDummyJetty(const UrmaSocketPtr &sock);

static void DetachDummyJetty(const UrmaSocketPtr &sock)
{
    sock->jetty_ = nullptr;     /* 释放 socket 对抽象 jetty 的引用 */
    dummy_dedicated_ = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummy_jetty_);
    dummy_jetty_ = nullptr;
}

/* 捕获 ERROR 级日志通道, 断言"硬件假 CQE"不污染该通道, 而真实错误仍会落盘 */
static int g_errLogCount = 0;
static std::string g_lastErrLog;

static void CaptureErrLog(int level, const char *msg, const char *filename, int line)
{
    (void)filename;
    (void)line;
    if (level >= LEVEL_ERR) {
        g_errLogCount++;
        g_lastErrLog = (msg != nullptr) ? msg : "";
    }
}

class ScopedErrLogCapture {
public:
    ScopedErrLogCapture()
    {
        g_errLogCount = 0;
        g_lastErrLog.clear();
        Logger::Instance().SetExternalLogFunction(CaptureErrLog);
    }

    ~ScopedErrLogCapture()
    {
        Logger::Instance().SetExternalLogFunction(nullptr);
    }

    ScopedErrLogCapture(const ScopedErrLogCapture &) = delete;
    ScopedErrLogCapture &operator=(const ScopedErrLogCapture &) = delete;
};
} // namespace

/* With link switching disabled, receiver-side errors leave the socket open. */
TEST_F(UrmaSocketTest, HandleCqe_ConnectionError_ReceiverSide_LogsWithoutClosing)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->State(SOCK_STAT_ESTABLISHED);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
    AttachDummyJetty(urma_sock);

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));
    ScopedErrLogCapture capture;

    auto cr = MakeErrorCr(URMA_CR_REM_ACCESS_ABORT_ERR, ReceiverCRContext(0).value, 1);
    cr.imm_data = WriteImmData{CLOSE, 0, 0, TEST_FD, urma_sock->CqeGeneration()}.data;
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

    EXPECT_GE(g_errLogCount, 1);
    EXPECT_NE(std::string::npos, g_lastErrLog.find("Link switching is disabled"));
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, urma_sock->State());
    EXPECT_FALSE(urma_sock->IsPeerReset());
    EXPECT_FALSE(urma_sock->IsClosed());
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
    EXPECT_EQ(0, g_eventfd_write_count);

    DetachDummyJetty(urma_sock);
    GlobalMockObject::verify();
}

/* Sender-side error CQEs carry a SenderCRContext in user_ctx; the fd field locates the socket */
TEST_F(UrmaSocketTest, HandleCqe_ConnectionError_SenderSide_LogsWithoutClosing)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->State(SOCK_STAT_ESTABLISHED);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));
    ScopedErrLogCapture capture;

    SenderCRContext ctx{READ_DATA_REQUEST, 7, TEST_FD, urma_sock->CqeGeneration()};
    auto cr = MakeErrorCr(URMA_CR_WR_FLUSH_ERR, ctx.value, 0);
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

    EXPECT_EQ(1, g_errLogCount);
    EXPECT_NE(std::string::npos, g_lastErrLog.find("Link switching is disabled"));
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, urma_sock->State());
    EXPECT_FALSE(urma_sock->IsPeerReset());
    EXPECT_FALSE(urma_sock->IsClosed());
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
    EXPECT_EQ(0, g_eventfd_write_count);

    GlobalMockObject::verify();
}

/* RNR (remote jfr has no buffer) is retriable: log only, socket stays open */
TEST_F(UrmaSocketTest, HandleCqe_RetriableError_DoesNotNotifyClosed)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
    AttachDummyJetty(urma_sock);

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

    auto cr = MakeErrorCr(URMA_CR_RNR_RETRY_CNT_EXC_ERR, ReceiverCRContext(0).value, 1);
    cr.imm_data = WriteImmData{CLOSE, 0, 0, TEST_FD, urma_sock->CqeGeneration()}.data;
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

    EXPECT_FALSE(urma_sock->IsClosed());
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
    EXPECT_EQ(0, g_eventfd_write_count);

    DetachDummyJetty(urma_sock);
    GlobalMockObject::verify();
}

/* error CQE for an fd not in the ArraySet must not crash nor notify others */
TEST_F(UrmaSocketTest, HandleCqe_ConnectionError_UnknownFd_NoCrashNoNotify)
{
    static const int UNKNOWN_FD = 9000;
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

    auto cr = MakeErrorCr(URMA_CR_ACK_TIMEOUT_ERR, ReceiverCRContext(0).value, 1);
    cr.imm_data = WriteImmData{CLOSE, 0, 0, UNKNOWN_FD, 0}.data;
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

    EXPECT_FALSE(urma_sock->IsClosed());
    EXPECT_EQ(0, g_eventfd_write_count);

    GlobalMockObject::verify();
}

/* A mixed error batch preserves the current log-only peer-close policy. */
TEST_F(UrmaSocketTest, HandleCqe_MixedErrors_LogWithoutClosing)
{
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->State(SOCK_STAT_ESTABLISHED);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
    AttachDummyJetty(urma_sock);

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));
    ScopedErrLogCapture capture;

    urma_cr_t crs[2];
    crs[0] = MakeErrorCr(URMA_CR_REM_ACCESS_ABORT_ERR, ReceiverCRContext(0).value, 1);
    crs[0].imm_data = WriteImmData{CLOSE, 0, 0, TEST_FD, urma_sock->CqeGeneration()}.data;
    crs[1] = MakeErrorCr(URMA_CR_RNR_RETRY_CNT_EXC_ERR, ReceiverCRContext(0).value, 1);
    crs[1].imm_data = WriteImmData{CLOSE, 0, 0, TEST_FD, urma_sock->CqeGeneration()}.data;
    UrmaBackend::Instance().HandleCqe(0, 2, crs, nullptr);

    EXPECT_GE(g_errLogCount, 1);
    EXPECT_EQ(SOCK_STAT_ESTABLISHED, urma_sock->State());
    EXPECT_FALSE(urma_sock->IsPeerReset());
    EXPECT_FALSE(urma_sock->IsClosed());
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
    EXPECT_EQ(0, g_eventfd_write_count);

    DetachDummyJetty(urma_sock);
    GlobalMockObject::verify();
}

/* regression guard: invalid-fd 路径已降为 TRACE, 真实错误 CQE 不得污染 ERROR 通道 */
TEST_F(UrmaSocketTest, HandleErrorCqe_RealError_InvalidFdNotLoggedAsError)
{
    static const int UNKNOWN_FD = 9001;
    ScopedErrLogCapture capture;
    auto cr = MakeErrorCr(URMA_CR_ACK_TIMEOUT_ERR, ReceiverCRContext(0).value, 1);
    cr.imm_data = WriteImmData{CLOSE, 0, 0, UNKNOWN_FD, 0}.data;
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
    EXPECT_EQ(0, g_errLogCount) << "fd invalid path must stay on TRACE level";
}

/* Hardware-generated flush/suspend CQEs can carry an unrelated user_ctx. */
TEST_F(UrmaSocketTest, HandleErrorCqe_FakeSuspendFlushDoneCqe_PreservesPendingClose)
{
    static const int HELD_FD = 101; /* 不进 ArraySet, 模拟 pending-close 期 fd 已移出的真实状态 */
    auto held_sock = MakeRef<UrmaSocket>(HELD_FD);
    UrmaBackend::Instance().HoldPendingClose(HELD_FD, RefConvert<UrmaSocket, Socket>(held_sock).Get());

    ScopedErrLogCapture capture;

    const urma_cr_status_t fake_statuses[] = {URMA_CR_WR_SUSPEND_DONE, URMA_CR_WR_FLUSH_ERR_DONE};
    for (auto status : fake_statuses) {
        /* 复刻实测形态: flag=0x2(仅 jetty 位), user_ctx={CTRL_DATA_REQUEST,0,fd} */
        auto cr = MakeErrorCr(status, SenderCRContext{CTRL_DATA_REQUEST, 0, HELD_FD, 0}.value, 0);
        cr.flag.bs.jetty = 1;
        UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
    }

    EXPECT_EQ(0, g_errLogCount) << "fake CQE must not pollute the ERROR channel";
    EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(HELD_FD));

    auto closeCqe = MakeErrorCr(URMA_CR_WR_FLUSH_ERR, SenderCRContext{CLOSE_NOTIFY, 0, HELD_FD, 0}.value, 0);
    UrmaBackend::Instance().HandleCqe(0, 1, &closeCqe, nullptr);
    EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(HELD_FD));
}

/* ===================== CLOSE opcode (模拟 FIN) ===================== */

namespace {
/* 捕获 post 的 write_imm WR: 校验 CLOSE/SHUTDOWN 通知的 opcode */
static int g_postSendWrCalls = 0;
static uint64_t g_lastNotifyData = 0;
static uint8_t g_lastWrOpcode = 0;

static urma_status_t MockPostSendWrCapture(urma_jetty_t *, urma_jfs_wr_t *wr, urma_jfs_wr_t **)
{
    if (wr != nullptr) {
        g_postSendWrCalls++;
        g_lastWrOpcode = static_cast<uint8_t>(wr->opcode);
        /* SEND_IMM 的立即数在 send.imm_data, WRITE_IMM 在 rw.notify_data (union 不同偏移) */
        g_lastNotifyData = (wr->opcode == URMA_OPC_SEND_IMM) ? wr->send.imm_data : wr->rw.notify_data;
    }
    return URMA_SUCCESS;
}

static urma_status_t MockPostSendWrFail(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    return URMA_FAIL;
}

/* 构造 CLOSE 发送完成 CQE (pending-close hold 释放载体) */
/* CLOSE_NOTIFY 走 pending-close 注册表按 fd 键分发, 不做世代校验, gen 传 0 即可 */
static urma_cr_t MakeCloseSendCqe(uint64_t seq_no, int fd)
{
    urma_cr_t cr = {};
    cr.status = URMA_CR_SUCCESS;
    cr.flag.bs.s_r = 0; /* sender side */
    cr.opcode = URMA_CR_OPC_SEND_WITH_IMM;
    cr.user_ctx = SenderCRContext{CLOSE_NOTIFY, seq_no, fd, 0}.value;
    return cr;
}

/* 构造 SHUTDOWN 发送完成 CQE: 零 payload SEND_IMM 不占 send_buf, seq_no 字段仅承载 ctrl 序号 */
static urma_cr_t MakeShutdownSendCqe(uint64_t seq_no, int fd, uint8_t gen)
{
    urma_cr_t cr = {};
    cr.status = URMA_CR_SUCCESS;
    cr.flag.bs.s_r = 0; /* sender side */
    cr.opcode = URMA_CR_OPC_SEND_WITH_IMM;
    cr.user_ctx = SenderCRContext{SHUTDOWN_NOTIFY, seq_no, fd, gen}.value;
    return cr;
}

/* 给 socket 挂 dummy jetty (建链完成态): 物理 dummy 包一层 dedicated wrapper, socket 只持有抽象类型 */
static void AttachDummyJetty(const UrmaSocketPtr &sock)
{
    dummy_jetty_ = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
    memset(dummy_jetty_, 0, sizeof(UrmaJetty));
    dummy_jetty_->ref_count_ = 1;
    /* UrmaJetty::PostSendWr rejects a null raw handle before reaching the mocked SDK entry. */
    static urma_jetty_t dummy_raw_jetty = {};
    dummy_jetty_->raw_jetty_ = &dummy_raw_jetty;
    dummy_dedicated_ = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummy_jetty_));
    sock->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dummy_dedicated_);
}

/* 构造完整建链 socket: send_buf/jetty (withJetty=true 时) 全部就位 */
struct CloseTestEnv {
    UrmaSocketPtr sock;
    static constexpr uint32_t SEND_BUF_SIZE = 8192;
};

static CloseTestEnv MakeBoundCloseEnv(bool withJetty = true, int fd = TEST_FD)
{
    CloseTestEnv env;
    env.sock = MakeRef<UrmaSocket>(fd);
    env.sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    env.sock->conn_buf_size_ = CloseTestEnv::SEND_BUF_SIZE;
    AttachSendBuf(env.sock.Get(), new UrmaSockRingBuf(CloseTestEnv::SEND_BUF_SIZE),
                  reinterpret_cast<uintptr_t>(g_mock_buf));
    env.sock->rmt_recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    if (withJetty) {
        AttachDummyJetty(env.sock);
    }
    return env;
}

/* 复位 post 钩子与 dummy jetty, 并清空 pending-close 注册表 (map 清空, 无副作用) */
static void DestroyCloseEnv(CloseTestEnv &env)
{
    UrmaApi::urma_post_jetty_send_wr_ptr = MockUrmaPostSendWrSuccess;
    env.sock->jetty_ = nullptr; /* 防 UnInitialize 走 dummy jetty Destroy */
    dummy_dedicated_ = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
    free(dummy_jetty_);
    dummy_jetty_ = nullptr;
    UrmaBackend::Instance().ClearPendingClose();
}

class ScopedClosePlaceholder {
public:
    enum class Target {
        MOCK,
        REAL
    };

    explicit ScopedClosePlaceholder(Target target)
    {
        backend_.dev_null_fd_ = devNullFd_;
        if (target == Target::MOCK) {
            LibcApi::dup3_ptr = [](int, int fd, int) {
                return fd;
            };
            LibcApi::close_ptr = [](int fd) {
                return fd == TEST_FD ? 0 : ::close(fd);
            };
        }
    }

    ~ScopedClosePlaceholder()
    {
        backend_.ClearPendingClose();
        backend_.dev_null_fd_ = savedDevNullFd_;
        LibcApi::dup3_ptr = savedDup3_;
        LibcApi::close_ptr = savedClose_;
        if (devNullFd_ >= 0) {
            ::close(devNullFd_);
        }
    }

    bool Ready() const
    {
        return devNullFd_ >= 0;
    }

private:
    UrmaBackend &backend_ = UrmaBackend::Instance();
    int savedDevNullFd_ = backend_.dev_null_fd_;
    dup3_api savedDup3_ = LibcApi::dup3_ptr;
    close_api savedClose_ = LibcApi::close_ptr;
    int devNullFd_ = ::open("/dev/null", O_RDWR | O_CLOEXEC);
};

static bool WaitForClosePlaceholder()
{
    auto &backend = UrmaBackend::Instance();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    do {
        const auto *slots = backend.pending_close_slots_.load(std::memory_order_acquire);
        if (slots != nullptr && TEST_FD < backend.pending_close_capacity_.load(std::memory_order_acquire) &&
            slots[TEST_FD].placeholder_taken.load(std::memory_order_acquire)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

struct LoopbackTcpPair {
    int conn = -1;
    int peer = -1;
};

static LoopbackTcpPair MakeLoopbackTcpPair()
{
    LoopbackTcpPair pair;
    const int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        return pair;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* 内核分配临时端口 */
    if (::bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 || ::listen(lfd, 1) != 0) {
        ::close(lfd);
        return pair;
    }
    socklen_t addrlen = sizeof(addr);
    if (::getsockname(lfd, reinterpret_cast<struct sockaddr *>(&addr), &addrlen) != 0) {
        ::close(lfd);
        return pair;
    }
    pair.conn = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (pair.conn < 0 || ::connect(pair.conn, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        if (pair.conn >= 0) {
            ::close(pair.conn);
            pair.conn = -1;
        }
        ::close(lfd);
        return pair;
    }
    pair.peer = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    ::close(lfd);
    return pair;
}

/* 用例收尾: 关闭仍存活的 fd (backend 已 close 的 fd 返回 EBADF, 无害;
 * 期间无新 fd 分配, 不存在号复用误关风险) */
static void CloseLoopbackTcpPair(LoopbackTcpPair &pair)
{
    if (pair.conn >= 0) {
        ::close(pair.conn);
        pair.conn = -1;
    }
    if (pair.peer >= 0) {
        ::close(pair.peer);
        pair.peer = -1;
    }
}

/* 记录 libc setsockopt/getsockopt 透传调用, 供 wrapper 拦截测试断言 */
static int g_libcSetsockoptCalls = 0;
static int g_libcGetsockoptCalls = 0;

static int MockLibcSetsockoptPassthrough(int, int, int, const void *, socklen_t)
{
    g_libcSetsockoptCalls++;
    return 0;
}

static int MockLibcGetsockoptPassthrough(int, int, int, void *, socklen_t *)
{
    g_libcGetsockoptCalls++;
    return 0;
}

/* 记录 libc shutdown 透传调用, 供 wrapper 入口拦截测试断言 */
static int g_libcShutdownCalls = 0;
static int MockLibcShutdownPassthrough(int, int)
{
    g_libcShutdownCalls++;
    return 0;
}
} // namespace

/* channel-broken 错误 CQE 的 FdDuplicated 守卫: 建链后 fd 已被 dup3 成 /dev/null,
 * 再对该 fd shutdown 必得 ENOTSOCK; 守卫需只拦 shutdown, 状态推进与 readable 通知不受影响 */
TEST_F(UrmaSocketTest, HandleErrorCqe_ChannelBroken_FdDuplicatedGuardsShutdown)
{
    /* case 1: TCP 已 dup → shutdown 跳过, BROKEN 推进与 readable 通知照常 */
    {
        SCOPED_TRACE("case: fd_duplicated_skips_shutdown");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->SetSocketFlags(URMA_SOCKET_MASK_LINK_SWITCH | URMA_SOCKET_MASK_TCP_DUPED);
        urma_sock->context_ =
            MakeRef<UrmaContext>(nullptr, MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{}), urma_eid_info_t{});
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

        g_libcShutdownCalls = 0;
        auto *origShutdown = LibcApi::shutdown_ptr;
        LibcApi::shutdown_ptr = MockLibcShutdownPassthrough;

        auto cr = MakeErrorCr(URMA_CR_REM_ACCESS_ABORT_ERR,
                              SenderCRContext{CTRL_DATA_REQUEST, 0, TEST_FD, urma_sock->CqeGeneration()}.value, 0);
        UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

        EXPECT_EQ(SOCK_STAT_BROKEN, urma_sock->State()) << "guard must not block state transition";
        EXPECT_EQ(0, g_libcShutdownCalls) << "dropped fd must not be shutdown again";
        EXPECT_TRUE(urma_sock->socket_readable_ready_.load()) << "readable notify must survive the guard";

        LibcApi::shutdown_ptr = origShutdown;
        GlobalMockObject::verify();
    }
    /* case 2: TCP 未 drop (半建立/降级态) → shutdown 照常调用 */
    {
        SCOPED_TRACE("case: tcp_alive_still_shutdowns");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->SetSocketFlags(URMA_SOCKET_MASK_LINK_SWITCH);
        urma_sock->context_ =
            MakeRef<UrmaContext>(nullptr, MakeRef<UrmaDevice>("ut_dev", "", urma_device_attr_t{}), urma_eid_info_t{});
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

        g_libcShutdownCalls = 0;
        auto *origShutdown = LibcApi::shutdown_ptr;
        LibcApi::shutdown_ptr = MockLibcShutdownPassthrough;

        auto cr = MakeErrorCr(URMA_CR_REM_ACCESS_ABORT_ERR,
                              SenderCRContext{CTRL_DATA_REQUEST, 0, TEST_FD, urma_sock->CqeGeneration()}.value, 0);
        UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

        EXPECT_EQ(SOCK_STAT_BROKEN, urma_sock->State());
        EXPECT_EQ(1, g_libcShutdownCalls) << "live TCP fd must still be shutdown for read-side EOF";

        LibcApi::shutdown_ptr = origShutdown;
        GlobalMockObject::verify();
    }
}

/* CLOSE notifies peer closure; an error CQE alone does not mark the peer reset. */
TEST_F(UrmaSocketTest, HandleCqe_PeerCloseSemantics)
{
    /* graceful: 对端 CLOSE opcode 到达 */
    {
        SCOPED_TRACE("case: close_opcode_marks_peer_closed");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);

        g_eventfd_write_count = 0;
        MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

        WriteImmData imm;
        imm.ubsocket.opcode = CLOSE;
        imm.ubsocket.buffer_offset = 1;
        urma_sock->HandleRecvCqe(imm);

        EXPECT_TRUE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsPeerReset());
        EXPECT_TRUE(urma_sock->IsClosed()); /* HUP 位持久 (NotifyClosed 注入) */
        EXPECT_EQ(static_cast<uint32_t>(EPOLLHUP | EPOLLRDHUP), urma_sock->GetReachEpollEvents());
        EXPECT_EQ(1, g_eventfd_write_count);

        GlobalMockObject::verify();
    }
    /* Current error-CQE handling only logs the failure. */
    {
        SCOPED_TRACE("case: connection_error_does_not_mark_peer_reset");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
        AttachDummyJetty(urma_sock);

        g_eventfd_write_count = 0;
        MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));
        ScopedErrLogCapture capture;

        auto cr = MakeErrorCr(URMA_CR_REM_ACCESS_ABORT_ERR, ReceiverCRContext(0).value, 1);
        cr.imm_data = WriteImmData{CLOSE, 0, 0, TEST_FD, urma_sock->CqeGeneration()}.data;
        UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);

        EXPECT_GE(g_errLogCount, 1);
        EXPECT_FALSE(urma_sock->IsPeerReset());
        EXPECT_FALSE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsClosed());
        EXPECT_EQ(0u, urma_sock->GetReachEpollEvents());
        EXPECT_EQ(0, g_eventfd_write_count);

        DetachDummyJetty(urma_sock);
        GlobalMockObject::verify();
    }
}

/* 本端 close 行为矩阵: linger 配置 × 在途占用 × drain 释放时机 → post 次数/耗时/hold 保留 */
TEST_F(UrmaSocketTest, PostCloseToPeer_Behavior)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::MOCK);
    ASSERT_TRUE(placeholder.Ready());

    struct CloseBehaviorCase {
        const char *name;
        bool use_timeout_arg; /* true: 显式 timeout_ms 覆盖 linger; false: 走 linger 影子配置 */
        int timeout_ms;
        bool abortive_linger;  /* 设置 linger{1,0} */
        int positive_linger_s; /* >0: 设置 linger{1,N} */
        uint32_t in_flight_bytes;
        uint32_t release_delay_us; /* >0: 启动 releaser 线程, 延迟后释放占用 */
        bool deliver_close_cqe;    /* releaser 释放后再投递 CLOSE CQE */
        int expect_post_count;
        bool expect_close_imm;  /* 断言 WR opcode 与 imm 携带的 CLOSE opcode */
        int64_t max_elapsed_ms; /* >0: 断言耗时上限 (不 drain) */
        int expect_hold;        /* -1: 不校验; 0/1: HasPendingClose 期望值 */
    };
    static const CloseBehaviorCase cases[] = {
        /* 已建链+jetty 且无在途占用: 立即 post CLOSE send_imm */
        {"bound_posts_close_imm", true, 0, false, 0, 0, 0, false, 1, true, -1, -1},
        /* 有在途占用: 限时 drain, 对端 ACK 释放后 post */
        {"in_flight_posts_after_drain", true, 200, false, 0, 1024, 10 * 1000, false, 1, true, -1, -1},
        /* 在途占用永不释放: 10ms 超时兜底后仍尽力 post (不无限阻塞 close) */
        {"drain_timeout_posts_anyway", true, 10, false, 0, 1024, 0, false, 1, false, -1, -1},
        /* l_onoff=0 默认: 不等待 drain, 立即 post; hold 由异步 CQE 释放 */
        {"default_linger_posts_immediately", false, 0, false, 0, 1024, 0, false, 1, false, 100, 1},
        /* l_onoff=1,l_linger=0 abortive: 跳过 drain 与 CLOSE post (对齐 TCP RST) */
        {"abortive_linger_skips_post", false, 0, true, 0, 0, 0, false, 0, false, 100, -1},
        /* l_onoff=1,l_linger>0: drain 排空后 post, CLOSE CQE 到达释放 hold */
        {"positive_linger_drains_then_posts", false, 0, false, 1, 1024, 10 * 1000, true, 1, false, -1, 0},
    };

    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        auto env = MakeBoundCloseEnv();
        if (c.abortive_linger) {
            struct linger abortive = {1, 0};
            ASSERT_EQ(0, env.sock->SetLingerOpt(abortive));
        } else if (c.positive_linger_s > 0) {
            struct linger positive = {1, c.positive_linger_s};
            ASSERT_EQ(0, env.sock->SetLingerOpt(positive));
        }

        uint64_t inflight_off = 0;
        UrmaSockRingBuf *send_buf = nullptr;
        if (c.in_flight_bytes > 0) {
            ASSERT_TRUE(env.sock->send_buf_->Allocate(c.in_flight_bytes, inflight_off));
            send_buf = env.sock->send_buf_.Get();
        }
        std::thread releaser;
        if (c.release_delay_us > 0) {
            const uint32_t delay_us = c.release_delay_us;
            const uint32_t bytes = c.in_flight_bytes;
            const bool deliver = c.deliver_close_cqe;
            releaser = std::thread([send_buf, inflight_off, delay_us, bytes, deliver]() {
                usleep(delay_us); /* 对端 ACK 到达, 释放在途占用 */
                send_buf->Release(inflight_off, bytes);
                if (deliver) {
                    if (!WaitForClosePlaceholder()) {
                        ADD_FAILURE() << "CLOSE did not take the placeholder";
                        return;
                    }
                    auto cr = MakeCloseSendCqe(0, TEST_FD);
                    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
                }
            });
        }

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

        const auto start = std::chrono::steady_clock::now();
        auto ret = c.use_timeout_arg ? env.sock->PostCloseToPeer(c.timeout_ms) : env.sock->PostCloseToPeer();
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (releaser.joinable()) {
            releaser.join();
        }

        /* A graceful CLOSE transfers ownership of the fd to the pending-close registry. */
        EXPECT_EQ(c.expect_post_count > 0, ret);
        EXPECT_EQ(c.expect_post_count, g_postSendWrCalls);
        if (c.expect_close_imm) {
            EXPECT_EQ(URMA_OPC_SEND_IMM, static_cast<int>(g_lastWrOpcode));
            WriteImmData imm{g_lastNotifyData};
            EXPECT_EQ(CLOSE, imm.ubsocket.opcode); /* imm 携带 CLOSE opcode */
        }
        if (c.max_elapsed_ms > 0) {
            EXPECT_LT(elapsed_ms, c.max_elapsed_ms);
        }
        if (c.expect_hold >= 0) {
            EXPECT_EQ(c.expect_hold == 1, UrmaBackend::Instance().HasPendingClose(TEST_FD));
        }

        DestroyCloseEnv(env);
    }
}

/* 跳过条件: 未建链 / 无 jetty / 对端已关 — 均不 post, 幂等安全 */
TEST_F(UrmaSocketTest, PostCloseToPeer_SkipConditions_NoPost)
{
    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

    /* case 1: 未建链 (URMA_SOCKET_MASK_BIND_REMOTE 默认未置位) */
    {
        SCOPED_TRACE("case: not_bound");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        EXPECT_FALSE(urma_sock->PostCloseToPeer(0));
    }

    /* case 2: 已建链但 jetty 为空 (对端先关/资源已销毁) */
    {
        SCOPED_TRACE("case: bound_without_jetty");
        auto env = MakeBoundCloseEnv(false);
        EXPECT_FALSE(env.sock->PostCloseToPeer(0));
    }

    /* case 3: 对端已发送 CLOSE (无需再通知) */
    {
        SCOPED_TRACE("case: peer_already_closed");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
        AttachSendBuf(urma_sock.Get(), new UrmaSockRingBuf(8192), 0);
        WriteImmData imm;
        imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(imm);
        EXPECT_FALSE(urma_sock->PostCloseToPeer(0));
    }

    EXPECT_EQ(0, g_postSendWrCalls);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockUrmaPostSendWrSuccess;
}

/* reset 边界修复: 连接级错误置 RESET 后, PostCloseToPeer 应立即跳过 —
 * 不 drain 空等 500ms (在途占用无人释放), 也不向已断链的对端 post CLOSE */
TEST_F(UrmaSocketTest, PostCloseToPeer_PeerReset_SkipsImmediatelyWithoutDrain)
{
    auto env = MakeBoundCloseEnv();

    /* 在途占用永不释放: 未修复时会空等满 timeout (500ms) */
    uint64_t inflight_off = 0;
    ASSERT_TRUE(env.sock->send_buf_->Allocate(1024, inflight_off));

    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    MOCKER(::eventfd_write).stubs().will(returnValue(0)); /* OnPeerReset → NotifyClosed 路径 */

    env.sock->OnPeerReset(); /* 模拟连接级错误 CQE */

    const auto start = std::chrono::steady_clock::now();
    auto ret = env.sock->PostCloseToPeer(500);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

    EXPECT_FALSE(ret);               /* 跳过视为成功 (fd 仍归调用方) */
    EXPECT_EQ(0, g_postSendWrCalls); /* 不向已断链对端 post */
    EXPECT_LT(elapsed_ms, 200);      /* 立即返回, 不 drain 空等 */

    DestroyCloseEnv(env);
}

/* ===================== SO_LINGER: URMA 关闭行为配置 ===================== */

/* linger 语义: 私有静态换算 (abortive / drain 毫秒) + SetLingerOpt/GetLingerOpt 虚接口 roundtrip */
TEST_F(UrmaSocketTest, Linger_MappingAndRoundtrip)
{
    /* 私有静态换算: abortive 判定 与 drain 超时毫秒 */
    {
        SCOPED_TRACE("case: abortive_and_drain_timeout_mapping");
        struct linger off = {0, 7};
        struct linger abortive = {1, 0};
        struct linger positive = {1, 2};

        EXPECT_FALSE(UrmaSocket::IsAbortiveLinger(off));
        EXPECT_TRUE(UrmaSocket::IsAbortiveLinger(abortive));
        EXPECT_FALSE(UrmaSocket::IsAbortiveLinger(positive));

        EXPECT_EQ(0U, UrmaSocket::LingerToDrainTimeoutMs(off));         /* l_onoff=0: 不等待 */
        EXPECT_EQ(0U, UrmaSocket::LingerToDrainTimeoutMs(abortive));    /* abortive 不走 drain */
        EXPECT_EQ(2000U, UrmaSocket::LingerToDrainTimeoutMs(positive)); /* l_linger 秒 → 毫秒 */
    }
    /* 经基类虚接口 roundtrip (URMA 覆写返回 0) */
    {
        SCOPED_TRACE("case: set_get_roundtrip_via_virtual");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        Socket *base = urma_sock.Get();

        struct linger in = {1, 7};
        EXPECT_EQ(0, base->SetLingerOpt(in));

        struct linger out = {0, 0};
        EXPECT_EQ(0, base->GetLingerOpt(out));
        EXPECT_EQ(1, out.l_onoff);
        EXPECT_EQ(7, out.l_linger);
    }
}

/* setsockopt/getsockopt wrapper: SO_LINGER 影子存取 / optlen 校验 / 非管理 fd 与 native TCP 透传 */
TEST_F(UrmaSocketTest, SetSockOpt_SO_LINGER)
{
    struct SockOptLingerCase {
        const char *name;
        bool unmanaged_fd;
        bool native_tcp;
        socklen_t optlen;
        int expect_set_rc;
        int expect_set_errno;      /* -1: 不校验 errno */
        int expect_libc_set_calls; /* libc setsockopt 透传次数 */
        bool do_getsockopt;
        int expect_get_rc;
        int expect_get_errno;     /* -1: 不校验 errno */
        bool expect_shadow_value; /* 断言回读影子值 {1,7} 与 outlen */
    };
    static const SockOptLingerCase cases[] = {
        /* 管理 fd: 拦截影子存取并回读 */
        {"urma_socket_stored_and_returned", false, false, sizeof(struct linger), 0, -1, 0, true, 0, -1, true},
        /* optlen 不足 sizeof(struct linger) → EINVAL, 不落 libc */
        {"invalid_optlen_einval", false, false, 2, -1, EINVAL, 0, false, 0, -1, false},
        /* 非管理 fd: setsockopt/getsockopt 均透传 libc，不再返回 EBADF */
        {"unmanaged_fd_passthrough_libc", true, false, sizeof(struct linger), 0, -1, 1, true, 0, -1, false},
        /* native TCP 模式: 不拦截, 直接透传 libc */
        {"native_tcp_mode_passthrough_libc", false, true, sizeof(struct linger), 0, -1, 1, false, 0, -1, false},
    };

    (void)LibcApi::Load(); /* 确保 ptr 非 null, 再替换为记录型 mock */
    auto *orig_set = LibcApi::setsockopt_ptr;
    auto *orig_get = LibcApi::getsockopt_ptr;
    LibcApi::setsockopt_ptr = MockLibcSetsockoptPassthrough;
    LibcApi::getsockopt_ptr = MockLibcGetsockoptPassthrough;

    static const int UNMANAGED_FD = 9100;
    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        const int fd = c.unmanaged_fd ? UNMANAGED_FD : TEST_FD;
        GlobalSetting::UBS_NATIVE_TCP_MODE = c.native_tcp;

        UrmaSocketPtr urma_sock;
        if (!c.unmanaged_fd) {
            urma_sock = MakeRef<UrmaSocket>(TEST_FD);
            auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
            ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
        }

        struct linger in = {1, 7};
        g_libcSetsockoptCalls = 0;
        g_libcGetsockoptCalls = 0;
        errno = 0;
        EXPECT_EQ(c.expect_set_rc, ubsocket_setsockopt(fd, SOL_SOCKET, SO_LINGER, &in, c.optlen));
        if (c.expect_set_errno >= 0) {
            EXPECT_EQ(c.expect_set_errno, errno);
        }
        EXPECT_EQ(c.expect_libc_set_calls, g_libcSetsockoptCalls);

        if (c.do_getsockopt) {
            struct linger out = {};
            socklen_t outlen = sizeof(out);
            errno = 0;
            EXPECT_EQ(c.expect_get_rc, ubsocket_getsockopt(fd, SOL_SOCKET, SO_LINGER, &out, &outlen));
            if (c.expect_get_errno >= 0) {
                EXPECT_EQ(c.expect_get_errno, errno);
            }
            if (c.expect_shadow_value) {
                EXPECT_EQ(1, out.l_onoff);
                EXPECT_EQ(7, out.l_linger);
                EXPECT_EQ(sizeof(struct linger), static_cast<size_t>(outlen));
            }
        }

        if (!c.unmanaged_fd) {
            ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, nullptr);
        }
        GlobalSetting::UBS_NATIVE_TCP_MODE = false;
    }

    LibcApi::setsockopt_ptr = orig_set;
    LibcApi::getsockopt_ptr = orig_get;
}

/* getsockopt(SO_ERROR) 占位 fd 适配: URMA 建链后 fd 被 dup3 成 /dev/null, 透传 libc 必得
 * ENOTSOCK (brpc CheckConnected 误判); 由 socket 状态适配返回连接状态 */
TEST_F(UrmaSocketTest, GetSockOpt_SO_ERROR_FdDuplicated)
{
    struct SoErrorCase {
        const char *name;
        bool tcp_dropped;
        SocketState state;
        socklen_t optlen;
        int expect_rc;
        int expect_errno; /* -1: 不校验 */
        int expect_value;
        int expect_libc_calls;
    };
    static const SoErrorCase cases[] = {
        /* dropped + ESTABLISHED: 适配返回 0 (连接无错误), 不透传 libc */
        {"dropped_established_returns_zero", true, SOCK_STAT_ESTABLISHED, sizeof(int), 0, -1, 0, 0},
        /* dropped + BROKEN: 已建立连接被异常断开 -> ECONNRESET */
        {"dropped_broken_returns_econnreset", true, SOCK_STAT_BROKEN, sizeof(int), 0, -1, ECONNRESET, 0},
        /* dropped + SHUTDOWN: 对端半关闭, 连接本身无错误 -> 0 */
        {"dropped_shutdown_returns_zero", true, SOCK_STAT_SHUTDOWN, sizeof(int), 0, -1, 0, 0},
        /* dropped + optlen 不足 sizeof(int): EINVAL, 不透传 libc */
        {"dropped_short_optlen_einval", true, SOCK_STAT_ESTABLISHED, 2, -1, EINVAL, 0, 0},
        /* 未 dropped (fd 仍是真 TCP): 透传 libc */
        {"not_dropped_passthrough_libc", false, SOCK_STAT_ESTABLISHED, sizeof(int), 0, -1, 0, 1},
    };

    (void)LibcApi::Load(); /* 确保 ptr 非 null, 再替换为记录型 mock */
    auto *orig_get = LibcApi::getsockopt_ptr;
    LibcApi::getsockopt_ptr = MockLibcGetsockoptPassthrough;
    GlobalSetting::UBS_NATIVE_TCP_MODE = false;

    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        if (c.tcp_dropped) {
            urma_sock->SetSocketFlags(URMA_SOCKET_MASK_TCP_DUPED);
        }
        urma_sock->State(c.state);
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

        int err = -1;
        socklen_t errlen = c.optlen;
        g_libcGetsockoptCalls = 0;
        errno = 0;
        EXPECT_EQ(c.expect_rc, ubsocket_getsockopt(TEST_FD, SOL_SOCKET, SO_ERROR, &err, &errlen));
        if (c.expect_errno >= 0) {
            EXPECT_EQ(c.expect_errno, errno);
        }
        EXPECT_EQ(c.expect_libc_calls, g_libcGetsockoptCalls);
        if (c.expect_rc == 0 && c.expect_libc_calls == 0) {
            EXPECT_EQ(c.expect_value, err);
            EXPECT_EQ(sizeof(int), static_cast<size_t>(errlen));
        }

        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, nullptr);
    }

    LibcApi::getsockopt_ptr = orig_get;
}

/* ============ pending-close hold: CLOSE WR 上屏前 hold 住 socket ============ */

/* hold 释放路径矩阵: CLOSE 成功 CQE / 错误 CQE / socket 仍被 ArraySet 持有时 CQE 释放 */
TEST_F(UrmaSocketTest, PendingCloseHold_ReleasePaths)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::MOCK);
    ASSERT_TRUE(placeholder.Ready());

    struct HoldReleaseCase {
        const char *name;
        bool error_cqe;     /* true: 错误 CQE 释放; false: CLOSE 成功 CQE 释放 */
        bool array_set_hit; /* true: socket 仍在 ArraySet 中 */
    };
    static const HoldReleaseCase cases[] = {
        {"close_cqe_releases_hold", false, false},
        {"error_cqe_releases_hold", true, false},
        {"array_set_hit_cqe_still_releases_hold", false, true},
    };

    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        auto env = MakeBoundCloseEnv();
        if (c.array_set_hit) {
            auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
            ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());
        }

        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        g_postSendWrCalls = 0;

        EXPECT_TRUE(env.sock->PostCloseToPeer());
        EXPECT_EQ(1, g_postSendWrCalls);
        /* 注册表持有: fd 仍可从 pending 表查到 */
        EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(TEST_FD));

        if (c.error_cqe) {
            /* CLOSE WR 错误 CQE (flush): 连接已断, 直接释放 */
            auto cr = MakeErrorCr(URMA_CR_WR_FLUSH_ERR,
                                  SenderCRContext{CLOSE_NOTIFY, 0, TEST_FD, env.sock->CqeGeneration()}.value, 0);
            UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
        } else {
            auto cr = MakeCloseSendCqe(0, TEST_FD);
            UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
        }
        EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(TEST_FD));

        if (c.array_set_hit) {
            ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, nullptr);
        }
        DestroyCloseEnv(env);
    }
}

/* linger{1,N} 阻塞 close: 等到 CLOSE CQE 上屏才放行; CQE 丢失则超时返回, 注册表项由清扫兜底 */
TEST_F(UrmaSocketTest, PendingCloseHold_CqeWaitAndTimeout)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::MOCK);
    ASSERT_TRUE(placeholder.Ready());

    /* 等到了 CQE 才返回 (≥10ms), 且已释放 */
    {
        SCOPED_TRACE("case: waits_for_close_cqe_with_linger");
        auto env = MakeBoundCloseEnv();
        struct linger positive = {1, 1};
        ASSERT_EQ(0, env.sock->SetLingerOpt(positive));

        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        g_postSendWrCalls = 0;

        std::thread cqe_deliverer([]() {
            if (!WaitForClosePlaceholder()) {
                ADD_FAILURE() << "CLOSE did not take the placeholder";
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            auto cr = MakeCloseSendCqe(0, TEST_FD);
            UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
        });

        const auto start = std::chrono::steady_clock::now();
        const bool tookPlaceholder = env.sock->PostCloseToPeer();
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        cqe_deliverer.join();

        EXPECT_TRUE(tookPlaceholder);
        EXPECT_GE(elapsed_ms, 10);
        EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(TEST_FD));

        DestroyCloseEnv(env);
    }
    /* 不投递 CQE (模拟丢失); 显式 200ms 等待上限避免用例超时 */
    {
        SCOPED_TRACE("case: timeout_releases_hold");
        auto env = MakeBoundCloseEnv();

        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        g_postSendWrCalls = 0;

        const auto start = std::chrono::steady_clock::now();
        EXPECT_TRUE(env.sock->PostCloseToPeer(200));
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

        /* 超时返回但仍在注册表 (持有待清扫), ClearPendingClose 模拟清扫/UnInit 兜底 */
        EXPECT_GE(elapsed_ms, 180);
        EXPECT_LT(elapsed_ms, 1000);
        EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(TEST_FD));
        UrmaBackend::Instance().ClearPendingClose();
        EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(TEST_FD));

        DestroyCloseEnv(env);
    }
}

/* ============ fd placeholder (dup3 /dev/null 占位): hold 窗口内 fd 号不被复用 ============ */

/* 占位核心契约: ubsocket_close 返回后 fd 号不进内核复用池 — 已被换成 /dev/null 字符设备,
 * 直至 CLOSE 发送 CQE 释放 hold 才 close(fd) 归还内核。防止陈旧 CQE 误路由到复用 fd。 */
TEST_F(UrmaSocketTest, Close_HoldsFdNumberUntilCloseCqe)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::REAL);
    ASSERT_TRUE(placeholder.Ready());

    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);
    auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
    ArraySet<Socket>::GetInstance().OverrideItem(pair.conn, sock.Get());

    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    g_postSendWrCalls = 0;

    EXPECT_EQ(0, ubsocket_close(pair.conn));

    /* CLOSE WR 已 post, hold 挂起 (发送 CQE 未到): fd 号必须仍被占用 */
    EXPECT_EQ(1, g_postSendWrCalls);
    EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    struct stat st = {};
    errno = 0;
    const int fstatRet = fstat(pair.conn, &st);
    EXPECT_EQ(0, fstatRet) << "fd number must stay open during the hold window";
    EXPECT_TRUE(S_ISCHR(st.st_mode)) << "fd must be swapped to /dev/null placeholder, not closed";
    if (fstatRet == 0 && S_ISCHR(st.st_mode)) {
        char byte = 0;
        EXPECT_EQ(0, read(pair.conn, &byte, 1));
    }

    DestroyCloseEnv(env); /* ClearPendingClose 兜底: 释放 hold 并归还 fd 号 (UnInit 路径) */
    CloseLoopbackTcpPair(pair);
}

/* CLOSE 发送 CQE 到达 → 释放 hold 并 close(fd) 归还 fd 号: 占位生命周期闭合 */
TEST_F(UrmaSocketTest, CloseCqe_ReleasesPlaceholder)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::REAL);
    ASSERT_TRUE(placeholder.Ready());

    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

    EXPECT_TRUE(env.sock->PostCloseToPeer(0));
    EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    struct stat st = {};
    errno = 0;
    EXPECT_EQ(0, fstat(pair.conn, &st));
    EXPECT_TRUE(S_ISCHR(st.st_mode)) << "hold window must keep fd occupied by /dev/null placeholder";

    auto cr = MakeCloseSendCqe(0, pair.conn);
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
    EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    errno = 0;
    EXPECT_EQ(-1, fcntl(pair.conn, F_GETFD));
    EXPECT_EQ(EBADF, errno) << "release must close(fd) so the number returns to the kernel pool";

    DestroyCloseEnv(env);
    CloseLoopbackTcpPair(pair);
}

/* UnInit 兜底路径 (UT 中 UrmaBackend::UnInit 因 inited_=false 为 no-op, 以其调用的
 * ClearPendingClose 等价驱动): 清扫释放 hold 时必须连带 close 占位 fd, 不泄漏 fd 号 */
TEST_F(UrmaSocketTest, UnInit_ClosesAllPlaceholders)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::REAL);
    ASSERT_TRUE(placeholder.Ready());

    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

    EXPECT_TRUE(env.sock->PostCloseToPeer(0));
    EXPECT_TRUE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    UrmaBackend::Instance().ClearPendingClose();
    EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    errno = 0;
    EXPECT_EQ(-1, fcntl(pair.conn, F_GETFD));
    EXPECT_EQ(EBADF, errno) << "sweep/uninit must close placeholder fd, not just drop the map entry";

    DestroyCloseEnv(env);
    CloseLoopbackTcpPair(pair);
}

/* 守卫: post 失败回滚 hold — 不占位, fd 保留原生 TCP socket, 调用方 close 语义不受影响 */
TEST_F(UrmaSocketTest, PostFailure_NoPlaceholder)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::REAL);
    ASSERT_TRUE(placeholder.Ready());

    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;

    EXPECT_FALSE(env.sock->PostCloseToPeer(0));                       /* post 失败: fd 仍归调用方 */
    EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(pair.conn)); /* post 失败已回滚 */

    struct stat st = {};
    errno = 0;
    EXPECT_EQ(0, fstat(pair.conn, &st));
    EXPECT_TRUE(S_ISSOCK(st.st_mode)) << "failed post must leave the TCP socket untouched";

    DestroyCloseEnv(env);
    CloseLoopbackTcpPair(pair);
}

/* 守卫: abortive linger{1,0} (RST 语义) 跳过 post 与 hold — 自然不占位 */
TEST_F(UrmaSocketTest, AbortiveLinger_NoHold)
{
    ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::REAL);
    ASSERT_TRUE(placeholder.Ready());

    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);
    struct linger abortive = {1, 0};
    ASSERT_EQ(0, env.sock->SetLingerOpt(abortive));

    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    g_postSendWrCalls = 0;

    EXPECT_FALSE(env.sock->PostCloseToPeer()); /* abortive: fd 仍归调用方 */
    EXPECT_EQ(0, g_postSendWrCalls);
    EXPECT_FALSE(UrmaBackend::Instance().HasPendingClose(pair.conn));

    struct stat st = {};
    errno = 0;
    EXPECT_EQ(0, fstat(pair.conn, &st));
    EXPECT_TRUE(S_ISSOCK(st.st_mode)) << "abortive close must not take the fd placeholder";

    DestroyCloseEnv(env);
    CloseLoopbackTcpPair(pair);
}

/* RDHUP 表征: 对端直接关闭底层 TCP (kill -9 / 绕过 ubsocket close) 不产生用户态事件 —
 * 死亡监控全在 URMA 平面 (CLOSE opcode / 错误 CQE), TCP fd 不在 epoll 监控路径。
 * 该性质保证占位 (dup3 换 /dev/null) 不改变 RDHUP 语义: FIN 由 dup3 内核 close 发出。 */
TEST_F(UrmaSocketTest, PeerTcpClose_AloneDoesNotMarkPeerClosed)
{
    auto pair = MakeLoopbackTcpPair();
    ASSERT_GE(pair.conn, 0);
    ASSERT_GE(pair.peer, 0);

    auto env = MakeBoundCloseEnv(true, pair.conn);

    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

    ::close(pair.peer); /* 模拟对端异常退出: TCP FIN 到达本端内核, 但无 URMA 平面通知 */
    pair.peer = -1;

    EXPECT_FALSE(env.sock->IsPeerClosed());
    EXPECT_EQ(0u, env.sock->GetReachEpollEvents()); /* 无 HUP/RDHUP 置位, 无唤醒 */
    EXPECT_EQ(0, g_eventfd_write_count);

    /* 对照: URMA 平面 CLOSE opcode 才推进对端关闭状态并注入 HUP|RDHUP */
    WriteImmData imm;
    imm.ubsocket.opcode = CLOSE;
    imm.ubsocket.buffer_offset = 1;
    env.sock->HandleRecvCqe(imm);
    EXPECT_TRUE(env.sock->IsPeerClosed());
    EXPECT_EQ(static_cast<uint32_t>(EPOLLHUP | EPOLLRDHUP), env.sock->GetReachEpollEvents());
    EXPECT_EQ(1, g_eventfd_write_count);

    GlobalMockObject::verify();
    DestroyCloseEnv(env);
    CloseLoopbackTcpPair(pair);
}

/* ===================== shutdown(SHUT_WR/SHUT_RD/SHUT_RDWR) 半关闭 ===================== */

/* shutdown(how) 参数与标志矩阵: 非法 how / 未建链 / SHUT_WR post 与幂等 / SHUT_RDWR 双标志 */
TEST_F(UrmaSocketTest, Shutdown_EntryAndFlags)
{
    struct ShutdownFlagCase {
        const char *name;
        int how;
        bool bound;
        bool with_jetty;
        bool call_twice;
        int expect_rc;
        int expect_errno; /* -1: 不校验 errno */
        int expect_post_count;
        bool expect_wr_opcode; /* 校验 WR opcode == URMA_OPC_SEND_IMM */
        bool expect_imm_shutdown;
        bool expect_write_flag;
        bool expect_read_flag;
    };
    static const ShutdownFlagCase cases[] = {
        /* how 非法 → EINVAL, 不 post、不置 flag */
        {"invalid_how_returns_einval", 42, true, true, false, -1, EINVAL, 0, false, false, false, false},
        /* 未建链 SHUT_WR → ENOTCONN (对齐 TCP shutdown 语义) */
        {"wr_not_bound_returns_enotconn", SHUT_WR, false, false, false, -1, ENOTCONN, 0, false, false, false, false},
        /* SHUT_WR: post SHUTDOWN imm, 置写标志、读侧不受影响, 且重复调用幂等 */
        {"wr_posts_shutdown_imm_idempotent", SHUT_WR, true, true, true, 0, -1, 1, true, true, true, false},
        /* SHUT_RDWR: 两个 flag 同时生效, 仅一条 SHUTDOWN post */
        {"rdwr_both_flags_one_post", SHUT_RDWR, true, true, false, 0, -1, 1, false, true, true, true},
    };

    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        CloseTestEnv env;
        UrmaSocketPtr sock;
        if (c.bound) {
            env = MakeBoundCloseEnv(c.with_jetty);
            sock = env.sock;
        } else {
            sock = MakeRef<UrmaSocket>(TEST_FD);
        }

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

        errno = 0;
        EXPECT_EQ(c.expect_rc, sock->Shutdown(c.how));
        if (c.expect_errno >= 0) {
            EXPECT_EQ(c.expect_errno, errno);
        }
        EXPECT_EQ(c.expect_post_count, g_postSendWrCalls);
        if (c.expect_wr_opcode) {
            EXPECT_EQ(URMA_OPC_SEND_IMM, static_cast<int>(g_lastWrOpcode));
        }
        if (c.expect_imm_shutdown) {
            WriteImmData imm{g_lastNotifyData};
            EXPECT_EQ(SHUTDOWN, imm.ubsocket.opcode); /* imm 携带 SHUTDOWN opcode, RDMA 队列保序 */
        }
        EXPECT_EQ(c.expect_write_flag, sock->IsWriteShutdown());
        EXPECT_EQ(c.expect_read_flag, sock->IsReadShutdown());
        EXPECT_FALSE(sock->IsPeerWriteShutdown()); /* 本端发起, 与对端状态无关 */

        if (c.call_twice) {
            EXPECT_EQ(0, sock->Shutdown(c.how));
            EXPECT_EQ(c.expect_post_count, g_postSendWrCalls); /* 幂等: 不再 post */
        }
        if (c.bound) {
            DestroyCloseEnv(env);
        }
    }
}

/* all-inline compose messages (every slice <= 100B, large_idx == 0) must stamp the
 * slot head with the in-flight sentinel; previously user_ctx stayed 0, so the
 * matching ack was dropped as "slot idle" and the slot leaked until window deadlock */
TEST_F(UrmaSocketTest, ComposeAllInlineMessageStampAndAckRelease)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    auto env = MakeBoundCloseEnv();
    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

    /* force the compose plan: AUTO picks by ratio and Threshold steals all-tiny input */
    const auto savedPlanMode = UrmaSetting::UBS_TX_PLAN_MODE;
    UrmaSetting::UBS_TX_PLAN_MODE = TxPlanMode::COMPOSE;
    auto &pre = DataTxPreprocess::GetInstance();
    const auto savedPool = pre.pool;
    const auto savedInRange = pre.all_in_range;
    pre.pool = &g_composePool; /* all-tiny slices never dereference the pool */
    pre.all_in_range = true;

    char buf[100] = {0};
    struct iovec iov[2] = {{buf, 50}, {buf + 50, 50}};
    const uint64_t used_before = env.sock->send_buf_->Used();
    UrmaTxOps tx_ops(TEST_FD);
    auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
    errno = 0;
    ASSERT_EQ(static_cast<ssize_t>(100), tx_ops.WriteVOnce(sock, iov, 2, 0));
    ASSERT_EQ(1, g_postSendWrCalls);

    WriteImmData sent{g_lastNotifyData};
    ASSERT_EQ(static_cast<uint64_t>(PRE_WRITE_COMPOSE), sent.ubsocket.opcode);
    EXPECT_GT(env.sock->send_buf_->Used(), used_before); /* slot in flight */

    /* before the fix user_ctx stayed 0; now the head carries the in-flight sentinel */
    auto *head = reinterpret_cast<UrmaMessageHead *>(env.sock->send_buf_addr_ +
                                                     static_cast<uint64_t>(sent.ubsocket.buffer_offset) *
                                                         UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    EXPECT_EQ(URMA_INLINE_USER_CTX_SENTINEL, head->user_ctx);

    /* before the fix this ack was dropped as slot idle, Used never fell */
    WriteImmData ack{POST_WRITE, sent.ubsocket.buffer_offset, 0, TEST_FD};
    env.sock->HandleRecvCqe(ack);
    EXPECT_EQ(used_before, env.sock->send_buf_->Used());

    /* duplicate ack after release is discarded as slot idle */
    env.sock->HandleRecvCqe(ack);
    EXPECT_EQ(used_before, env.sock->send_buf_->Used());

    pre.pool = savedPool;
    pre.all_in_range = savedInRange;
    UrmaSetting::UBS_TX_PLAN_MODE = savedPlanMode;
    DestroyCloseEnv(env);
}

/* shutdown 与本端 IO 门控: SHUT_WR 后 writev 返回 EPIPE; SHUT_RD 后 readv 一次性返回 EOF 且不 post */
TEST_F(UrmaSocketTest, Shutdown_IOGating)
{
    /* SHUT_WR 后 writev 门控: -1/EPIPE (对齐 TCP send-after-shutdown) */
    {
        SCOPED_TRACE("case: wr_gates_writev_returns_epipe");
        auto env = MakeBoundCloseEnv();
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        ASSERT_EQ(0, env.sock->Shutdown(SHUT_WR));

        UrmaTxOps tx_ops(TEST_FD);
        auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
        struct iovec iov;
        iov.iov_base = const_cast<char *>("test");
        iov.iov_len = 4;
        errno = 0;
        EXPECT_EQ(-1, tx_ops.WriteVOnce(sock, &iov, 1, 0));
        EXPECT_EQ(EPIPE, errno);

        DestroyCloseEnv(env);
    }
    /* SHUT_RD: readv 立即返回 0/EOF (Linux 语义), 写侧不受影响、不 post */
    {
        SCOPED_TRACE("case: rd_readv_once_returns_eof_no_post");
        auto env = MakeBoundCloseEnv();

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

        errno = 0;
        EXPECT_EQ(0, env.sock->Shutdown(SHUT_RD));
        EXPECT_TRUE(env.sock->IsReadShutdown());
        EXPECT_FALSE(env.sock->IsWriteShutdown());
        EXPECT_EQ(0, g_postSendWrCalls);

        UrmaRxOps rx_ops(TEST_FD, 0, MakeSlotQueue());
        auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
        char buf[16];
        struct iovec iov;
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);
        errno = 0;
        EXPECT_EQ(0, rx_ops.ReadVOnce(sock, &iov, 1, 0)); /* EOF */

        DestroyCloseEnv(env);
    }
}

/* SHUTDOWN 走 SEND_WITH_IMM 零 payload: 不分配 send_buf 槽, 发送 CQE 到达前后
 * send_buf 占用恒为 0 (无 ctrl 槽需释放), socket 仍存活 */
TEST_F(UrmaSocketTest, Shutdown_Wr_SendImm_NoSendBufOccupation)
{
    auto env = MakeBoundCloseEnv();
    auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get()); /* 发送 CQE 按 fd 路由 */

    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    ASSERT_EQ(0, env.sock->Shutdown(SHUT_WR));
    ASSERT_EQ(1, g_postSendWrCalls);

    /* SEND_IMM 零 payload: imm 仅携带 SHUTDOWN opcode, 全程不占 send_buf */
    EXPECT_EQ(URMA_OPC_SEND_IMM, static_cast<int>(g_lastWrOpcode));
    WriteImmData imm{g_lastNotifyData};
    EXPECT_EQ(SHUTDOWN, imm.ubsocket.opcode);
    EXPECT_EQ(0U, env.sock->send_buf_->Used());

    /* WR 上屏: 发送 CQE 到达, 无本地副作用走兜底 continue, send_buf 保持 0 */
    auto cr = MakeShutdownSendCqe(0, TEST_FD, env.sock->CqeGeneration());
    UrmaBackend::Instance().HandleCqe(0, 1, &cr, nullptr);
    EXPECT_EQ(0U, env.sock->send_buf_->Used());

    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, nullptr);
    DestroyCloseEnv(env);
}

/* 对端已关/reset: SHUT_WR 不 post (通知不可达), 本端仍置 flag 维持半关闭语义 */
TEST_F(UrmaSocketTest, Shutdown_Wr_PeerClosedOrReset_SkipsPost)
{
    /* 对端 graceful CLOSE (对端 jetty 已销毁, post 只会收到 flush 错误 CQE) */
    {
        SCOPED_TRACE("case: peer_closed_skips_post");
        auto env = MakeBoundCloseEnv();
        WriteImmData imm;
        imm.ubsocket.opcode = CLOSE;
        env.sock->HandleRecvCqe(imm); /* 置 PeerCloseState::CLOSED */

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        EXPECT_EQ(0, env.sock->Shutdown(SHUT_WR));
        EXPECT_EQ(0, g_postSendWrCalls);
        EXPECT_TRUE(env.sock->IsWriteShutdown());
        DestroyCloseEnv(env);
    }
    /* 连接 reset (对端不可达, post 无意义) */
    {
        SCOPED_TRACE("case: peer_reset_skips_post");
        auto env = MakeBoundCloseEnv();
        MOCKER(::eventfd_write).stubs().will(returnValue(0)); /* OnPeerReset → NotifyClosed 路径 */
        env.sock->OnPeerReset();
        GlobalMockObject::verify();

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        EXPECT_EQ(0, env.sock->Shutdown(SHUT_WR));
        EXPECT_EQ(0, g_postSendWrCalls);
        EXPECT_TRUE(env.sock->IsWriteShutdown());
        DestroyCloseEnv(env);
    }
}

/* 对端半关闭 (SHUTDOWN opcode): 置 PeerCloseState::SHUT_WR + RDHUP 唤醒, readv 排空后 EOF,
 * 但不抑制本端 close 的 CLOSE post (只有 CLOSED 才抑制) */
TEST_F(UrmaSocketTest, PeerShutdownWrite_Behavior)
{
    /* 入口语义: SHUTDOWN opcode ≠ CLOSE, 仅注入 RDHUP (不含 HUP) */
    {
        SCOPED_TRACE("case: shutdown_opcode_marks_peer_write_shutdown");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);

        g_eventfd_write_count = 0;
        MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

        WriteImmData imm;
        imm.ubsocket.opcode = SHUTDOWN;
        imm.ubsocket.buffer_offset = 1;
        urma_sock->HandleRecvCqe(imm);

        EXPECT_TRUE(urma_sock->IsPeerWriteShutdown());
        EXPECT_FALSE(urma_sock->IsPeerClosed()); /* 半关闭 ≠ 全关闭 */
        EXPECT_FALSE(urma_sock->IsPeerReset());
        EXPECT_EQ(static_cast<uint32_t>(EPOLLRDHUP), urma_sock->GetReachEpollEvents()); /* 仅 RDHUP */
        EXPECT_EQ(1, g_eventfd_write_count);

        GlobalMockObject::verify();
    }
    /* 对端半关闭后 readv: 数据排尽后返回 0/EOF (FIN 语义) */
    {
        SCOPED_TRACE("case: peer_write_shutdown_readv_once_returns_eof");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        MOCKER(::eventfd_write).stubs().will(returnValue(0));
        WriteImmData imm;
        imm.ubsocket.opcode = SHUTDOWN;
        urma_sock->HandleRecvCqe(imm);
        GlobalMockObject::verify();

        UrmaRxOps rx_ops(TEST_FD, 0, MakeSlotQueue());
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        char buf[16];
        struct iovec iov;
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);
        errno = 0;
        EXPECT_EQ(0, rx_ops.ReadVOnce(sock, &iov, 1, 0)); /* 无数据 + 对端半关 → EOF */
    }
    /* 对端半关闭不抑制本端 close 的 CLOSE post — 对端仍在收, 必须通知 */
    {
        SCOPED_TRACE("case: peer_write_shutdown_does_not_suppress_close_post");
        ScopedClosePlaceholder placeholder(ScopedClosePlaceholder::Target::MOCK);
        ASSERT_TRUE(placeholder.Ready());
        auto env = MakeBoundCloseEnv();

        MOCKER(::eventfd_write).stubs().will(returnValue(0));
        WriteImmData imm;
        imm.ubsocket.opcode = SHUTDOWN;
        env.sock->HandleRecvCqe(imm);
        GlobalMockObject::verify();

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
        EXPECT_TRUE(env.sock->PostCloseToPeer(0)); /* post 成功, fd 号已被占位接管 */
        EXPECT_EQ(1, g_postSendWrCalls);
        WriteImmData close_imm{g_lastNotifyData};
        EXPECT_EQ(CLOSE, close_imm.ubsocket.opcode);

        DestroyCloseEnv(env);
    }
}

/* shutdown 入口拦截: URMA socket 走 Shutdown 虚方法 (含 post SHUTDOWN); 非管理 fd 透传 libc */
TEST_F(UrmaSocketTest, ShutdownEntry_Dispatch)
{
    /* URMA socket: 拦截并走虚方法 */
    {
        SCOPED_TRACE("case: urma_socket_intercepted");
        auto env = MakeBoundCloseEnv();
        auto sock = RefConvert<UrmaSocket, Socket>(env.sock);
        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, sock.Get());

        g_postSendWrCalls = 0;
        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

        errno = 0;
        EXPECT_EQ(0, ubsocket_shutdown(TEST_FD, SHUT_WR));
        EXPECT_EQ(1, g_postSendWrCalls);
        EXPECT_TRUE(env.sock->IsWriteShutdown());

        ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD, nullptr);
        DestroyCloseEnv(env);
    }
    /* 非 ubsocket 管理的 fd: 透传 libc (保持纯 TCP 兼容语义) */
    {
        SCOPED_TRACE("case: unmanaged_fd_passthrough_libc");
        (void)LibcApi::Load(); /* 确保 ptr 非 null, 再替换为记录型 mock */
        auto *orig_shutdown = LibcApi::shutdown_ptr;
        LibcApi::shutdown_ptr = MockLibcShutdownPassthrough;

        static const int UNMANAGED_FD = 9101;
        g_libcShutdownCalls = 0;
        errno = 0;
        EXPECT_EQ(0, ubsocket_shutdown(UNMANAGED_FD, SHUT_WR));
        EXPECT_EQ(1, g_libcShutdownCalls);

        LibcApi::shutdown_ptr = orig_shutdown;
    }
}

/* 对端状态是单向偏序 (NONE → SHUT_WR → CLOSED), CLOSED/RESET 为吸收态:
 * 终态后晚到的 SHUTDOWN/CLOSE/RESET 一律忽略 —— 既消除旧实现里"两个标志同时为真"的矛盾态,
 * 也保证已经上报过的读语义 (EOF / ECONNRESET) 不被后续事件翻转 */
TEST_F(UrmaSocketTest, PeerCloseState_AbsorbingTerminalStates)
{
    MOCKER(::eventfd_write).stubs().will(returnValue(0));

    /* SHUT_WR → CLOSED: 前进 (终态覆写半关闭态) */
    {
        SCOPED_TRACE("case: shut_wr_then_close_advances");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        WriteImmData shut_imm;
        shut_imm.ubsocket.opcode = SHUTDOWN;
        urma_sock->HandleRecvCqe(shut_imm);
        ASSERT_TRUE(urma_sock->IsPeerWriteShutdown());

        WriteImmData close_imm;
        close_imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(close_imm);
        EXPECT_TRUE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsPeerWriteShutdown());
        EXPECT_FALSE(urma_sock->IsPeerReset());
    }
    /* CLOSED 后晚到 SHUTDOWN: 吸收, 不得降级 */
    {
        SCOPED_TRACE("case: shutdown_after_closed_is_ignored");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        WriteImmData close_imm;
        close_imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(close_imm);
        ASSERT_TRUE(urma_sock->IsPeerClosed());

        WriteImmData shut_imm;
        shut_imm.ubsocket.opcode = SHUTDOWN;
        urma_sock->HandleRecvCqe(shut_imm);
        EXPECT_TRUE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsPeerWriteShutdown());
    }
    /* CLOSED 后晚到 reset: 吸收 —— 对端已有序关闭, 之后本端写失败产生的错误 CQE
     * 不应把已经上报的 EOF 翻转成 ECONNRESET */
    {
        SCOPED_TRACE("case: reset_after_closed_is_ignored");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        WriteImmData close_imm;
        close_imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(close_imm);
        ASSERT_TRUE(urma_sock->IsPeerClosed());

        urma_sock->OnPeerReset();
        EXPECT_TRUE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsPeerReset());
    }
    /* RESET 后晚到 CLOSE/SHUTDOWN: 吸收 (readv 仍以 ECONNRESET 优先) */
    {
        SCOPED_TRACE("case: reset_absorbs_late_close_and_shutdown");
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->OnPeerReset();
        ASSERT_TRUE(urma_sock->IsPeerReset());

        WriteImmData close_imm;
        close_imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(close_imm);
        WriteImmData shut_imm;
        shut_imm.ubsocket.opcode = SHUTDOWN;
        urma_sock->HandleRecvCqe(shut_imm);
        EXPECT_TRUE(urma_sock->IsPeerReset());
        EXPECT_FALSE(urma_sock->IsPeerClosed());
        EXPECT_FALSE(urma_sock->IsPeerWriteShutdown());
    }
}

/* 本端半关闭是位标志: SHUT_WR 之后再 SHUT_RD 必须合并为 SHUT_RDWR (POSIX 允许的调用序),
 * 反向同理; 重复调用同一方向幂等 (不再 post) */
TEST_F(UrmaSocketTest, Shutdown_WrThenRd_MergesLocalState)
{
    auto env = MakeBoundCloseEnv();
    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;

    ASSERT_EQ(0, env.sock->Shutdown(SHUT_WR));
    EXPECT_TRUE(env.sock->IsWriteShutdown());
    EXPECT_FALSE(env.sock->IsReadShutdown());

    ASSERT_EQ(0, env.sock->Shutdown(SHUT_RD)); /* 合并: 不能把写标志冲掉 */
    EXPECT_TRUE(env.sock->IsWriteShutdown());
    EXPECT_TRUE(env.sock->IsReadShutdown());
    EXPECT_EQ(1, g_postSendWrCalls); /* SHUT_RD 不产生新 post */

    ASSERT_EQ(0, env.sock->Shutdown(SHUT_WR)); /* 幂等 */
    EXPECT_TRUE(env.sock->IsWriteShutdown());
    EXPECT_EQ(1, g_postSendWrCalls);

    DestroyCloseEnv(env);
}

namespace {
/* Counts the reclaimer's Release calls so ack paths can be checked for lost or double releases. */
class CountingRingBuf : public UrmaSockRingBuf {
public:
    uint32_t releaseCount = 0;

    explicit CountingRingBuf(uint64_t capacity) : UrmaSockRingBuf(capacity) {}

    void Release(uint64_t offset, uint64_t size) noexcept override
    {
        releaseCount++;
        UrmaSockRingBuf::Release(offset, size);
    }
};
} // namespace

/* WRITE_IN_BAND whose offset is inside the ring but leaves no room for the fixed head: the frame
 * must be dropped before its head is read, so nothing is delivered and readability is not signalled. */
TEST_F(UrmaSocketTest, WriteInBandOffsetLeavesShortHeaderRejectedBeforeRead)
{
    auto env = MakeBoundCloseEnv(false);
    constexpr uint64_t ringSize = CloseTestEnv::SEND_BUF_SIZE;
    env.sock->conn_buf_size_ = static_cast<uint32_t>(ringSize + 8);
    env.sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    auto *beyond = reinterpret_cast<UrmaMessageHead *>(g_mock_buf + ringSize);
    beyond->sequence_no = 7;
    beyond->message_size = TEST_CHUNK;
    beyond->user_ctx = URMA_INLINE_USER_CTX_SENTINEL;

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    env.sock->rx_.rx_ops_ = &rxOps;
    MOCKER_CPP(&UrmaRxOps::ProcessDataReached).expects(never());
    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

    const uint32_t units = static_cast<uint32_t>(ringSize / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    env.sock->HandleRecvCqe(WriteImmData{WRITE_IN_BAND, units});

    EXPECT_EQ(0, g_eventfd_write_count);
    EXPECT_FALSE(env.sock->socket_readable_ready_.load());
    EXPECT_EQ(0u, env.sock->GetReachEpollEvents());
    EXPECT_EQ(URMA_INLINE_USER_CTX_SENTINEL, static_cast<uintptr_t>(beyond->user_ctx));
    GlobalMockObject::verify();
    env.sock->rx_.rx_ops_ = nullptr;
    DestroyCloseEnv(env);
}

/* POST_WRITE ack for an offset without a pending send record (user_ctx == 0): the ack is dropped
 * without releasing ring memory and without dereferencing the absent block_refs. */
TEST_F(UrmaSocketTest, PostWriteAckForInactiveOffsetRejectedWithoutRelease)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    UrmaSocket sock(TEST_FD);
    sock.event_fd_ = 8;
    sock.conn_buf_size_ = TEST_CAPACITY;
    memset(g_mock_buf, 0, TEST_CAPACITY);
    auto *ring = new CountingRingBuf(TEST_CAPACITY);
    AttachSendBuf(&sock, ring, reinterpret_cast<uintptr_t>(g_mock_buf));

    uint64_t offset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    auto *head = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    head->sequence_no = 42;
    head->message_size = TEST_CHUNK;
    head->user_ctx = 0; /* idle slot: nothing in flight for this offset */

    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = 42;
    sock.HandlePostWrite(ack);
    const uint32_t idleUnits = static_cast<uint32_t>(TEST_CAPACITY / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT - 1);
    WriteImmData neverUsed{POST_WRITE, idleUnits};
    neverUsed.ubsocket.seq = 42;
    sock.HandlePostWrite(neverUsed);

    EXPECT_EQ(0U, ring->releaseCount);
    EXPECT_EQ(TEST_CAPACITY - TEST_CHUNK, sock.send_buf_->Available());
    EXPECT_EQ(0U, static_cast<uintptr_t>(head->user_ctx));
    GlobalMockObject::verify();
}

/* The same POST_WRITE ack delivered three times: the tracked allocation is released exactly once
 * and the descriptor block's refcount is dropped exactly once. */
TEST_F(UrmaSocketTest, DuplicateAckReleasesTrackedAllocationExactlyOnce)
{
    MOCKER(eventfd_write).stubs().will(returnValue(0));
    UrmaSocket sock(TEST_FD);
    sock.event_fd_ = 8;
    sock.conn_buf_size_ = TEST_CAPACITY;
    auto *ring = new CountingRingBuf(TEST_CAPACITY);
    AttachSendBuf(&sock, ring, reinterpret_cast<uintptr_t>(g_mock_buf));

    Block block(nullptr, 0, 2);
    auto *refs = new std::vector<BlockRef>(1);
    refs->front().block = &block;
    memset(g_mock_buf, 0, TEST_CAPACITY);
    uint64_t offset = UINT64_MAX;
    ASSERT_TRUE(sock.send_buf_->Allocate(TEST_CHUNK, offset));
    constexpr uint64_t kSeq = 42;
    auto *head = reinterpret_cast<UrmaMessageHead *>(sock.send_buf_addr_ + offset);
    head->sequence_no = kSeq;
    head->message_size = TEST_CHUNK;
    head->user_ctx = reinterpret_cast<uintptr_t>(refs);

    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = kSeq;
    sock.HandlePostWrite(ack);
    EXPECT_EQ(1U, ring->releaseCount);
    EXPECT_EQ(1, block.nshared.load());
    sock.HandlePostWrite(ack);
    sock.HandlePostWrite(ack);

    EXPECT_EQ(1U, ring->releaseCount);
    EXPECT_EQ(1, block.nshared.load());
    EXPECT_EQ(TEST_CAPACITY, sock.send_buf_->Available());
    GlobalMockObject::verify();
}

/* PRE_WRITE whose first descriptor fits in the receive window but whose descriptor table crosses
 * the ring end: rejected before any block allocation, read-WR build or post. */
TEST_F(UrmaSocketTest, HandlePreWriteRejectsDescriptorSpanOutsideReceiveBuffer)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    memset(g_mock_buf, 0, CloseTestEnv::SEND_BUF_SIZE);
    constexpr uint64_t allocUnit = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;
    constexpr uint32_t units = 63;
    sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    sock->conn_buf_size_ =
        static_cast<uint32_t>(units * allocUnit + sizeof(UrmaMessageHead) + sizeof(PageBufferInMessage));
    auto *msg = reinterpret_cast<UrmaCtrlMessage *>(g_mock_buf + units * allocUnit);
    msg->head.sequence_no = 1;
    msg->head.opcode = static_cast<uint64_t>(PRE_WRITE);
    msg->head.data_count = 2;
    msg->head.message_size = static_cast<uint16_t>(4 * sizeof(PageBufferInMessage));
    auto *pages = reinterpret_cast<PageBufferInMessage *>(msg + 1);
    pages[0] = {0x1000, 4096};
    pages[1] = {0x2000, 4096};

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    sock->rx_.rx_ops_ = &rxOps;
    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    MOCKER_CPP(&UrmaRxOps::AllocBlocksForReq).expects(never());
    MOCKER_CPP(&UrmaRxOps::BuildReadWrs).expects(never());

    sock->HandleRecvCqe(WriteImmData{PRE_WRITE, units});

    EXPECT_EQ(0, g_postSendWrCalls);
    EXPECT_FALSE(sock->socket_readable_ready_.load());
    GlobalMockObject::verify();
    sock->rx_.rx_ops_ = nullptr;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockUrmaPostSendWrSuccess;
}

/* Every opcode that indexes the conn-buffer ring must drop an imm whose offset falls outside the
 * ring before touching memory, in both conn-buffer modes. */
TEST_F(UrmaSocketTest, HandleRecvCqeRejectsOffsetOutsideOpcodeRing)
{
    const IOOpcode opcodes[] = {PRE_WRITE, POST_WRITE, WRITE_IN_BAND, WRITE_IN_BAND_ACK,
                                PRE_WRITE_COMPOSE, POST_WRITE_COMPOSE};
    const ConnBufMode modes[] = {ConnBufMode::DEDICATED_CONN_BUF, ConnBufMode::SHARED_CONN_BUF};
    constexpr uint64_t ringSize = CloseTestEnv::SEND_BUF_SIZE;
    const uint32_t outsideUnits = static_cast<uint32_t>(ringSize / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT);
    auto *wild = reinterpret_cast<UrmaMessageHead *>(g_mock_buf + ringSize);
    wild->sequence_no = 5;
    wild->message_size = TEST_CHUNK;
    wild->user_ctx = URMA_INLINE_USER_CTX_SENTINEL; /* would validate if the range guard were missing */

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    for (const auto &mode : modes) {
        UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE = mode == ConnBufMode::SHARED_CONN_BUF;
        rxOps.SetConnBuf(mode, nullptr, nullptr);
        auto env = MakeBoundCloseEnv(false);
        env.sock->conn_buf_mode_ = mode;
        env.sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
        env.sock->rx_.rx_ops_ = &rxOps;
        auto *ring = new CountingRingBuf(ringSize);
        AttachSendBuf(env.sock.Get(), ring, reinterpret_cast<uintptr_t>(g_mock_buf));
        for (const auto &opcode : opcodes) {
            SCOPED_TRACE(std::string("mode=") + std::to_string(static_cast<int>(mode)) +
                         " opcode=" + std::to_string(static_cast<int>(opcode)));
            MOCKER_CPP(&UrmaRxOps::ProcessDataReached).expects(never());
            MOCKER(::eventfd_write).expects(never());
            WriteImmData imm{opcode, outsideUnits};
            imm.ubsocket.seq = 5;
            env.sock->HandleRecvCqe(imm);
            GlobalMockObject::verify();
            EXPECT_EQ(0U, ring->releaseCount);
            EXPECT_EQ(ringSize, env.sock->send_buf_->Available());
            EXPECT_EQ(URMA_INLINE_USER_CTX_SENTINEL, static_cast<uintptr_t>(wild->user_ctx));
            EXPECT_FALSE(env.sock->socket_readable_ready_.load());
            EXPECT_EQ(0u, env.sock->GetReachEpollEvents());
        }
        env.sock->rx_.rx_ops_ = nullptr;
        DestroyCloseEnv(env);
    }
    UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE = false;
    GlobalMockObject::verify();
}

/* A POST_WRITE ack that frees a send slot must wake a blocked writer: with EPOLLOUT armed the reach
 * bit and the eventfd fire at once; before that the wake-up is parked in writable_ready_. */
TEST_F(UrmaSocketTest, HandlePostWriteSignalsEpollOutAndBlockingWriter)
{
    auto env = MakeBoundCloseEnv(false);
    env.sock->event_fd_ = 8;
    env.sock->events_ = EPOLLIN;
    env.sock->writable_ready_ = false;
    g_eventfd_write_count = 0;
    MOCKER(::eventfd_write).stubs().will(invoke(MockEventfdWriteCounting));

    const uint64_t ack_size = UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT;

    auto ackSlot = [&env, ack_size](uint64_t seq) {
        uint64_t offset = UINT64_MAX;
        /* ACK offsets are encoded in URMA_SND_BUFF_ALLOC_UNIT units.  Using a
         * smaller test allocation makes the second slot at a non-encodable offset
         * and incorrectly acknowledges the already-freed first slot. */
        EXPECT_TRUE(env.sock->send_buf_->Allocate(ack_size, offset));
        auto *head = reinterpret_cast<UrmaMessageHead *>(env.sock->send_buf_addr_ + offset);
        head->sequence_no = seq;
        head->message_size = static_cast<uint16_t>(ack_size);
        head->user_ctx = URMA_INLINE_USER_CTX_SENTINEL;
        WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
        ack.ubsocket.seq = seq;
        env.sock->HandlePostWrite(ack);
    };

    ackSlot(1);
    EXPECT_TRUE(env.sock->writable_ready_.load());
    EXPECT_EQ(0, g_eventfd_write_count);
    EXPECT_EQ(0u, env.sock->GetReachEpollEvents() & EPOLLOUT);

    env.sock->writable_ready_ = false;
    env.sock->events_ = EPOLLIN | EPOLLOUT;
    ackSlot(2);
    EXPECT_NE(0u, env.sock->GetReachEpollEvents() & EPOLLOUT);
    EXPECT_EQ(1, g_eventfd_write_count);
    EXPECT_EQ(CloseTestEnv::SEND_BUF_SIZE, env.sock->send_buf_->Available());
    GlobalMockObject::verify();
    DestroyCloseEnv(env);
}

/* PRE_WRITE whose frame is too short for its own head + descriptor table (message_size smaller than
 * data_count needs): dropped before any block allocation, read-WR build or post. */
TEST_F(UrmaSocketTest, HandlePreWrite_IncompleteControlFrame_DropsFrame)
{
    auto sock = MakeRef<UrmaSocket>(TEST_FD);
    memset(g_mock_buf, 0, CloseTestEnv::SEND_BUF_SIZE);
    sock->recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_mock_buf);
    sock->conn_buf_size_ = CloseTestEnv::SEND_BUF_SIZE;
    auto *msg = reinterpret_cast<UrmaCtrlMessage *>(g_mock_buf);
    msg->head.sequence_no = 1;
    msg->head.opcode = static_cast<uint64_t>(PRE_WRITE);
    msg->head.data_count = 1;
    msg->head.message_size = static_cast<uint16_t>(sizeof(UrmaMessageHead) + sizeof(PageBufferInMessage) - 1);
    auto *pages = reinterpret_cast<PageBufferInMessage *>(msg + 1);
    pages[0] = {0x1000, 4096};

    const auto savedMode = UrmaSetting::UBS_EPOLL_MODE;
    UrmaSetting::UBS_EPOLL_MODE = POLLER;
    UrmaRxOps rxOps(TEST_FD, 0, MakeSlotQueue());
    UrmaSetting::UBS_EPOLL_MODE = savedMode;
    sock->rx_.rx_ops_ = &rxOps;
    g_postSendWrCalls = 0;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCapture;
    MOCKER_CPP(&UrmaRxOps::AllocBlocksForReq).expects(never());
    MOCKER_CPP(&UrmaRxOps::BuildReadWrs).expects(never());
    sock->HandleRecvCqe(WriteImmData{PRE_WRITE, 0});

    EXPECT_EQ(0, g_postSendWrCalls);
    EXPECT_FALSE(sock->socket_readable_ready_.load());
    GlobalMockObject::verify();
    sock->rx_.rx_ops_ = nullptr;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockUrmaPostSendWrSuccess;
}

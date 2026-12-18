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
#include <cerrno>
#include <cstring>
#include <memory>
#include <mockcpp/mockcpp.hpp>
#include <vector>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_scope_exit.h"
#include "core/ubsocket_socket.h"
#include "core/urma/fc/urma_fc_tx_credit_limiter.h"
#include "core/urma/jetty/urma_jetty_dedicated.h"
#include "core/urma/tx_rx/urma_data_tx_ops.h"
#include "core/urma/urma_backend.h"
#include "core/urma/urma_io_buf_pool.h"
#include "core/urma/urma_setting.h"
#include "core/urma/urma_socket.h"
#include "core/urma/urma_socket_types.h"
#include "iobuf/ubsocket_iobuf.h"
#include "under_api/urma/dl_urma_api.h"

using namespace ock::ubs;
using namespace ock::ubs::urma;

namespace {
static const int TEST_FD = 100;
static const uint32_t SEND_BUF_SIZE = 8192;
static uint8_t g_send_buf[SEND_BUF_SIZE];
static urma_target_seg_t g_local_tseg = {};

static urma_status_t MockPostSendWrSuccess(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    return URMA_SUCCESS;
}

static urma_status_t MockPostSendWrFail(urma_jetty_t *, urma_jfs_wr_t *, urma_jfs_wr_t **)
{
    return 1;
}

static const size_t BLOCK_SIZE = 8192;
static UrmaIoBufferPool g_dummy_alloc;
static std::vector<uintptr_t> g_largeIoAddrs;
static std::vector<uint32_t> g_largeIoLens;

/* MiniBlockHead / InRange 已内联进调用方，mock 拦不到：直接从真实初始化的池里取
 * mini block，让生产侧的内联实现自然判定为“池内”。 */
static char *AllocIoBlock()
{
    uintptr_t addr = 0;
    if (!g_dummy_alloc.fixed_allocator_.Allocate(addr)) {
        return nullptr;
    }
    auto *block = new (reinterpret_cast<void *>(addr))
        Block(reinterpret_cast<char *>(addr + sizeof(Block)), BLOCK_SIZE - sizeof(Block));
    block->nshared.store(100, std::memory_order_relaxed);
    return block->data;
}

static urma_target_seg_t *MockGetLocalTargetSeg(UrmaContextPtr ctx, uintptr_t)
{
    return &g_local_tseg;
}

static urma_status_t MockPostSendWrCaptureLargeIoAndFail(urma_jetty_t *, urma_jfs_wr_t *wr, urma_jfs_wr_t **)
{
    g_largeIoAddrs.clear();
    g_largeIoLens.clear();
    if (wr != nullptr && wr->rw.src.sge != nullptr) {
        const auto *ctrl = reinterpret_cast<const UrmaCtrlMessage *>(wr->rw.src.sge[0].addr);
        const auto *bufs = reinterpret_cast<const PageBufferInMessage *>(ctrl + 1);
        for (uint32_t i = 0; i < ctrl->head.data_count; ++i) {
            g_largeIoAddrs.push_back(bufs[i].addr);
            g_largeIoLens.push_back(bufs[i].size);
        }
    }
    return URMA_FAIL;
}

/* deterministic payload pattern: byte i = (i * 31 + seed) & 0xFF */
static void FillTestPayload(std::vector<char> &buf, unsigned seed)
{
    for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<char>((i * 31U + seed) & 0xFFU);
    }
}

/* Records (opcode, data_count, PRE_WRITE descriptors) of every posted control message, in wire
 * order. Used by the send-plan split-send tests to assert batch boundaries and ordering. */
struct PostedMsg {
    uint64_t opcode;
    uint32_t data_count;
    std::vector<uint64_t> addrs; /* PRE_WRITE only: descriptor addrs, empty otherwise */
};
static std::vector<PostedMsg> g_postedMsgs;

static urma_status_t MockPostSendWrRecordMsgs(urma_jetty_t *, urma_jfs_wr_t *wr, urma_jfs_wr_t **)
{
    if (wr != nullptr && wr->rw.src.sge != nullptr) {
        const auto *ctrl = reinterpret_cast<const UrmaCtrlMessage *>(wr->rw.src.sge[0].addr);
        PostedMsg msg;
        msg.opcode = WriteImmData(wr->rw.notify_data).ubsocket.opcode;
        msg.data_count = ctrl->head.data_count;
        if (msg.opcode == PRE_WRITE) {
            const auto *bufs = reinterpret_cast<const PageBufferInMessage *>(ctrl + 1);
            for (uint32_t i = 0; i < ctrl->head.data_count; ++i) {
                msg.addrs.push_back(bufs[i].addr);
            }
        }
        g_postedMsgs.push_back(msg);
    }
    return URMA_SUCCESS;
}

/* TX credit limiter wake-up hook: counts notifications only (single-threaded fixture). */
static int g_txFcNotifies = 0;
static int MockTxFcNotify(int, uint64_t)
{
    ++g_txFcNotifies;
    return 0;
}

/* Reserve `size` bytes in the send ring and stamp a self-consistent empty head on the
 * reserved region: the disconnect fallback walks the pending window chained by
 * head.message_size, and a reserved-never-written slot (message_size==0) is a foreign
 * state that truncates the walk. The stub keeps the chain aligned; user_ctx=0 makes it
 * skippable. @return false if the allocation failed. */
static bool ReserveSendBuf(const UrmaSocketPtr &urma_sock, uint64_t size)
{
    uint64_t preOffset = 0;
    const uint64_t real = urma_sock->send_buf_->Allocate(size, size, preOffset);
    if (real == 0) {
        return false;
    }
    auto *head = reinterpret_cast<UrmaMessageHead *>(g_send_buf + (preOffset & (SEND_BUF_SIZE - 1)));
    head->message_size = static_cast<uint16_t>(real);
    head->user_ctx = 0;
    return true;
}

/* Leave exactly `available` bytes free in the send area: the pre-allocation is intentionally never
 * released, so the allocator can only satisfy what fits in the remaining room. */
static bool LeaveSendBufAvailable(const UrmaSocketPtr &urma_sock, uint64_t available)
{
    if (!ReserveSendBuf(urma_sock, SEND_BUF_SIZE - available)) {
        return false;
    }
    return urma_sock->send_buf_->Available() == available;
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

/* Install the production ring provider on a test socket so ACK teardown takes the same path
 * as a bound connection instead of the legacy socket-only branch. */
static void AttachRingProvider(UrmaSocket *sock)
{
    sock->tx_buf_provider_ = CreateDedicatedSendBufProvider(*sock);
}

/* Install the ring provider on the tx ops for Writable()/provider-path assertions. */
static void AttachRingProvider(UrmaTxOps &tx, UrmaSocket *sock)
{
    /* The tx ops keeps a non-owning pointer; hold the provider for the fixture lifetime. */
    static std::unique_ptr<SendBufProvider> provider;
    provider = CreateDedicatedSendBufProvider(*sock);
    tx.SetConnBufResources(false, *provider);
}
} // namespace

class UrmaTxOpsTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        UrmaSetting::Init();
        UrmaSetting::UBS_CONN_SHARED_BUF_ENABLE = false;
        savedTxPlanMode_ = UrmaSetting::UBS_TX_PLAN_MODE;
        UrmaSetting::UBS_TX_PLAN_MODE = TxPlanMode::THRESHOLD;
        savedInlineThreshold_ = UrmaSetting::UBS_INLINE_DATA_THRESHOLD;
        /* 本 fixture 的 iov 尺寸(1500/4096)按 2048B 预算设计，固定开关避免默认值变化改变用例语义 */
        UrmaSetting::UBS_INLINE_DATA_THRESHOLD = 2048;
        /* Limiter disabled by default: only the TX FC cases opt in through Init(). */
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
        g_txFcNotifies = 0;

        dummy_jetty_ = static_cast<UrmaJetty *>(malloc(sizeof(UrmaJetty)));
        memset(dummy_jetty_, 0, sizeof(UrmaJetty));
        dummy_jetty_->ref_count_ = 1;
        /* UrmaJetty::PostSendWr now rejects a null raw handle before reaching the mocked SDK
         * entry. Give the dummy a non-null handle: the post mocks ignore it, but the guard needs
         * it to let the send path under test run. */
        static urma_jetty_t dummy_raw_jetty = {};
        dummy_jetty_->raw_jetty_ = &dummy_raw_jetty;
        dummy_dedicated_ = MakeRef<UrmaDedicatedJetty>(UrmaJettyPtr(dummy_jetty_));

        MOCKER(::eventfd).stubs().will(returnValue(TEST_FD));
        MOCKER(::close).stubs().will(returnValue(0));

        UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrSuccess;

        g_largeIoAddrs.clear();
        g_largeIoLens.clear();
        g_postedMsgs.clear();
        UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 64;
        UrmaSetting::UBS_WRITE_SMALL_THRESHOLD = 16;
        InitDummyAllocator();
        MOCKER_CPP(&UrmaBackend::GetAllocator).stubs().will(returnValue(&g_dummy_alloc));
        MOCKER_CPP(&UrmaIoBufferPool::get_local_target_seg).stubs().will(invoke(MockGetLocalTargetSeg));
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        UrmaApi::urma_post_jetty_send_wr_ptr = nullptr;
        UrmaApi::urma_post_jetty_recv_wr_ptr = nullptr;
        UrmaSetting::UBS_TX_PLAN_MODE = savedTxPlanMode_;
        UrmaSetting::UBS_INLINE_DATA_THRESHOLD = savedInlineThreshold_;
        UrmaFcTxCreditLimiter::Instance().Deactivate();
        UrmaFcTxCreditLimiter::Instance().Init(false, 0, nullptr);
        if (dummy_jetty_ != nullptr) {
            dummy_dedicated_ = nullptr; /* 释放 wrapper, 物理 dummy 剩测试自持的一份引用 */
            free(dummy_jetty_);
            dummy_jetty_ = nullptr;
        }
    }

    SocketPtr MakeTestSocket()
    {
        /* The static ring memory is shared across test cases: stale head fields left by a
         * previous case (payload bytes overlapping a user_ctx slot) would be misread as
         * in-flight block_refs by the disconnect fallback when this case's socket is
         * destroyed. Start every case from clean ring memory. */
        memset(g_send_buf, 0, sizeof(g_send_buf));
        auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
        urma_sock->event_fd_ = 42;
        urma_sock->conn_buf_size_ = SEND_BUF_SIZE;
        /* CalcJfsDepth() derives the notify cadence from conn_buf_size_; keep it non-zero so
         * seq_no % (depth / 4) does not divide by zero in the mocked TX path */
        AttachSendBuf(urma_sock.Get(), new (std::nothrow) UrmaSockRingBuf(SEND_BUF_SIZE),
                      reinterpret_cast<uintptr_t>(g_send_buf));
        urma_sock->local_ctrl_target_seg_ = &g_local_tseg;
        urma_sock->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dummy_dedicated_);
        urma_sock->rmt_recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_send_buf);
        return RefConvert<UrmaSocket, Socket>(urma_sock);
    }

    /* A socket on an arbitrary fd, registered in ArraySet so the scan can resolve it. @ring must
     * outlive the case (TearDown releases the set). */
    SocketPtr MakeRegisteredSocket(int fd, uint8_t *ring)
    {
        memset(ring, 0, SEND_BUF_SIZE);
        auto urma_sock = MakeRef<UrmaSocket>(fd);
        urma_sock->event_fd_ = 42;
        urma_sock->conn_buf_size_ = SEND_BUF_SIZE;
        AttachSendBuf(urma_sock.Get(), new (std::nothrow) UrmaSockRingBuf(SEND_BUF_SIZE),
                      reinterpret_cast<uintptr_t>(ring));
        urma_sock->local_ctrl_target_seg_ = &g_local_tseg;
        urma_sock->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dummy_dedicated_);
        urma_sock->rmt_recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_send_buf);
        auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);
        ArraySet<Socket>::GetInstance().OverrideItem(fd, sock.Get());
        return sock;
    }

    /* WriteLargeIO allocates mini blocks from the pool; initialize it for cases that fall back to
     * the copy path (e.g. a batch mixing in-pool and heap iovs). */
    void InitDummyAllocator()
    {
        allocator::FixedAllocatorOptions options;
        options.pool_space_start_tb = 96;
        options.pool_space_size_gb = 2;
        options.block_size_mb = 2;
        options.init_block_count = 1;
        options.mini_block_size_kb = 8;
        options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
            return UBS_OK;
        };
        g_dummy_alloc.options_ = options;
        ASSERT_EQ(UBS_OK, g_dummy_alloc.fixed_allocator_.Init(options));
    }

    UrmaJetty *dummy_jetty_ = nullptr;
    UrmaDedicatedJettyPtr dummy_dedicated_{nullptr};
    TxPlanMode savedTxPlanMode_ = TxPlanMode::MERGE;
    uint32_t savedInlineThreshold_ = 0;
};

TEST_F(UrmaTxOpsTest, WriteV_InvalidIovcnt_ReturnsZero)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    struct iovec iov;
    iov.iov_base = g_send_buf;
    iov.iov_len = 1;

    auto ret = tx.WriteV(sock, &iov, 0, 0);
    EXPECT_EQ(0, ret);

    ret = tx.WriteV(sock, &iov, -1, 0);
    EXPECT_EQ(0, ret);
}

TEST_F(UrmaTxOpsTest, WriteV_AllNullIovBase_ReturnsZero)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    struct iovec iov[2];
    iov[0].iov_base = nullptr;
    iov[0].iov_len = 10;
    iov[1].iov_base = nullptr;
    iov[1].iov_len = 20;

    auto ret = tx.WriteV(sock, iov, 2, 0);
    EXPECT_EQ(0, ret);
}

TEST_F(UrmaTxOpsTest, WriteV_NullSendBuf_ReturnsEnotconn)
{
    UrmaTxOps tx(TEST_FD);
    auto urma_sock = MakeRef<UrmaSocket>(TEST_FD);
    urma_sock->event_fd_ = 42;
    urma_sock->local_ctrl_target_seg_ = &g_local_tseg;
    urma_sock->jetty_ = RefStaticCast<UrmaAbstractJetty, UrmaDedicatedJetty>(dummy_dedicated_);
    urma_sock->rmt_recv_buf_addr_ = reinterpret_cast<uintptr_t>(g_send_buf);
    auto sock = RefConvert<UrmaSocket, Socket>(urma_sock);

    struct iovec iov;
    iov.iov_base = g_send_buf;
    iov.iov_len = 10;

    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(ENOTCONN, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_Closed_ReturnsEpipe)
{
    MOCKER(::eventfd_write).stubs().will(returnValue(0));

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    ASSERT_EQ(0, urma_sock->NotifyClosed());

    struct iovec iov;
    iov.iov_base = g_send_buf;
    iov.iov_len = 10;

    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EPIPE, errno);
}

/* 对端终结 (CLOSE opcode / 连接级错误) 后本端写不可达 — 走真实触发路径锁定「对端终结 ⇒ 不可写」,
 * 而不是只依赖 NotifyClosed 注入的 HUP 位间接判断 */
TEST_F(UrmaTxOpsTest, WriteV_PeerClosedOrReset_ReturnsEpipe)
{
    MOCKER(::eventfd_write).stubs().will(returnValue(0));

    struct iovec iov;
    iov.iov_base = g_send_buf;
    iov.iov_len = 10;

    {
        SCOPED_TRACE("case: peer_close_opcode");
        UrmaTxOps tx(TEST_FD);
        auto sock = MakeTestSocket();
        auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
        WriteImmData imm;
        imm.ubsocket.opcode = CLOSE;
        urma_sock->HandleRecvCqe(imm);
        ASSERT_TRUE(urma_sock->IsPeerClosed());

        errno = 0;
        EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
        EXPECT_EQ(EPIPE, errno);
    }
    {
        SCOPED_TRACE("case: connection_level_error_reset");
        UrmaTxOps tx(TEST_FD);
        auto sock = MakeTestSocket();
        auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
        urma_sock->OnPeerReset();
        ASSERT_TRUE(urma_sock->IsPeerReset());

        errno = 0;
        EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
        EXPECT_EQ(EPIPE, errno);
    }
}

TEST_F(UrmaTxOpsTest, WriteV_LargeIo_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();

    /* 本 fixture 固定阈值 2048B(有效 2024B)，4096B 才走 PRE_WRITE 大 IO 路径 */
    const size_t data_len = 4096;
    char *data = AllocIoBlock();
    memset(data, 'X', data_len);
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = data_len;

    auto *block = reinterpret_cast<Block *>(reinterpret_cast<uintptr_t>(data) - sizeof(Block));
    int nshared_before = block->nshared.load();

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, &iov, 1, flags);
    EXPECT_EQ(static_cast<ssize_t>(data_len), ret);

    EXPECT_EQ(nshared_before + 1, block->nshared.load());

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(1u, ctrl->head.data_count);
    auto *body = reinterpret_cast<PageBufferInMessage *>(ctrl + 1);
    EXPECT_EQ(reinterpret_cast<uint64_t>(data), body[0].addr);
    EXPECT_EQ(data_len, body[0].size);
}

/* 2×1500B: 每个 iov 均低于内联阈值但总量超阈值 → 不再拼成一条大包 ctrl 消息,
 * 而是按序拆成两条 WRITE_IN_BAND inline 消息, 接收端逐条感知 */
TEST_F(UrmaTxOpsTest, WriteV_MultiSmallIov_TotalOverThreshold_SplitIntoOrderedInlineBatches)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto *urmaSock = RefStaticCastToRaw<UrmaSocket>(sock);
    const auto oldAckTimeout = UrmaSetting::UBS_TX_ACK_TIMEOUT_MS;
    auto restoreAckTimeout = MakeScopeExit([oldAckTimeout] { UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = oldAckTimeout; });
    UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = 1000;
    urmaSock->create_type_ = SOCK_CREATE_TYPE_CONNECT;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    const size_t len1 = 1500;
    const size_t len2 = 1500;
    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'A', len1);
    memset(data2, 'B', len2);
    struct iovec iov[2];
    iov[0].iov_base = data1;
    iov[0].iov_len = len1;
    iov[1].iov_base = data2;
    iov[1].iov_len = len2;

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 2, flags);
    EXPECT_EQ(static_cast<ssize_t>(len1 + len2), ret);
    EXPECT_EQ(2U, urmaSock->tx_ack_timer_.tx_inflight_count_.load());
    EXPECT_GT(urmaSock->tx_ack_timer_.tx_last_time_.load(), 0U);

    /* 两条 inline post, 各携带一个 iov 的 payload, 顺序与 iov 一致 */
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[0].opcode);
    EXPECT_EQ(static_cast<uint32_t>(len1), g_postedMsgs[0].data_count);
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[1].opcode);
    EXPECT_EQ(static_cast<uint32_t>(len2), g_postedMsgs[1].data_count);

    auto *ctrl1 = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl1) + URMA_INLINE_MESSAGE_CTRL_COST), data1, len1));
    auto *ctrl2 = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + ctrl1->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl2) + URMA_INLINE_MESSAGE_CTRL_COST), data2, len2));
}

TEST_F(UrmaTxOpsTest, WriteV_SecondInlinePostFails_RecordsSuccessfulPrefix)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto *urmaSock = RefStaticCastToRaw<UrmaSocket>(sock);
    const auto oldAckTimeout = UrmaSetting::UBS_TX_ACK_TIMEOUT_MS;
    auto restoreAckTimeout = MakeScopeExit([oldAckTimeout] { UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = oldAckTimeout; });
    UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = 1000;
    urmaSock->create_type_ = SOCK_CREATE_TYPE_CONNECT;
    UrmaApi::urma_post_jetty_send_wr_ptr = [](urma_jetty_t *jetty, urma_jfs_wr_t *wr, urma_jfs_wr_t **badWr) {
        return g_postedMsgs.empty() ? MockPostSendWrRecordMsgs(jetty, wr, badWr) : URMA_FAIL;
    };

    char first[1500]{};
    char second[1500]{};
    struct iovec iov[] = {{first, sizeof(first)}, {second, sizeof(second)}};
    EXPECT_EQ(static_cast<ssize_t>(sizeof(first)), tx.WriteV(sock, iov, 2, 0));
    EXPECT_EQ(1U, urmaSock->tx_ack_timer_.tx_inflight_count_.load());
    EXPECT_GT(urmaSock->tx_ack_timer_.tx_last_time_.load(), 0U);
}

/* 2×4096B (单 iov 超阈值, 未过大包累积阈值): 合并为一条 PRE_WRITE ctrl 消息(2 个描述符) */
TEST_F(UrmaTxOpsTest, WriteV_MultiLargeIov_UnderBatchThreshold_SinglePreWrite)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    const size_t len1 = 4096;
    const size_t len2 = 4096;
    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'A', len1);
    memset(data2, 'B', len2);
    struct iovec iov[2];
    iov[0].iov_base = data1;
    iov[0].iov_len = len1;
    iov[1].iov_base = data2;
    iov[1].iov_len = len2;

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 2, flags);
    EXPECT_EQ(static_cast<ssize_t>(len1 + len2), ret);

    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_EQ(2U, g_postedMsgs[0].data_count);
    ASSERT_EQ(2U, g_postedMsgs[0].addrs.size());
    EXPECT_EQ(reinterpret_cast<uint64_t>(data1), g_postedMsgs[0].addrs[0]);
    EXPECT_EQ(reinterpret_cast<uint64_t>(data2), g_postedMsgs[0].addrs[1]);
}

/* 大包累积阈值=2: 第 3 个 large iov 使计数超过阈值触发冲刷(3 描述符), 尾部再冲刷剩余(1 描述符) */
TEST_F(UrmaTxOpsTest, WriteV_LargeBatch_FlushedWhenIovCountExceedsThreshold)
{
    UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 2;
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data[4];
    struct iovec iov[4];
    for (int i = 0; i < 4; i++) {
        data[i] = AllocIoBlock();
        memset(data[i], 'A' + i, 4096);
        iov[i].iov_base = data[i];
        iov[i].iov_len = 4096;
    }

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 4, flags);
    EXPECT_EQ(static_cast<ssize_t>(4 * 4096), ret);

    /* count > 阈值才冲刷: [iov0..iov2] 一批, [iov3] 尾批, 批内顺序保持 */
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_EQ(3U, g_postedMsgs[0].data_count);
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[1].opcode);
    EXPECT_EQ(1U, g_postedMsgs[1].data_count);
    ASSERT_EQ(3U, g_postedMsgs[0].addrs.size());
    EXPECT_EQ(reinterpret_cast<uint64_t>(data[0]), g_postedMsgs[0].addrs[0]);
    EXPECT_EQ(reinterpret_cast<uint64_t>(data[1]), g_postedMsgs[0].addrs[1]);
    EXPECT_EQ(reinterpret_cast<uint64_t>(data[2]), g_postedMsgs[0].addrs[2]);
    ASSERT_EQ(1U, g_postedMsgs[1].addrs.size());
    EXPECT_EQ(reinterpret_cast<uint64_t>(data[3]), g_postedMsgs[1].addrs[0]);
}

/* 小包合并阈值=2: 每批最多 2 个小 iov, 4 个各 100B 的 iov 拆成两条 WRITE_IN_BAND */
TEST_F(UrmaTxOpsTest, WriteV_SmallBatch_FlushedWhenIovCountExceedsThreshold)
{
    UrmaSetting::UBS_WRITE_SMALL_THRESHOLD = 2;
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data[4];
    struct iovec iov[4];
    for (int i = 0; i < 4; i++) {
        data[i] = AllocIoBlock();
        memset(data[i], 'A' + i, 100);
        iov[i].iov_base = data[i];
        iov[i].iov_len = 100;
    }

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 4, flags);
    EXPECT_EQ(static_cast<ssize_t>(4 * 100), ret);

    /* [iov0, iov1] 一批, [iov2, iov3] 一批, 每批 200B */
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[0].opcode);
    EXPECT_EQ(200U, g_postedMsgs[0].data_count);
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[1].opcode);
    EXPECT_EQ(200U, g_postedMsgs[1].data_count);

    auto *ctrl1 = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl1) + URMA_INLINE_MESSAGE_CTRL_COST), data[0], 100));
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl1) + URMA_INLINE_MESSAGE_CTRL_COST) + 100, data[1], 100));
    auto *ctrl2 = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + ctrl1->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl2) + URMA_INLINE_MESSAGE_CTRL_COST), data[2], 100));
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl2) + URMA_INLINE_MESSAGE_CTRL_COST) + 100, data[3], 100));
}

/* [大, 小, 大] 混合: 类型切换点即时冲刷 — 大包批仅1个iov(未过阈值)也先发,
 * 小包批仅1个iov(未溢出)也随后发, wire 顺序与 iov 顺序一致 */
TEST_F(UrmaTxOpsTest, WriteV_MixedLargeSmallIov_PreservesWireOrder)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    InitDummyAllocator();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *large1 = AllocIoBlock();
    char *large2 = AllocIoBlock();
    memset(large1, 'L', 4096);
    memset(large2, 'R', 4096);
    char small[100];
    memset(small, 's', sizeof(small));

    struct iovec iov[3];
    iov[0].iov_base = large1;
    iov[0].iov_len = 4096;
    iov[1].iov_base = small;
    iov[1].iov_len = sizeof(small);
    iov[2].iov_base = large2;
    iov[2].iov_len = 4096;

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 3, flags);
    EXPECT_EQ(static_cast<ssize_t>(2 * 4096 + sizeof(small)), ret);

    ASSERT_EQ(3U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    ASSERT_EQ(1U, g_postedMsgs[0].addrs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[1].opcode);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(small)), g_postedMsgs[1].data_count);
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[2].opcode);
    ASSERT_EQ(1U, g_postedMsgs[2].addrs.size());
}

/* 规则6最简锚点: [大, 小] 两批均未达各自冲刷阈值, 大→小切换时单iov大包批立即发出,
 * 尾部单iov小包批随后发出 — 两批独立成消息, 不合并、不延迟到遍历中间状态 */
TEST_F(UrmaTxOpsTest, WriteV_TypeSwitch_FlushesSingleIovBatches)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    InitDummyAllocator();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *large = AllocIoBlock();
    memset(large, 'L', 4096);
    char small[100];
    memset(small, 's', sizeof(small));

    struct iovec iov[2];
    iov[0].iov_base = large;
    iov[0].iov_len = 4096;
    iov[1].iov_base = small;
    iov[1].iov_len = sizeof(small);

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 2, flags);
    EXPECT_EQ(static_cast<ssize_t>(4096 + sizeof(small)), ret);

    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    ASSERT_EQ(1U, g_postedMsgs[0].addrs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[1].opcode);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(small)), g_postedMsgs[1].data_count);
}

/* 零分配区间的求和锚点: 大包批区间 [大, null(len>0)] 夹杂 null 项时, 区间求和
 * 跳过 null — 返回值不得虚增 null 项的 len, 描述符亦只含有效 iov */
TEST_F(UrmaTxOpsTest, WriteV_NullIovInsideBatch_DoesNotInflateReturn)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    InitDummyAllocator();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *large = AllocIoBlock();
    memset(large, 'L', 4096);
    char small[100];
    memset(small, 's', sizeof(small));

    struct iovec iov[3];
    iov[0].iov_base = large;
    iov[0].iov_len = 4096;
    iov[1].iov_base = nullptr; /* null 但 len 非零: 不得计入任何 total */
    iov[1].iov_len = 9999;
    iov[2].iov_base = small;
    iov[2].iov_len = sizeof(small);

    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, iov, 3, flags);
    EXPECT_EQ(static_cast<ssize_t>(4096 + sizeof(small)), ret); /* 而非 +9999 */

    /* 大→小切换冲刷的 large 批区间为 [0,2)(含 null 项), 但只产生 1 个描述符 */
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    ASSERT_EQ(1U, g_postedMsgs[0].addrs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[1].opcode);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(small)), g_postedMsgs[1].data_count);
}

TEST_F(UrmaTxOpsTest, WriteV_LargeIo_PostWriteImmFail_ReturnsEagain)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;

    char *data = AllocIoBlock();
    memset(data, 'X', 4096);
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = 4096;

    errno = 0;
    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, &iov, 1, flags);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

/* A credit-admitted batch that fails before it reaches the peer can never be acked. The executor
 * must refund the batch's READ payload directly instead of leaving the global gate permanently
 * consumed. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_PostFailureRefundsCredit)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8192, MockTxFcNotify);

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;

    char *data = AllocIoBlock();
    memset(data, 'X', 4096);
    struct iovec iov = {data, 4096};

    errno = 0;
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, flags));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_TRUE(limiter.CanAcquire(4096));
    EXPECT_EQ(8192U, limiter.AcquireCredit(8192));
}

/*
 * Ack rollback on post failure: the slot in-flight flag must be cleared and the slot
 * released (.seq is 0 on the first send). If a stamp remains in the slot, a message
 * reusing it later is misjudged by a late ack: double Release + delete of already
 * freed block_refs (same root as the 282 full-mesh coredump), verified with dual
 * assertions on the refcount and accounting invariants.
 */
TEST_F(UrmaTxOpsTest, WriteV_LargeIo_PostWriteImmFail_RollsBackSlotStamp)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;

    char *data = AllocIoBlock();
    memset(data, 'X', 4096);
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = 4096;

    errno = 0;
    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, flags));
    EXPECT_EQ(EAGAIN, errno);
    /* 回滚完整: 槽位已 Release, 容量恢复满额 */
    EXPECT_EQ(SEND_BUF_SIZE, urma_sock->send_buf_->Available());

    /* No residual stamp: when the failed message's seq(0)/offset(0) ack arrives, the
     * slot is no longer in flight (user_ctx=0) and the ack must be dropped. Had the
     * flag not been cleared, this would double Release + delete the freed vector
     * (crash) and DecRef the block repeatedly (nshared 100->99) */
    WriteImmData ack{POST_WRITE, 0};
    ack.ubsocket.seq = 0;
    urma_sock->HandleRecvCqe(ack);
    auto *sent_block = reinterpret_cast<Block *>(data - sizeof(Block)); /* AllocIoBlock 在块首构造 Block */
    EXPECT_EQ(100, sent_block->nshared.load());
    EXPECT_EQ(SEND_BUF_SIZE, urma_sock->send_buf_->Available());
}

TEST_F(UrmaTxOpsTest, WriteV_LargeIo_AllocFail_ReturnsEagain)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);

    ASSERT_TRUE(ReserveSendBuf(urma_sock, SEND_BUF_SIZE - 64UL));

    char *data = AllocIoBlock();
    memset(data, 'X', 4096);
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = 4096;

    errno = 0;
    uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    auto ret = tx.WriteV(sock, &iov, 1, flags);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_LargeIoCopiesSparseIovAcrossAllocatedBlocks)
{
    allocator::FixedAllocatorOptions options;
    options.pool_space_start_tb = 96;
    options.pool_space_size_gb = 2;
    options.block_size_mb = 2;
    options.init_block_count = 1;
    options.mini_block_size_kb = 8;
    options.expanded_callback = [](uintptr_t, uint64_t, uint32_t) {
        return UBS_OK;
    };
    g_dummy_alloc.options_ = options;
    ASSERT_EQ(UBS_OK, g_dummy_alloc.fixed_allocator_.Init(options));

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrCaptureLargeIoAndFail;

    std::vector<char> first(4000);
    std::vector<char> second(5000);
    FillTestPayload(first, 17);
    FillTestPayload(second, 29);
    struct iovec iov[4] = {};
    iov[0].iov_len = 13;
    iov[1].iov_base = first.data();
    iov[1].iov_len = first.size();
    iov[2].iov_len = 7;
    iov[3].iov_base = second.data();
    iov[3].iov_len = second.size();

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov, 4, 0));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_EQ(2U, g_largeIoAddrs.size());
    ASSERT_EQ(2U, g_largeIoLens.size());

    const size_t firstBlockSize = BLOCK_SIZE - sizeof(Block);
    EXPECT_EQ(firstBlockSize, g_largeIoLens[0]);
    EXPECT_EQ(first.size() + second.size() - firstBlockSize, g_largeIoLens[1]);
    EXPECT_EQ(0, memcmp(reinterpret_cast<const void *>(g_largeIoAddrs[0]), first.data(), first.size()));
    EXPECT_EQ(0, memcmp(reinterpret_cast<const char *>(g_largeIoAddrs[0]) + first.size(), second.data(),
                        firstBlockSize - first.size()));
    EXPECT_EQ(0, memcmp(reinterpret_cast<const void *>(g_largeIoAddrs[1]),
                        second.data() + firstBlockSize - first.size(), g_largeIoLens[1]));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();

    char data[] = "hello";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(static_cast<ssize_t>(sizeof(data)), ret);

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(data)), ctrl->head.data_count);
    EXPECT_EQ(UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT, ctrl->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data, sizeof(data)));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_NullIovSkipped_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();

    char data[] = "world";
    struct iovec iov[3];
    iov[0].iov_base = nullptr;
    iov[0].iov_len = 10;
    iov[1].iov_base = data;
    iov[1].iov_len = sizeof(data);
    iov[2].iov_base = nullptr;
    iov[2].iov_len = 20;

    auto ret = tx.WriteV(sock, iov, 3, 0);
    EXPECT_EQ(static_cast<ssize_t>(sizeof(data)), ret);

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(data)), ctrl->head.data_count);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data, sizeof(data)));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_MultiIov_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();

    char data1[] = "hello";
    char data2[] = "world";
    struct iovec iov[2];
    iov[0].iov_base = data1;
    iov[0].iov_len = sizeof(data1);
    iov[1].iov_base = data2;
    iov[1].iov_len = sizeof(data2);

    auto ret = tx.WriteV(sock, iov, 2, 0);
    size_t total = sizeof(data1) + sizeof(data2);
    EXPECT_EQ(static_cast<ssize_t>(total), ret);

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(static_cast<uint32_t>(total), ctrl->head.data_count);
    char expected[sizeof(data1) + sizeof(data2)];
    memcpy(expected, data1, sizeof(data1));
    memcpy(expected + sizeof(data1), data2, sizeof(data2));
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), expected, sizeof(expected)));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_PostWriteImmFail_ReturnsEagain)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;

    char data[] = "hello";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_RingBufWrap_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);

    uint64_t pre_offset = 0;
    urma_sock->send_buf_->Allocate(SEND_BUF_SIZE - 64UL, pre_offset);
    urma_sock->send_buf_->Release(pre_offset, SEND_BUF_SIZE - 64UL);

    char data[] = "abcde";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(static_cast<ssize_t>(sizeof(data)), ret);

    uintptr_t buf_offset = SEND_BUF_SIZE - 64UL;
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + buf_offset);
    EXPECT_EQ(static_cast<uint32_t>(sizeof(data)), ctrl->head.data_count);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data, sizeof(data)));
}

TEST_F(UrmaTxOpsTest, WriteV_InlineAllocFail_ReturnsEagain)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);

    ASSERT_TRUE(ReserveSendBuf(urma_sock, SEND_BUF_SIZE - 64UL));

    char data[] = "testdata";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_BlockTooSmall_SendsPayloadPrefix)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    ASSERT_TRUE(LeaveSendBufAvailable(urma_sock, 1088UL)); /* 1088 - 32 = 1056 payload bytes fit */

    std::vector<char> data(1522);
    FillTestPayload(data, 7);
    struct iovec iov;
    iov.iov_base = data.data();
    iov.iov_len = data.size();

    /* TEST_FD is mocked as non-blocking, so the caller gets the short write back */
    const auto ret = tx.WriteV(sock, &iov, 1, 0);

    EXPECT_EQ(static_cast<ssize_t>(1056), ret);
    EXPECT_EQ(0UL, urma_sock->send_buf_->Available());
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + (SEND_BUF_SIZE - 1088UL));
    EXPECT_EQ(1056U, ctrl->head.data_count); /* the copied prefix, never the requested total */
    EXPECT_EQ(1088U, ctrl->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data.data(), 1056U));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_BlockTooSmall_MinBlockBoundary)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    ASSERT_TRUE(LeaveSendBufAvailable(urma_sock, 1024UL));

    std::vector<char> data(2000);
    FillTestPayload(data, 11);
    struct iovec iov;
    iov.iov_base = data.data();
    iov.iov_len = data.size();

    const auto ret = tx.WriteV(sock, &iov, 1, 0);

    EXPECT_EQ(static_cast<ssize_t>(992), ret); /* 1024 - sizeof(Block) */
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + (SEND_BUF_SIZE - 1024UL));
    EXPECT_EQ(992U, ctrl->head.data_count);
    EXPECT_EQ(1024U, ctrl->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data.data(), 992U));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_BlockEnough_SendsWholePayload)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    ASSERT_TRUE(LeaveSendBufAvailable(urma_sock, 2048UL));

    std::vector<char> data(1522);
    FillTestPayload(data, 3);
    struct iovec iov;
    iov.iov_base = data.data();
    iov.iov_len = data.size();

    const auto ret = tx.WriteV(sock, &iov, 1, 0);

    EXPECT_EQ(static_cast<ssize_t>(1522), ret);
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + (SEND_BUF_SIZE - 2048UL));
    EXPECT_EQ(1522U, ctrl->head.data_count);
    /* Allocate() now returns the exact rounded size (ctrl + payload), not the whole best-effort block */
    EXPECT_EQ(1664U, ctrl->head.message_size);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), data.data(), data.size()));
}

TEST_F(UrmaTxOpsTest, WriteV_Inline_BlockTooSmall_SplitsInsideSecondIov)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    ASSERT_TRUE(LeaveSendBufAvailable(urma_sock, 1088UL));

    std::vector<char> first(1000);
    std::vector<char> second(600);
    FillTestPayload(first, 1);
    FillTestPayload(second, 2);
    struct iovec iov[2];
    iov[0].iov_base = first.data();
    iov[0].iov_len = first.size();
    iov[1].iov_base = second.data();
    iov[1].iov_len = second.size();

    const auto ret = tx.WriteV(sock, iov, 2, 0);

    EXPECT_EQ(static_cast<ssize_t>(1056), ret);
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + (SEND_BUF_SIZE - 1088UL));
    EXPECT_EQ(1056U, ctrl->head.data_count);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST), first.data(), first.size()));
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(ctrl) + URMA_INLINE_MESSAGE_CTRL_COST) + first.size(), second.data(),
                        56U));
}

TEST_F(UrmaTxOpsTest, WriteV_BlockingFd_ShortWriteReturnsPrefixAndCallerCanRetry)
{
    int fdPair[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fdPair));
    auto closeFds = MakeScopeExit([&]() {
        ::syscall(SYS_close, fdPair[0]);
        ::syscall(SYS_close, fdPair[1]);
    });
    ASSERT_EQ(0, ::fcntl(fdPair[0], F_GETFL, 0) & O_NONBLOCK);

    UrmaTxOps tx(fdPair[0]);
    auto sock = MakeTestSocket();
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock);
    urmaSock->raw_socket_ = fdPair[0];
    const uint64_t preSize = SEND_BUF_SIZE - 1088UL;
    ASSERT_TRUE(ReserveSendBuf(urmaSock, preSize));

    std::vector<char> data(1522);
    FillTestPayload(data, 5);
    struct iovec iov = {data.data(), data.size()};
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    EXPECT_EQ(1056, tx.WriteV(sock, &iov, 1, 0));
    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(1056U, g_postedMsgs[0].data_count);
    auto *firstCtrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf + preSize);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(firstCtrl) + URMA_INLINE_MESSAGE_CTRL_COST), data.data(), 1056U));

    urmaSock->send_buf_->Release(0, preSize);
    struct iovec remainder = {data.data() + 1056U, data.size() - 1056U};
    EXPECT_EQ(466, tx.WriteV(sock, &remainder, 1, 0));
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(466U, g_postedMsgs[1].data_count);
    auto *secondCtrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    EXPECT_EQ(0, memcmp((reinterpret_cast<char *>(secondCtrl) + URMA_INLINE_MESSAGE_CTRL_COST),
                        data.data() + 1056U, 466U));
}

TEST_F(UrmaTxOpsTest, WriteV_BlockingFd_BufferFullReturnsEagain)
{
    int fdPair[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fdPair));
    auto closeFds = MakeScopeExit([&]() {
        ::syscall(SYS_close, fdPair[0]);
        ::syscall(SYS_close, fdPair[1]);
    });
    ASSERT_EQ(0, ::fcntl(fdPair[0], F_GETFL, 0) & O_NONBLOCK);

    UrmaTxOps tx(fdPair[0]);
    auto sock = MakeTestSocket();
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock);
    urmaSock->raw_socket_ = fdPair[0];
    ASSERT_TRUE(LeaveSendBufAvailable(urmaSock, 64UL));
    char data[] = "full buffer";
    struct iovec iov = {data, sizeof(data)};

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_LocalClose_ReturnsEpipe)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    sock->State(SOCK_STAT_CLOSE);
    sock->OnLocalClose();
    char data[] = "closed";
    struct iovec iov = {data, sizeof(data)};

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(EPIPE, errno);
}

TEST_F(UrmaTxOpsTest, WriteV_Eagain_BufferFull_ClearsReachEpollOut)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetEvents(EPOLLOUT); /* 模拟已注册 EPOLLOUT */
    urma_sock->SetReachEpollEvents(EPOLLOUT);

    ASSERT_TRUE(ReserveSendBuf(urma_sock, SEND_BUF_SIZE - 64UL));

    char data[] = "testdata";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);
    /* 发送缓冲仍满：EPOLLOUT 达位被清，LT 不再空转 */
    EXPECT_EQ(0u, urma_sock->GetReachEpollEvents() & EPOLLOUT);
}

TEST_F(UrmaTxOpsTest, WriteV_Eagain_PostFail_ClearsReachEpollOut_AndRearms)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;
    MOCKER(::eventfd_write).stubs().will(returnValue(0));
    urma_sock->SetEvents(EPOLLOUT);
    urma_sock->SetReachEpollEvents(EPOLLOUT);

    char data[] = "hello";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);
    /* post 失败但发送缓冲已回滚（仍可写）：复查后 EPOLLOUT 达位重灌，LT 持续上报 */
    EXPECT_NE(0u, urma_sock->GetReachEpollEvents() & EPOLLOUT);
}

TEST_F(UrmaTxOpsTest, WriteV_DontWait_ReturnsEagainWithoutWaiting)
{
    int fd_pair[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fd_pair));

    UrmaTxOps tx(fd_pair[0]);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->raw_socket_ = fd_pair[0]; /* real blocking fd with MSG_DONTWAIT */

    ASSERT_TRUE(ReserveSendBuf(urma_sock, SEND_BUF_SIZE - 64UL)); /* fill send buf -> EAGAIN */

    char data[] = "dontwait writev";
    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = sizeof(data);

    errno = 0;
    ssize_t ret = tx.WriteV(sock, &iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK | UBS_IO_FLAG_DONT_WAIT);

    EXPECT_EQ(-1, ret);
    EXPECT_EQ(EAGAIN, errno);

    ASSERT_EQ(0, ::close(fd_pair[0]));
    ASSERT_EQ(0, ::close(fd_pair[1]));
}

/* ---------------- TX pre-write credit flow control ---------------- */

/* K == 0 short circuit: an INLINE-only plan posts no PRE_WRITE descriptor, so admission must not
 * be entered at all (Acquire(0) == 0 would otherwise read as "exhausted" and park forever). */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_InlineOnlyPlanDoesNotConsumeCredit)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    char data[100] = {};
    struct iovec iov = {data, sizeof(data)};

    EXPECT_EQ(static_cast<ssize_t>(sizeof(data)), tx.WriteV(sock, &iov, 1, 0));
    /* the only credit is still free: no descriptor was admitted, and nothing was parked */
    EXPECT_TRUE(limiter.CanAcquire(1));
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(1U, limiter.AcquireCredit(1));
    EXPECT_EQ(0U, limiter.AcquireCredit(1));
}

/* Provider-backed Writable() must include the TX gate, not just send-buffer space; otherwise
 * EPOLLOUT remains latched while every PRE_WRITE is denied. */
TEST_F(UrmaTxOpsTest, Writable_TxFc_ProviderHonorsCredit)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);
    ASSERT_EQ(1U, limiter.AcquireCredit(1));

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    AttachRingProvider(tx, urma_sock.Get());

    EXPECT_FALSE(tx.Writable(sock));
    limiter.ReleaseCredit(1);
    EXPECT_TRUE(tx.Writable(sock));
}

/* Disabled baseline: no accounting, no parking, no wake-ups. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_DisabledLimiterNeverParksOrCharges)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    ASSERT_FALSE(limiter.Enabled()); /* SetUp leaves the limiter switched off */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    char *data = AllocIoBlock();
    memset(data, 'Z', 4096);
    struct iovec iov[1] = {{data, 4096}};

    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK));
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(0, g_txFcNotifies);
    EXPECT_TRUE(limiter.CanAcquire(1));
}

/* Byte accounting: two LARGE descriptors charge the sum of their payload bytes. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_LargePlanChargesPayloadBytes)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 16 * 1024, MockTxFcNotify);
    UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 0; /* flush each large iov individually */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'A', 4096);
    memset(data2, 'B', 4096);
    struct iovec iov[2] = {{data1, 4096}, {data2, 4096}};

    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;
    EXPECT_EQ(static_cast<ssize_t>(8192), tx.WriteV(sock, iov, 2, flags));
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[1].opcode);

    /* exactly 8192 payload bytes are in flight */
    EXPECT_TRUE(limiter.CanAcquire(8192));
    EXPECT_FALSE(limiter.CanAcquire(8193));
}

/* Forward declaration: defined with the ack-chain test below. */
static UrmaMessageHead *FindStampedHead(uint64_t &offset_out);

/* COMPOSE is ungated: a compose batch charges no TX credit, and its ack (POST_WRITE_COMPOSE)
 * must not return any, otherwise the pool would inflate and bypass the gate. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ComposeUngatedAckDoesNotReturnCredit)
{
    UrmaSetting::UBS_TX_PLAN_MODE = TxPlanMode::COMPOSE;
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4100, MockTxFcNotify);

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *tiny = AllocIoBlock();
    char *large = AllocIoBlock();
    memset(tiny, 'T', 100);
    memset(large, 'U', 4096);
    struct iovec iov[2] = {{tiny, 100}, {large, 4096}};
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;

    ASSERT_EQ(static_cast<ssize_t>(4196), tx.WriteV(sock, iov, 2, flags));
    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE_COMPOSE), g_postedMsgs[0].opcode);
    EXPECT_EQ(2U, g_postedMsgs[0].data_count);

    /* no charge: the whole 4100-byte window is still free */
    EXPECT_TRUE(limiter.CanAcquire(4100));

    uint64_t offset = 0;
    UrmaMessageHead *head = FindStampedHead(offset);
    ASSERT_NE(nullptr, head);
    WriteImmData ack{POST_WRITE_COMPOSE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = head->sequence_no;
    urma_sock->HandlePostWrite(ack);

    /* the compose ack releases the slot/refs but returns nothing: still exactly the 4100 free */
    EXPECT_TRUE(limiter.CanAcquire(4100));
    EXPECT_EQ(4100U, limiter.AcquireCredit(4100));
    EXPECT_EQ(0U, limiter.AcquireCredit(1));
}

/* Oversize pass-through at the executor level: a descriptor larger than the whole window is
 * admitted only while the pool is empty; the next one waits for the first to be acked. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_OversizeDescriptorGrantedOnlyOnEmptyPool)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 2048, MockTxFcNotify);

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'V', 4096);
    memset(data2, 'W', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;

    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov1, 1, flags));
    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_FALSE(limiter.CanAcquire(1)); /* 4096 in flight exceeds the 2048 window */

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov2, 1, flags));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(1U, g_postedMsgs.size());
    EXPECT_TRUE(limiter.HasWaiters());

    /* draining the pool re-admits an oversize message */
    limiter.ReleaseCredit(4096);
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov2, 1, flags));
    EXPECT_EQ(2U, g_postedMsgs.size());
}

/* Exhaustion: EAGAIN, the EPOLLOUT reach bit is cleared (LT would otherwise spin) and the socket
 * stays registered so the ack-side Release can wake it. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ExhaustedFirstBatch_ReturnsEagainClearsLatchAndParks)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);
    ASSERT_EQ(1U, limiter.AcquireCredit(1)); /* drain the pool */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    urma_sock->SetEvents(EPOLLOUT);
    urma_sock->SetReachEpollEvents(EPOLLOUT);

    char *data = AllocIoBlock();
    memset(data, 'C', 4096);
    struct iovec iov[1] = {{data, 4096}};

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_TRUE(limiter.HasWaiters());
    EXPECT_EQ(0U, urma_sock->GetReachEpollEvents() & EPOLLOUT);

    /* ack returns the credit and wakes the parked socket, dropping its registration */
    limiter.ReleaseCredit(1);
    EXPECT_EQ(1, g_txFcNotifies);
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_TRUE(limiter.CanAcquire(1));
}

/* Partial commit: an INLINE prefix that needs no credit is delivered even when the plan's first
 * credit-requiring batch is denied; only an empty prefix reports EAGAIN. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_InlinePrefixCommittedWhenCreditExhausted)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);
    ASSERT_EQ(1U, limiter.AcquireCredit(1)); /* drain the pool */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char tiny[100] = {};
    char *large = AllocIoBlock();
    memset(large, 'D', 4096);
    struct iovec iov[2] = {{tiny, sizeof(tiny)}, {large, 4096}};
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;

    /* the plan is [INLINE, LARGE]: the prefix is posted, the large descriptor is skipped */
    EXPECT_EQ(static_cast<ssize_t>(sizeof(tiny)), tx.WriteV(sock, iov, 2, flags));
    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(WRITE_IN_BAND), g_postedMsgs[0].opcode);
    EXPECT_TRUE(limiter.HasWaiters()); /* registration kept: the retry still needs a wake-up */

    /* retry with the remaining (credit-requiring) iov: nothing to commit, EAGAIN */
    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov[1], 1, flags));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(1U, g_postedMsgs.size());
}

/* Byte gate: the window fits exactly one descriptor, so the executor stops at the second batch
 * and reports the committed prefix. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ByteGateStopsAtSecondDescriptor)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4096, MockTxFcNotify);
    UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 0; /* flush each large iov individually */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'E', 4096);
    memset(data2, 'F', 4096);
    struct iovec iov[2] = {{data1, 4096}, {data2, 4096}};

    /* the first descriptor fills the window; the second is denied */
    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov, 2, UBS_IO_FLAG_USE_BRPC_BLOCK));
    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_FALSE(limiter.CanAcquire(1));
}

/* Connection close drops the registration: a parked writer can never be woken through a closed
 * fd, so the entry would otherwise leak and consume wake-up budget forever. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_LocalCloseUnparksWaiter)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);
    ASSERT_EQ(1U, limiter.AcquireCredit(1));

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    char *data = AllocIoBlock();
    memset(data, 'G', 4096);
    struct iovec iov[1] = {{data, 4096}};

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_TRUE(limiter.HasWaiters());

    sock->OnLocalClose();
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Locate the in-flight slot stamped by a successful large WriteV (ring is zeroed per case, only
 * one descriptor posted). Returns nullptr if nothing was stamped. */
static UrmaMessageHead *FindStampedHead(uint64_t &offset_out)
{
    for (uint64_t offset = 0; offset + sizeof(UrmaMessageHead) <= SEND_BUF_SIZE;
         offset += UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT) {
        auto *head = reinterpret_cast<UrmaMessageHead *>(g_send_buf + offset);
        if (head->user_ctx != 0 && head->user_ctx != URMA_INLINE_USER_CTX_SENTINEL) {
            offset_out = offset;
            return head;
        }
    }
    return nullptr;
}

/* Real ack chain: a POST_WRITE ack must both restore admission and wake the parked writer exactly
 * once; a duplicate ack for the already-released slot must not refund the payload twice. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_AckReturnsCreditAndWakesParkedWaiter)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8192, MockTxFcNotify);
    UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 0; /* flush each large iov individually */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;

    /* two descriptors (4096 + 4096) fill the 8192-byte window */
    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'H', 4096);
    memset(data2, 'H', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov1, 1, flags));
    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, iov2, 1, flags));
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[1].opcode);
    EXPECT_FALSE(limiter.CanAcquire(1)); /* window exactly full */

    /* a third descriptor is denied: EAGAIN and the socket registers for the ack wake-up */
    char *data3 = AllocIoBlock();
    memset(data3, 'I', 4096);
    struct iovec iov3[1] = {{data3, 4096}};
    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov3, 1, flags));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_TRUE(limiter.HasWaiters());

    /* ack the first stamped slot: its payload returns, the waiter is woken once and unregistered */
    uint64_t offset = 0;
    UrmaMessageHead *head = FindStampedHead(offset);
    ASSERT_NE(nullptr, head);
    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = head->sequence_no;
    urma_sock->HandlePostWrite(ack);

    EXPECT_TRUE(limiter.CanAcquire(4096));
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(1, g_txFcNotifies);

    /* duplicate ack hitting the released slot (user_ctx cleared): dropped, no second refund */
    urma_sock->HandlePostWrite(ack);
    EXPECT_FALSE(limiter.HasWaiters());
    EXPECT_EQ(1, g_txFcNotifies);
    EXPECT_EQ(4096U, limiter.AcquireCredit(4096)); /* exactly one 4096-byte refund happened */
    EXPECT_EQ(0U, limiter.AcquireCredit(1));       /* the other descriptor is still in flight */
}

/* Normal production ACK path: TxBufValid() true selects the provider branch, so the block-ref
 * release helper must also return the TX credit (the legacy branch below is unreachable). */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ProviderAckReturnsCredit)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4096, MockTxFcNotify);

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    AttachRingProvider(urma_sock.Get());
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data = AllocIoBlock();
    memset(data, 'P', 4096);
    struct iovec iov = {data, 4096};
    const uint32_t flags = UBS_IO_FLAG_USE_BRPC_BLOCK;

    EXPECT_EQ(static_cast<ssize_t>(4096), tx.WriteV(sock, &iov, 1, flags));
    EXPECT_FALSE(limiter.CanAcquire(1));

    uint64_t offset = 0;
    UrmaMessageHead *head = FindStampedHead(offset);
    ASSERT_NE(nullptr, head);
    WriteImmData ack{POST_WRITE, static_cast<uint32_t>(offset / UrmaSetting::URMA_SND_BUFF_ALLOC_UNIT)};
    ack.ubsocket.seq = head->sequence_no;
    urma_sock->HandlePostWrite(ack);

    EXPECT_TRUE(limiter.CanAcquire(4096));
    EXPECT_EQ(4096U, limiter.AcquireCredit(4096));
    EXPECT_EQ(0U, limiter.AcquireCredit(1));
}

/* Teardown path: UnInitialize() drops the registration (the parked writer can never be woken
 * through a torn-down fd) and reclaims the credits still held by unacked in-flight slots. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_UnInitializeUnparksWaiter)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 1, MockTxFcNotify);
    ASSERT_EQ(1U, limiter.AcquireCredit(1)); /* drain the pool */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    char *data = AllocIoBlock();
    memset(data, 'L', 4096);
    struct iovec iov[1] = {{data, 4096}};

    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_TRUE(limiter.HasWaiters());

    urma_sock->UnInitialize();
    EXPECT_FALSE(limiter.HasWaiters());
}

/* Teardown reclaim: when acks never arrive (abnormal disconnect) every posted descriptor still
 * holds its payload bytes; ReleasePendingTxMsgs() returns them in one shot and is idempotent. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_TeardownReclaimsPostedCredits)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8192, MockTxFcNotify);
    UrmaSetting::UBS_WRITE_LARGE_THRESHOLD = 0; /* flush each large iov individually */

    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto urma_sock = RefConvert<Socket, UrmaSocket>(sock);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'J', 4096);
    memset(data2, 'K', 4096);
    struct iovec iov[2] = {{data1, 4096}, {data2, 4096}};

    EXPECT_EQ(static_cast<ssize_t>(8192), tx.WriteV(sock, iov, 2, UBS_IO_FLAG_USE_BRPC_BLOCK));
    ASSERT_EQ(2U, g_postedMsgs.size());
    EXPECT_FALSE(limiter.CanAcquire(1)); /* window exactly full */

    urma_sock->ReleasePendingTxMsgs();
    EXPECT_EQ(8192U, limiter.AcquireCredit(8192)); /* both in-flight payloads returned */
    EXPECT_EQ(0U, limiter.AcquireCredit(1));
    urma_sock->ReleasePendingTxMsgs();
    EXPECT_EQ(0U, limiter.AcquireCredit(1)); /* idempotent: cleared slots are not refunded twice */
}

/* ---------------- TX credit: the wait queue on the real write path ---------------- */
namespace {
static const int WAITER_FD = 101;
static const int DENIER_FD = 102;
static const int THIRD_FD = 104;
static const int FOURTH_FD = 105;
static uint8_t g_ringWaiter[SEND_BUF_SIZE];
static uint8_t g_ringDenier[SEND_BUF_SIZE];
static uint8_t g_ringThird[SEND_BUF_SIZE];
static uint8_t g_ringFourth[SEND_BUF_SIZE];

/* Drop the last reference to a parked socket: out of the table, so this is the destructor path and
 * not only UnInitialize(). With @localClose the close path runs first, as for a closed connection;
 * without it the destructor alone takes the registration out. The socket lets go of its jetty first:
 * it is the dummy that every socket of the case shares, and destroying the socket would destroy it. */
static void DropSocket(UrmaSocketPtr &urmaSock, SocketPtr &sock, int fd, bool localClose)
{
    urmaSock->jetty_ = nullptr;
    if (localClose) {
        sock->OnLocalClose();
    }
    (void)ArraySet<Socket>::GetInstance().RemoveItem(fd);
    sock = nullptr;
    urmaSock = nullptr;
}

/* Ack coordinates of every PRE_WRITE posted since the last g_postedSlots.clear(). */
struct PostedSlot {
    uint32_t offset;
    uint32_t seq;
};
static std::vector<PostedSlot> g_postedSlots;

static urma_status_t MockPostSendWrRecordSlots(urma_jetty_t *, urma_jfs_wr_t *wr, urma_jfs_wr_t **)
{
    const auto imm = WriteImmData(wr->rw.notify_data);
    const auto *ctrl = reinterpret_cast<const UrmaCtrlMessage *>(wr->rw.src.sge[0].addr);
    if (imm.ubsocket.opcode == PRE_WRITE) {
        g_postedSlots.push_back(PostedSlot{static_cast<uint32_t>(imm.ubsocket.buffer_offset), ctrl->head.sequence_no});
    }
    return URMA_SUCCESS;
}

/* One LARGE descriptor; its posted slot is appended to @slots. */
static ssize_t WriteDescriptor(UrmaTxOps &tx, const SocketPtr &sock, const struct iovec *iov,
                               std::vector<PostedSlot> &slots)
{
    g_postedSlots.clear();
    const ssize_t ret = tx.WriteV(sock, iov, 1, UBS_IO_FLAG_USE_BRPC_BLOCK);
    slots.insert(slots.end(), g_postedSlots.begin(), g_postedSlots.end());
    return ret;
}

/* Production ack chain for the listed descriptors. */
static void AckPosted(const UrmaSocketPtr &urma_sock, const std::vector<PostedSlot> &slots)
{
    for (const auto &slot : slots) {
        WriteImmData ack{POST_WRITE, slot.offset};
        ack.ubsocket.seq = slot.seq;
        urma_sock->HandlePostWrite(ack);
    }
}

/* Wake-up hook that records the woken fds in notification order. */
static std::vector<int> g_txFcWokenFds;
static int MockTxFcNotifyRecord(int fd, uint64_t)
{
    g_txFcWokenFds.push_back(fd);
    return 0;
}
} // namespace

/* Released credit is offered to the parked writers in arrival order. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ReleasesWakeParkedWritersInArrivalOrder)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4096, MockTxFcNotifyRecord);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;
    g_txFcWokenFds.clear();

    UrmaTxOps firstTx(WAITER_FD);
    UrmaTxOps secondTx(DENIER_FD);
    UrmaTxOps thirdTx(THIRD_FD);
    auto first = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto second = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto third = MakeRegisteredSocket(THIRD_FD, g_ringThird);
    auto firstUrma = RefConvert<Socket, UrmaSocket>(first);
    auto secondUrma = RefConvert<Socket, UrmaSocket>(second);
    auto thirdUrma = RefConvert<Socket, UrmaSocket>(third);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    memset(data1, 'c', 4096);
    memset(data2, 'd', 4096);
    memset(data3, 'e', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    std::vector<PostedSlot> firstSlots;
    std::vector<PostedSlot> secondSlots;
    std::vector<PostedSlot> thirdSlots;

    /* the first writer takes the window; the next two park in arrival order */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(firstTx, first, iov1, firstSlots));
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(secondTx, second, iov2, secondSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(thirdTx, third, iov3, thirdSlots));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_EQ(2U, limiter.WaitingCount());

    /* its ack frees one descriptor: the second writer is woken, the third stays parked */
    AckPosted(firstUrma, firstSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    ASSERT_EQ(1U, g_txFcWokenFds.size());
    EXPECT_EQ(DENIER_FD, g_txFcWokenFds[0]);
    EXPECT_EQ(1U, limiter.WaitingCount());
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(secondTx, second, iov2, secondSlots));
    EXPECT_EQ(4096U, limiter.OutstandingBytes());
    EXPECT_EQ(0U, secondUrma->FcTxCredit().HeldParkTime()); /* its parkTime ended with the grant */

    /* the next repayment wakes the third writer */
    AckPosted(secondUrma, secondSlots);
    ASSERT_EQ(2U, g_txFcWokenFds.size());
    EXPECT_EQ(THIRD_FD, g_txFcWokenFds[1]);
    EXPECT_EQ(0U, limiter.WaitingCount());
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(thirdTx, third, iov3, thirdSlots));
    EXPECT_EQ(0U, thirdUrma->FcTxCredit().HeldParkTime());
    AckPosted(thirdUrma, thirdSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(4096U, limiter.AcquireCredit(4096));
}

/* A parked writer whose connection goes away leaves no waiter behind on the real write path: the
 * waiter behind it is the one the next ack wakes, whether the one that left was still parked or had
 * been woken without ever coming back. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_DestroyedParkedSocketLeavesNoWaiterBehind)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 4096, MockTxFcNotifyRecord);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;
    g_txFcWokenFds.clear();

    UrmaTxOps firstTx(WAITER_FD);
    UrmaTxOps secondTx(DENIER_FD);
    UrmaTxOps thirdTx(THIRD_FD);
    UrmaTxOps fourthTx(FOURTH_FD);
    auto first = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto second = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto third = MakeRegisteredSocket(THIRD_FD, g_ringThird);
    auto fourth = MakeRegisteredSocket(FOURTH_FD, g_ringFourth);
    auto firstUrma = RefConvert<Socket, UrmaSocket>(first);
    auto thirdUrma = RefConvert<Socket, UrmaSocket>(third);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    char *data4 = AllocIoBlock();
    memset(data1, 'm', 4096);
    memset(data2, 'n', 4096);
    memset(data3, 'o', 4096);
    memset(data4, 'p', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    struct iovec iov4[1] = {{data4, 4096}};
    std::vector<PostedSlot> firstSlots;
    std::vector<PostedSlot> secondSlots;
    std::vector<PostedSlot> thirdSlots;
    std::vector<PostedSlot> fourthSlots;
    const ssize_t written = static_cast<ssize_t>(4096);

    /* the first writer takes the window; the next two park in arrival order */
    EXPECT_EQ(written, WriteDescriptor(firstTx, first, iov1, firstSlots));
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(secondTx, second, iov2, secondSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(thirdTx, third, iov3, thirdSlots));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_EQ(2U, limiter.WaitingCount());

    /* the parked second writer's connection goes away */
    {
        auto secondUrma = RefConvert<Socket, UrmaSocket>(second);
        DropSocket(secondUrma, second, DENIER_FD, true);
    }
    EXPECT_EQ(1U, limiter.WaitingCount());

    /* the next ack wakes the third writer and nobody else */
    AckPosted(firstUrma, firstSlots);
    ASSERT_EQ(1U, g_txFcWokenFds.size());
    EXPECT_EQ(THIRD_FD, g_txFcWokenFds[0]);
    EXPECT_EQ(0U, limiter.WaitingCount());
    EXPECT_EQ(written, WriteDescriptor(thirdTx, third, iov3, thirdSlots));

    /* the first writer parks again with the fourth one behind it; the ack wakes the first, whose
     * writer never comes back and whose socket is then destroyed without a local close */
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(firstTx, first, iov1, firstSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(fourthTx, fourth, iov4, fourthSlots));
    EXPECT_EQ(EAGAIN, errno);
    AckPosted(thirdUrma, thirdSlots);
    ASSERT_EQ(2U, g_txFcWokenFds.size());
    EXPECT_EQ(WAITER_FD, g_txFcWokenFds[1]);
    EXPECT_EQ(1U, limiter.WaitingCount());
    DropSocket(firstUrma, first, WAITER_FD, false);
    EXPECT_EQ(1U, limiter.WaitingCount());

    /* a release finds the fourth writer alone */
    thirdSlots.clear();
    EXPECT_EQ(written, WriteDescriptor(thirdTx, third, iov3, thirdSlots));
    AckPosted(thirdUrma, thirdSlots);
    ASSERT_EQ(3U, g_txFcWokenFds.size());
    EXPECT_EQ(FOURTH_FD, g_txFcWokenFds[2]);
    EXPECT_EQ(0U, limiter.WaitingCount());
    EXPECT_EQ(written, WriteDescriptor(fourthTx, fourth, iov4, fourthSlots));
    auto fourthUrma = RefConvert<Socket, UrmaSocket>(fourth);
    AckPosted(fourthUrma, fourthSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(4096U, limiter.AcquireCredit(4096));
}

/* Per-connection share: one socket holds at most its share even while the process budget has room
 * left, so a busy connection cannot starve the others. The share is checked before the pool, so a
 * denial leaves the pool untouched and the socket holds no reservation. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_PerConnectionShareLeavesRoomForOtherConnections)
{
    const uint64_t savedShare = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 8192;
    auto restoreShare = MakeScopeExit([savedShare] { UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = savedShare; });
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 16384, MockTxFcNotify);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps greedyTx(WAITER_FD);
    UrmaTxOps otherTx(DENIER_FD);
    auto greedy = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto other = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto greedyUrma = RefConvert<Socket, UrmaSocket>(greedy);
    auto otherUrma = RefConvert<Socket, UrmaSocket>(other);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    char *data4 = AllocIoBlock();
    memset(data1, 'i', 4096);
    memset(data2, 'j', 4096);
    memset(data3, 'k', 4096);
    memset(data4, 'l', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    struct iovec iov4[1] = {{data4, 4096}};
    std::vector<PostedSlot> greedySlots;
    std::vector<PostedSlot> otherSlots;

    /* two descriptors fill the share while the pool still has half its budget */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(greedyTx, greedy, iov1, greedySlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(greedyTx, greedy, iov2, greedySlots));
    EXPECT_EQ(8192U, limiter.OutstandingBytes());
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(greedyTx, greedy, iov3, greedySlots));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(8192U, limiter.OutstandingBytes());               /* refused before the pool was asked */
    EXPECT_EQ(8192U, greedyUrma->FcTxCredit().inflightCredit.load()); /* no reservation left behind */

    /* another connection still gets its own share */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(otherTx, other, iov4, otherSlots));
    EXPECT_EQ(12288U, limiter.OutstandingBytes());

    /* the greedy writer's own ack frees its share and the pool bytes */
    AckPosted(greedyUrma, greedySlots);
    greedySlots.clear();
    EXPECT_EQ(4096U, limiter.OutstandingBytes());
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(greedyTx, greedy, iov3, greedySlots));
    EXPECT_EQ(8192U, limiter.OutstandingBytes());

    AckPosted(greedyUrma, greedySlots);
    AckPosted(otherUrma, otherSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(16384U, limiter.AcquireCredit(16384));
}

/* A message larger than the share passes only while its connection has nothing in flight: it is a
 * single un-acked batch, not a second one stacked on top. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_OversizeBatchPassesOnlyOnAnIdleConnection)
{
    const uint64_t savedShare = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 2048;
    auto restoreShare = MakeScopeExit([savedShare] { UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = savedShare; });
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 16384, MockTxFcNotify);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps tx(WAITER_FD);
    auto sock = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    memset(data1, 'm', 4096);
    memset(data2, 'n', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    std::vector<PostedSlot> slots;

    /* 4096 > 2048, but the connection is idle: the batch goes through */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(tx, sock, iov1, slots));
    EXPECT_EQ(4096U, limiter.OutstandingBytes());
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(tx, sock, iov2, slots));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(4096U, limiter.OutstandingBytes());
    EXPECT_EQ(4096U, urmaSock->FcTxCredit().inflightCredit.load());

    /* its ack makes the connection idle again, and the next batch passes the same way */
    AckPosted(urmaSock, slots);
    slots.clear();
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(tx, sock, iov2, slots));
    AckPosted(urmaSock, slots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(16384U, limiter.AcquireCredit(16384));
}

/* The ack timeout watches connections of both ends. When it breaks a dead peer's connection it
 * returns that connection's TX credit on the spot, which otherwise only a later failed write would
 * do. The dead connection is a connect socket in one run and an accept socket in the other. */
class UrmaTxOpsAckTimeoutTest
    : public UrmaTxOpsTest
    , public ::testing::WithParamInterface<SocketCreateType> {};

TEST_P(UrmaTxOpsAckTimeoutTest, WriteV_TxFc_AckTimeoutReleasesTheDeadPeersCredit)
{
    const auto savedAckTimeout = UrmaSetting::UBS_TX_ACK_TIMEOUT_MS;
    auto restoreAckTimeout = MakeScopeExit([savedAckTimeout] { UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = savedAckTimeout; });
    UrmaSetting::UBS_TX_ACK_TIMEOUT_MS = 1000; /* on: connections of both ends are tracked */
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 8192, MockTxFcNotify);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps deadTx(THIRD_FD);
    UrmaTxOps waiterTx(WAITER_FD);
    UrmaTxOps denierTx(DENIER_FD);
    auto dead = MakeRegisteredSocket(THIRD_FD, g_ringThird);
    auto waiter = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto denier = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto deadUrma = RefConvert<Socket, UrmaSocket>(dead);
    auto waiterUrma = RefConvert<Socket, UrmaSocket>(waiter);
    auto denierUrma = RefConvert<Socket, UrmaSocket>(denier);
    deadUrma->create_type_ = GetParam();
    auto &timer = deadUrma->tx_ack_timer_;

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    char *data4 = AllocIoBlock();
    memset(data1, 'c', 4096);
    memset(data2, 'd', 4096);
    memset(data3, 'e', 4096);
    memset(data4, 'f', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    struct iovec iov4[1] = {{data4, 4096}};
    std::vector<PostedSlot> deadSlots;
    std::vector<PostedSlot> waiterSlots;
    std::vector<PostedSlot> denierSlots;

    /* two descriptors go to a peer that is killed right after: they are never acked */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(deadTx, dead, iov1, deadSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(deadTx, dead, iov2, deadSlots));
    ASSERT_EQ(8192U, limiter.OutstandingBytes());
    EXPECT_EQ(2U, timer.tx_inflight_count_.load());

    /* the live writers are denied and park; the dead connection's own writer parks behind them */
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(waiterTx, waiter, iov3, waiterSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(denierTx, denier, iov4, denierSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(deadTx, dead, iov3, deadSlots));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_EQ(3U, limiter.WaitingCount());

    /* the ack timeout's periodic pass finds the connection expired. The socket is put on the list the
     * way Register() would, with its last send dated 200 ms back; the test does not run its thread. */
    deadUrma->State(SOCK_STAT_ESTABLISHED);
    deadUrma->SetSocketFlags(URMA_SOCKET_MASK_BIND_REMOTE);
    timer.tx_timer_added_.store(true);
    deadUrma->IncreaseRef();
    timer.tx_last_time_.store(timer.tx_last_time_.load() - 200 * UBSOCKET_MS_TO_NS);
    PeriodicManager manager;
    manager.timeout_ms_ = 100;
    UrmaSocket *active = deadUrma.Get();
    EXPECT_EQ(nullptr, manager.Scan(active));

    /* broken, credit back in the pool; the live registrations are woken, the dead one is gone */
    EXPECT_EQ(SOCK_STAT_BROKEN, deadUrma->State());
    EXPECT_TRUE(deadUrma->FcTxCredit().TxCreditIsolated());
    EXPECT_EQ(0, deadUrma->FcTxCredit().inflightCredit.load(std::memory_order_relaxed));
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0U, limiter.WaitingCount());

    /* the dead connection's writer is answered with EPIPE before it reaches the credit gate */
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(deadTx, dead, iov3, deadSlots));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_EQ(2U, deadSlots.size());

    /* the freed window belongs to the live connections */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(waiterTx, waiter, iov3, waiterSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(denierTx, denier, iov4, denierSlots));
    EXPECT_EQ(8192U, limiter.OutstandingBytes());

    /* the "dead" peer answers after all: its acks return nothing and the connection stays broken */
    AckPosted(deadUrma, deadSlots);
    EXPECT_EQ(SOCK_STAT_BROKEN, deadUrma->State());
    EXPECT_EQ(8192U, limiter.OutstandingBytes());
    AckPosted(waiterUrma, waiterSlots);
    AckPosted(denierUrma, denierSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(8192U, limiter.AcquireCredit(8192));
}

INSTANTIATE_TEST_SUITE_P(BothEnds, UrmaTxOpsAckTimeoutTest,
                         ::testing::Values(SOCK_CREATE_TYPE_CONNECT, SOCK_CREATE_TYPE_ACCEPT));

/* A waiter its own share blocks does not spend the wake-up: the release that fits the healthy
 * connection behind it is delivered there, and the blocked one keeps its place for its own ack. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ShareBlockedHeadDoesNotTakeTheWake)
{
    const uint64_t savedShare = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 4096;
    auto restoreShare = MakeScopeExit([savedShare] { UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = savedShare; });
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    g_txFcWokenFds.clear();
    limiter.Init(true, 8192, MockTxFcNotifyRecord);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps blockedTx(WAITER_FD);
    UrmaTxOps holderTx(DENIER_FD);
    UrmaTxOps behindTx(THIRD_FD);
    auto blocked = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto holder = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto behind = MakeRegisteredSocket(THIRD_FD, g_ringThird);
    auto blockedUrma = RefConvert<Socket, UrmaSocket>(blocked);
    auto holderUrma = RefConvert<Socket, UrmaSocket>(holder);
    auto behindUrma = RefConvert<Socket, UrmaSocket>(behind);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    memset(data1, 'o', 4096);
    memset(data2, 'p', 4096);
    memset(data3, 'q', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    std::vector<PostedSlot> blockedSlots;
    std::vector<PostedSlot> holderSlots;
    std::vector<PostedSlot> behindSlots;

    /* the blocked connection holds its whole share; the holder fills the rest of the pool */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(blockedTx, blocked, iov1, blockedSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(holderTx, holder, iov2, holderSlots));
    EXPECT_EQ(8192U, limiter.OutstandingBytes());

    /* blocked queues at the head (its share is full); the healthy one queues on the empty pool */
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(blockedTx, blocked, iov1, blockedSlots));
    EXPECT_EQ(EAGAIN, errno);
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(behindTx, behind, iov3, behindSlots));
    EXPECT_EQ(EAGAIN, errno);
    ASSERT_EQ(2U, limiter.WaitingCount());

    /* the holder's ack frees exactly the head's demand: the head cannot use it, the second can */
    AckPosted(holderUrma, holderSlots);
    ASSERT_EQ(1U, g_txFcWokenFds.size());
    EXPECT_EQ(THIRD_FD, g_txFcWokenFds[0]);
    EXPECT_EQ(1U, limiter.WaitingCount());

    /* the blocked connection's own ack frees its share, and it goes next */
    AckPosted(blockedUrma, blockedSlots);
    ASSERT_EQ(2U, g_txFcWokenFds.size());
    EXPECT_EQ(WAITER_FD, g_txFcWokenFds[1]);
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(blockedTx, blocked, iov1, blockedSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(behindTx, behind, iov3, behindSlots));
    AckPosted(blockedUrma, blockedSlots);
    AckPosted(behindUrma, behindSlots);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
}

/* An isolated socket is denied before it takes pool bytes or registers, even though the verdict
 * found nothing in flight: a writer that already passed the EPIPE check must not charge it. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_IsolatedSocketIsDeniedWithoutRegistering)
{
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    g_txFcWokenFds.clear();
    limiter.Init(true, 8192, MockTxFcNotifyRecord);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps tx(WAITER_FD);
    auto sock = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock);
    char *data = AllocIoBlock();
    memset(data, 'r', 4096);
    struct iovec iov[1] = {{data, 4096}};
    std::vector<PostedSlot> slots;

    urmaSock->FcTxCredit().IsolateTxCredit();
    ASSERT_TRUE(urmaSock->FcTxCredit().TxCreditIsolated());
    ASSERT_EQ(0U, limiter.OutstandingBytes());

    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(tx, sock, iov, slots));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(0U, limiter.OutstandingBytes());
    EXPECT_EQ(0, urmaSock->FcTxCredit().inflightCredit.load());
    EXPECT_EQ(0U, limiter.WaitingCount());
}

/* A connection already at its share is denied before the pool is asked: the pool round-trip would
 * give the bytes back and run the release-side wake scan (a global lock) on every write of a
 * saturated connection. Observable: the release-side counters do not move. */
TEST_F(UrmaTxOpsTest, WriteV_TxFc_ShareSaturatedWriteDoesNotTouchThePool)
{
    const uint64_t savedShare = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 8192;
    auto restoreShare = MakeScopeExit([savedShare] { UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = savedShare; });
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    g_txFcWokenFds.clear();
    limiter.Init(true, 12288, MockTxFcNotifyRecord);
    limiter.SetStatEnabled(true);
    auto restoreStat = MakeScopeExit([&limiter] { limiter.SetStatEnabled(false); });
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps saturatedTx(WAITER_FD);
    UrmaTxOps holderTx(DENIER_FD);
    auto saturated = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto holder = MakeRegisteredSocket(DENIER_FD, g_ringDenier);
    auto saturatedUrma = RefConvert<Socket, UrmaSocket>(saturated);
    auto holderUrma = RefConvert<Socket, UrmaSocket>(holder);

    char *data1 = AllocIoBlock();
    char *data2 = AllocIoBlock();
    char *data3 = AllocIoBlock();
    memset(data1, 's', 4096);
    memset(data2, 't', 4096);
    memset(data3, 'u', 4096);
    struct iovec iov1[1] = {{data1, 4096}};
    struct iovec iov2[1] = {{data2, 4096}};
    struct iovec iov3[1] = {{data3, 4096}};
    std::vector<PostedSlot> saturatedSlots;
    std::vector<PostedSlot> holderSlots;

    /* the saturated connection takes its whole share; the holder fills the rest of the pool */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(saturatedTx, saturated, iov1, saturatedSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(saturatedTx, saturated, iov2, saturatedSlots));
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(holderTx, holder, iov3, holderSlots));
    EXPECT_EQ(12288U, limiter.OutstandingBytes());

    /* a queued demand bigger than any single release, so the next release is a skip/miss */
    UrmaSocket queued(THIRD_FD);
    uint64_t parkTime = 0;
    ASSERT_GT(limiter.ParkSocket(queued.FcTxCredit().waiter, THIRD_FD, queued.SockGeneration(), 8192, 0, &parkTime,
                                 &queued.FcTxCredit().inflightCredit, 0),
              0U);
    ASSERT_EQ(1U, limiter.WaitingCount());

    AckPosted(holderUrma, holderSlots); /* 4096 free, too small for the queued 8192 */
    const uint64_t releaseScans = limiter.MatchMissCount() + limiter.GateSkipCount();
    const uint64_t outstanding = limiter.OutstandingBytes();
    EXPECT_EQ(8192U, outstanding);

    /* the saturated connection's next write is denied by its share, before the pool is asked */
    errno = 0;
    EXPECT_EQ(-1, WriteDescriptor(saturatedTx, saturated, iov1, saturatedSlots));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(releaseScans, limiter.MatchMissCount() + limiter.GateSkipCount());
    EXPECT_EQ(outstanding, limiter.OutstandingBytes());
    EXPECT_EQ(8192, saturatedUrma->FcTxCredit().inflightCredit.load());
    EXPECT_EQ(2U, limiter.WaitingCount()); /* it parked; the queued demand is still there */

    limiter.UnparkSocket(queued.FcTxCredit().waiter);
    limiter.UnparkSocket(saturatedUrma->FcTxCredit().waiter);
    saturatedUrma->FcTxCredit().ReturnTxCredit(8192, false);
    limiter.Deactivate();
}

/* The EPOLLOUT hint asks the socket's own share too: a connection at its share is reported not
 * writable even while the pool has room, so the writer is not woken into an immediate refusal. */
TEST_F(UrmaTxOpsTest, Writable_TxFc_ShareSaturatedConnectionIsNotWritable)
{
    const uint64_t savedShare = UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES;
    UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = 4096;
    auto restoreShare = MakeScopeExit([savedShare] { UrmaSetting::UBS_FC_TX_CREDIT_PER_CONN_BYTES = savedShare; });
    auto &limiter = UrmaFcTxCreditLimiter::Instance();
    limiter.Init(true, 16384, MockTxFcNotifyRecord);
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordSlots;

    UrmaTxOps tx(WAITER_FD);
    auto sock = MakeRegisteredSocket(WAITER_FD, g_ringWaiter);
    auto urmaSock = RefConvert<Socket, UrmaSocket>(sock);
    char *data = AllocIoBlock();
    memset(data, 'w', 4096);
    struct iovec iov[1] = {{data, 4096}};
    std::vector<PostedSlot> slots;

    EXPECT_TRUE(tx.Writable(sock)); /* share free, pool has room */
    EXPECT_EQ(static_cast<ssize_t>(4096), WriteDescriptor(tx, sock, iov, slots));
    EXPECT_FALSE(tx.Writable(sock)); /* its share is full although the pool still has room */

    AckPosted(urmaSock, slots);
    EXPECT_TRUE(tx.Writable(sock));
}

TEST_F(UrmaTxOpsTest, PosixLargeHeapIovDoesNotUseBrpcBlockDecode)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    const size_t blockCapacity = BLOCK_SIZE - sizeof(Block);
    std::vector<char> storage(sizeof(Block) + 2 * blockCapacity + 1234);
    memset(storage.data(), 0xA5, sizeof(Block));
    char *data = storage.data() + sizeof(Block);
    const size_t len = storage.size() - sizeof(Block);
    for (size_t i = 0; i < len; ++i) {
        data[i] = static_cast<char>((i * 31U + 41U) & 0xFFU);
    }
    struct iovec iov = {data, len};
    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(static_cast<ssize_t>(len), ret);

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    ASSERT_EQ(3U, static_cast<uint32_t>(ctrl->head.data_count));
    const auto *bufs = reinterpret_cast<const PageBufferInMessage *>(ctrl + 1);
    size_t offset = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        const auto addr = static_cast<uintptr_t>(bufs[i].addr);
        EXPECT_TRUE(g_dummy_alloc.InRange(addr, bufs[i].size));
        EXPECT_EQ(0, memcmp(reinterpret_cast<const void *>(addr), data + offset, bufs[i].size));
        offset += bufs[i].size;
    }
    EXPECT_EQ(len, offset);
    for (size_t i = 0; i < sizeof(Block); ++i) {
        ASSERT_EQ(0xA5, static_cast<unsigned char>(storage[i])) << i;
    }
}

TEST_F(UrmaTxOpsTest, PosixLargeStackIovDoesNotDereferenceBlockHead)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    const size_t len = 2 * (BLOCK_SIZE - sizeof(Block)) + 1234;
    alignas(8) char storage[sizeof(Block) + 3 * BLOCK_SIZE];
    memset(storage, 0xA5, sizeof(Block));
    char *data = storage + sizeof(Block);
    for (size_t i = 0; i < len; ++i) {
        data[i] = static_cast<char>((i * 17U + 7U) & 0xFFU);
    }
    struct iovec iov = {data, len};
    errno = 0;
    auto ret = tx.WriteV(sock, &iov, 1, 0);
    EXPECT_EQ(static_cast<ssize_t>(len), ret);

    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    ASSERT_EQ(3U, static_cast<uint32_t>(ctrl->head.data_count));
    const auto *bufs = reinterpret_cast<const PageBufferInMessage *>(ctrl + 1);
    size_t offset = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        const auto addr = static_cast<uintptr_t>(bufs[i].addr);
        EXPECT_TRUE(g_dummy_alloc.InRange(addr, bufs[i].size));
        EXPECT_EQ(0, memcmp(reinterpret_cast<const void *>(addr), data + offset, bufs[i].size));
        offset += bufs[i].size;
    }
    EXPECT_EQ(len, offset);
    bool canaryIntact = true;
    for (size_t i = 0; i < sizeof(Block); ++i) {
        canaryIntact = canaryIntact && static_cast<unsigned char>(storage[i]) == 0xA5;
    }
    EXPECT_TRUE(canaryIntact);
}


TEST_F(UrmaTxOpsTest, WriteV_LargeIo_MultiBlock_Success)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    const size_t blockCapacity = BLOCK_SIZE - sizeof(Block);
    const size_t len = 5 * blockCapacity + 777;
    std::vector<char> payload(len);
    FillTestPayload(payload, 23);
    struct iovec iov[2];
    iov[0].iov_base = payload.data();
    iov[0].iov_len = 2 * blockCapacity + 100;
    iov[1].iov_base = payload.data() + iov[0].iov_len;
    iov[1].iov_len = len - iov[0].iov_len;
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrRecordMsgs;
    errno = 0;
    auto ret = tx.WriteV(sock, iov, 2, 0);
    EXPECT_EQ(static_cast<ssize_t>(len), ret);

    ASSERT_EQ(1U, g_postedMsgs.size());
    EXPECT_EQ(static_cast<uint64_t>(PRE_WRITE), g_postedMsgs[0].opcode);
    EXPECT_EQ(6U, g_postedMsgs[0].data_count);
    ASSERT_EQ(6U, g_postedMsgs[0].addrs.size());
    auto *ctrl = reinterpret_cast<UrmaCtrlMessage *>(g_send_buf);
    ASSERT_EQ(6U, static_cast<uint32_t>(ctrl->head.data_count));
    const auto *bufs = reinterpret_cast<const PageBufferInMessage *>(ctrl + 1);
    size_t offset = 0;
    for (uint32_t i = 0; i < 6; ++i) {
        EXPECT_EQ(g_postedMsgs[0].addrs[i], bufs[i].addr);
        EXPECT_EQ(0, memcmp(reinterpret_cast<const void *>(static_cast<uintptr_t>(bufs[i].addr)),
                            payload.data() + offset, bufs[i].size));
        offset += bufs[i].size;
    }
    EXPECT_EQ(len, offset);
}

TEST_F(UrmaTxOpsTest, MissingPreWriteAckDoesNotPermanentlyPinSendRing)
{
    UrmaTxOps tx(TEST_FD);
    auto sock = MakeTestSocket();
    auto *urma_sock = RefStaticCastToRaw<UrmaSocket>(sock);
    const auto ringAddr = reinterpret_cast<uintptr_t>(g_send_buf);
    auto *ring = new UrmaSockContinuousBuf(new UrmaSockRingBuf(SEND_BUF_SIZE), ringAddr);
    AttachSendBuf(urma_sock, ring, ringAddr, &g_local_tseg);

    std::vector<char> payload(4096);
    FillTestPayload(payload, 9);
    struct iovec iov = {payload.data(), payload.size()};
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrFail;
    errno = 0;
    EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_LT(ring->Available(), SEND_BUF_SIZE);
    int tries = 0;
    while (ring->Available() > 0 && tries < 256) {
        EXPECT_EQ(-1, tx.WriteV(sock, &iov, 1, 0));
        ++tries;
    }
    EXPECT_GT(tries, 0);

    ring->FlushDeferredReleases();
    EXPECT_EQ(SEND_BUF_SIZE, ring->Available());
    UrmaApi::urma_post_jetty_send_wr_ptr = MockPostSendWrSuccess;
    errno = 0;
    EXPECT_EQ(static_cast<ssize_t>(payload.size()), tx.WriteV(sock, &iov, 1, 0));
    EXPECT_EQ(SEND_BUF_SIZE - ring->Used(), ring->Available());
}

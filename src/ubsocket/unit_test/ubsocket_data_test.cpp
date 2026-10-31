/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of the license at:
 * http://license.coscl.org.cn/MulanPSL2
 */

#include "include/ubsocket_data.h"

#include <gtest/gtest.h>
#include <cerrno>
#include <cstring>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_lock.h"
#include "core/ubsocket_bigdata.h"
#include "core/ubsocket_core_types.h"
#include "core/ubsocket_proto.h"
#include "core/umq/umq_buffer_receive_queue.h"
#include "core/umq/umq_socket.h"
#include "iobuf/ubsocket_iobuf.h"
#include "under_api/dl_libc_api.h"

using ock::ubs::ArraySet;
using ock::ubs::Block;
using ock::ubs::LockRegistry;
using ock::ubs::Socket;
using ock::ubs::SocketPtr;
using ock::ubs::UbsBigdata;
using ock::ubs::umq::UmqSocket;

namespace {

ssize_t MockRecvEagain(int, void *, size_t, int)
{
    errno = EAGAIN;
    return -1;
}

ssize_t MockRecvEof(int, void *, size_t, int)
{
    return 0;
}

void MockBufFree(umq_buf_t *) {}

int gShutdownFd = -1;
int MockShutdown(int fd, int)
{
    gShutdownFd = fd;
    return 0;
}

bool MockTrySenderPost(int, const ubs_data_list_t *, ssize_t *out)
{
    *out = 123;
    return true;
}

bool MockTrySenderDeclined(int, const ubs_data_list_t *, ssize_t *)
{
    return false;
}

bool MockHandleRxConsumed(const SocketPtr &, umq_buf_t *)
{
    return true;
}

bool MockHandleRxNotConsumed(const SocketPtr &, umq_buf_t *)
{
    return false;
}

/* Layout: [Block headroom][payload] so ubs_poll can placement-new Block. */
struct PollTestBuf {
    alignas(alignof(Block)) char storage[sizeof(Block) + 128];
    umq_buf_t qbuf{};

    void InitPayload(const char *payload, size_t len, uint32_t sn = 0)
    {
        umq_buf_pro_t pro{};
        memset(&pro, 0, sizeof(pro));
        pro.imm.user_data = sn;
        /* 生产语义:在途 qbuf 均为已分配(alloc_state=1),双释放守卫按此判存活 */
        qbuf.alloc_state = 1;
        memcpy(qbuf.qbuf_ext, &pro, sizeof(pro));
        qbuf.buf_data = storage + sizeof(Block);
        memcpy(qbuf.buf_data, payload, len);
        qbuf.data_size = static_cast<uint32_t>(len);
        qbuf.headroom_size = static_cast<uint16_t>(sizeof(Block));
        qbuf.status = 0;
    }
};

TEST(UbsocketDataTest, PostNullListCurrentlyCrashes)
{
    EXPECT_DEATH(ubs_post(1, nullptr), "");
}

TEST(UbsocketDataTest, PostSegmentsNullReturnsEinval)
{
    ubs_data_list_t list{};
    list.nsegs = 1;
    errno = 0;
    EXPECT_EQ(ubs_post(1, &list), -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST(UbsocketDataTest, PostUnknownFdReturnsEpipe)
{
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    errno = 0;
    EXPECT_EQ(ubs_post(9999, &list), -1);
    EXPECT_EQ(errno, EPIPE);
}

TEST(UbsocketDataTest, PostRegisteredSocketEmptyBatchReturnsZero)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(41);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(41, socket);
    ubs_data_list_t list{};
    EXPECT_EQ(ubs_post(41, &list), 0);
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PostClosedSocketReturnsEpipe)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(42);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(42, socket);
    socket->State(ock::ubs::SOCK_STAT_CLOSE);
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    errno = 0;
    EXPECT_EQ(ubs_post(42, &list), -1);
    EXPECT_EQ(errno, EPIPE);
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PostRnrBlockedReturnsEagain)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(43);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(43, socket);
    socket->SetRnrBlocked(true);
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    errno = 0;
    EXPECT_EQ(ubs_post(43, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PostRnrFatalClosesSocket)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(51);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(51, socket);
    socket->SetRnrBlocked(true);
    MOCKER_CPP(&UmqSocket::TryRnrBlockFatal).stubs().will(returnValue(true));
    auto oldShutdown = ock::ubs::LibcApi::shutdown_ptr;
    ock::ubs::LibcApi::shutdown_ptr = MockShutdown;
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    EXPECT_EQ(ubs_post(51, &list), -1);
    EXPECT_EQ(gShutdownFd, 51);
    EXPECT_EQ(socket->State(), ock::ubs::SOCK_STAT_CLOSE);
    ock::ubs::LibcApi::shutdown_ptr = oldShutdown;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PostBigdataPathReturnsEngineResult)
{
    GlobalMockObject::verify();
    MOCKER(&UbsBigdata::TrySenderPost).stubs().will(invoke(MockTrySenderPost));
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(52);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(52, socket);
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    EXPECT_EQ(ubs_post(52, &list), 123);
    ArraySet<Socket>::GetInstance().ReleaseAll();
    GlobalMockObject::verify();
}

TEST(UbsocketDataTest, PostBigdataDeclinedReturnsEpipe)
{
    GlobalMockObject::verify();
    MOCKER(&UbsBigdata::TrySenderPost).stubs().will(invoke(MockTrySenderDeclined));
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(53);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(53, socket);
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.nsegs = 1;
    list.segments = &segment;
    errno = 0;
    EXPECT_EQ(ubs_post(53, &list), -1);
    EXPECT_EQ(errno, EPIPE);
    ArraySet<Socket>::GetInstance().ReleaseAll();
    GlobalMockObject::verify();
}

TEST(UbsocketDataTest, PollClosedSocketReturnsEof)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(44);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(44, socket);
    socket->State(ock::ubs::SOCK_STAT_CLOSE);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = EIO;
    EXPECT_EQ(ubs_poll(44, &list), 0);
    EXPECT_EQ(errno, 0);
    EXPECT_EQ(list.nsegs, 0U);
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollRegisteredSocketWithoutQueueReturnsEagain)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(45);
    SocketPtr keep(socket);
    ArraySet<Socket>::GetInstance().OverrideItem(45, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = 0;
    EXPECT_EQ(ubs_poll(45, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollInitializedEmptyQueueReturnsEagain)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(46);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(46, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = 0;
    EXPECT_EQ(ubs_poll(46, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

/* 可读通知去重：
 * UT-4 native 消费入口清标志：UB native 数据面的接收链是
 * EpollWait 取通知 → DoUbsNativeRead → ubs_poll，不经过 readv。
 * ubs_poll 入口清 pending 标志后，读数据期间/之后到达的数据才能重新产通知，
 * 否则首个通知之后标志悬挂、后续通知全被跳过（丢唤醒）。断言：置位后进入
 * ubs_poll（空队列 EAGAIN 路径同样过入口），出口标志已清。 */
TEST(UbsocketDataTest, Poll_EntryClearsReadableNotifyPending)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(63);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(63, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;

    EXPECT_FALSE(socket->ExchangeReadableNotifyPending(true)); /* 置位（返回旧值 false） */
    EXPECT_TRUE(socket->ReadableNotifyPending());

    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = 0;
    EXPECT_EQ(ubs_poll(63, &list), -1); /* 空队列 EAGAIN，路径经过入口清标志 */
    EXPECT_EQ(errno, EAGAIN);
    EXPECT_FALSE(socket->ReadableNotifyPending()); /* 关键断言：入口已清标志 */

    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollDeliversQueuedPayload)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(47);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(47, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    PollTestBuf tbuf;
    tbuf.InitPayload("payload", sizeof("payload"));
    ASSERT_EQ(socket->rxQueue->Enqueue(&tbuf.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(47, &list), 1);
    EXPECT_EQ(list.nsegs, 1U);
    EXPECT_EQ(list.segments[0].len, sizeof("payload"));
    EXPECT_EQ(list.segments[0].start_pos, tbuf.qbuf.buf_data);
    auto *blk = static_cast<Block *>(list.segments[0].block);
    ASSERT_NE(blk, nullptr);
    EXPECT_EQ(blk->data, tbuf.qbuf.buf_data);
    EXPECT_EQ(reinterpret_cast<char *>(blk), tbuf.qbuf.buf_data - sizeof(Block));
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollReturnsSegmentCountForMultipleSegments)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(58);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(58, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    PollTestBuf first{};
    first.InitPayload("one", sizeof("one"), 1);
    PollTestBuf second{};
    second.InitPayload("two", sizeof("two"), 2);
    ASSERT_EQ(socket->rxQueue->Enqueue(&first.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ASSERT_EQ(socket->rxQueue->Enqueue(&second.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segments[2]{};
    ubs_data_list_t list{segments, 2};
    const int rc = ubs_poll(58, &list);
    EXPECT_EQ(rc, 2);
    EXPECT_EQ(list.nsegs, 2U);
    EXPECT_EQ(rc, static_cast<int>(list.nsegs));
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollErrorBufferReturnsEconnreset)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(48);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(48, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    MOCKER_CPP(::umq_buf_free).stubs().will(invoke(MockBufFree));
    umq_buf_t qbuf{};
    qbuf.status = 1;
    qbuf.data_size = 1;
    qbuf.buf_data = reinterpret_cast<char *>(0x1);
    umq_buf_pro_t pro{};
    std::memcpy(qbuf.qbuf_ext, &pro, sizeof(pro));
    ASSERT_EQ(socket->rxQueue->Enqueue(&qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = 0;
    EXPECT_EQ(ubs_poll(48, &list), -1);
    EXPECT_EQ(errno, ECONNRESET);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollEmptyQueueAfterPeerCloseReturnsEof)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(49);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(49, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEof;
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    errno = EIO;
    EXPECT_EQ(ubs_poll(49, &list), 0);
    EXPECT_EQ(errno, 0);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollZeroLengthBufferIsSkipped)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(50);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(50, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    MOCKER_CPP(::umq_buf_free).stubs().will(invoke(MockBufFree));
    umq_buf_t qbuf{};
    qbuf.buf_data = reinterpret_cast<char *>(0x1);
    qbuf.data_size = 0;
    umq_buf_pro_t pro{};
    std::memcpy(qbuf.qbuf_ext, &pro, sizeof(pro));
    ASSERT_EQ(socket->rxQueue->Enqueue(&qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(50, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollReturnsPayloadBeforeLaterError)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(54);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(54, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    MOCKER_CPP(::umq_buf_free).stubs().will(invoke(MockBufFree));
    PollTestBuf first;
    first.InitPayload("ok", sizeof("ok"));
    umq_buf_t second{};
    umq_buf_pro_t secondPro{};
    second.buf_data = reinterpret_cast<char *>(0x1);
    second.data_size = 1;
    second.status = 1;
    std::memcpy(second.qbuf_ext, &secondPro, sizeof(secondPro));
    ASSERT_EQ(socket->rxQueue->Enqueue(&first.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ASSERT_EQ(socket->rxQueue->Enqueue(&second), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segments[2]{};
    ubs_data_list_t list{segments, 2};
    EXPECT_EQ(ubs_poll(54, &list), 1);
    EXPECT_EQ(list.nsegs, 1U);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollConsumesBigdataControl)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(55);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(55, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    MOCKER(&UbsBigdata::HandleRxControl).stubs().will(invoke(MockHandleRxConsumed));
    umq_buf_t qbuf{};
    umq_buf_pro_t pro{};
    pro.imm_data = (1ULL << 20);
    qbuf.buf_data = reinterpret_cast<char *>(0x1);
    qbuf.data_size = 1;
    std::memcpy(qbuf.qbuf_ext, &pro, sizeof(pro));
    ASSERT_EQ(socket->rxQueue->Enqueue(&qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(55, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollBigdataControlFallsThroughWhenNotConsumed)
{
    GlobalMockObject::verify();
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(56);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(56, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEof;
    MOCKER(&UbsBigdata::HandleRxControl).stubs().will(invoke(MockHandleRxNotConsumed));
    PollTestBuf tbuf;
    tbuf.InitPayload("x", 1);
    auto *pro = reinterpret_cast<umq_buf_pro_t *>(tbuf.qbuf.qbuf_ext);
    pro->imm_data = (1ULL << 20);
    ASSERT_EQ(socket->rxQueue->Enqueue(&tbuf.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(56, &list), 1);
    EXPECT_EQ(list.nsegs, 1U);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollNullOutputReturnsEinval)
{
    errno = 0;
    EXPECT_EQ(ubs_poll(1, nullptr), -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST(UbsocketDataTest, PollNullSegmentsReturnsEinval)
{
    ubs_data_list_t list{};
    list.nsegs = 1;
    errno = 0;
    EXPECT_EQ(ubs_poll(1, &list), -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST(UbsocketDataTest, PollZeroCapacityReturnsEinval)
{
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.segments = &segment;
    list.nsegs = 0;
    errno = 0;
    EXPECT_EQ(ubs_poll(1, &list), -1);
    EXPECT_EQ(errno, EINVAL);
}

TEST(UbsocketDataTest, PollInsufficientHeadroomSkipsSegment)
{
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(57);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(57, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    MOCKER_CPP(::umq_buf_free).stubs().will(invoke(MockBufFree));
    umq_buf_t qbuf{};
    umq_buf_pro_t pro{};
    char payload[] = "no-headroom";
    memset(&pro, 0, sizeof(pro));
    memcpy(qbuf.qbuf_ext, &pro, sizeof(pro));
    qbuf.buf_data = payload;
    qbuf.data_size = sizeof(payload);
    qbuf.headroom_size = 0;
    ASSERT_EQ(socket->rxQueue->Enqueue(&qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(57, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
}

TEST(UbsocketDataTest, PollUnknownFdReturnsEpipe)
{
    ubs_data_list_t list{};
    ubs_segment_t segment{};
    list.segments = &segment;
    list.nsegs = 1;
    errno = 0;
    EXPECT_EQ(ubs_poll(9999, &list), -1);
    EXPECT_EQ(errno, EPIPE);
    EXPECT_EQ(list.nsegs, 0U);
}

TEST(UbsocketDataTest, Poll_HeadroomWithAndWithoutGen_PreservesBlockAndPayload)
{
    GlobalMockObject::verify();
    LockRegistry::RegisterDefaultOps();
    ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
    UmqSocket *socket = new UmqSocket(58);
    SocketPtr keep(socket);
    socket->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue());
    ArraySet<Socket>::GetInstance().OverrideItem(58, socket);
    auto oldRecv = ock::ubs::LibcApi::recv_ptr;
    ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
    for (uint16_t genSize : {0, 8}) {
        PollTestBuf tbuf;
        tbuf.InitPayload("payload", 7, genSize / 8);
        tbuf.qbuf.headroom_size += genSize;
        tbuf.qbuf.buf_data += genSize;
        memcpy(tbuf.qbuf.buf_data, "payload", 7);
        const uint64_t gen = 0xf8;
        if (genSize != 0) {
            memcpy(tbuf.storage + sizeof(Block), &gen, sizeof(gen));
        }
        EXPECT_EQ(socket->rxQueue->Enqueue(&tbuf.qbuf), ock::ubs::umq::UmqBufferReceiveQueue::OpResult::OK);
        ubs_segment_t segment{};
        ubs_data_list_t list{&segment, 1};
        EXPECT_EQ(ubs_poll(58, &list), 1);
        EXPECT_EQ(segment.block, static_cast<void *>(tbuf.storage));
        EXPECT_EQ(segment.start_pos, tbuf.qbuf.buf_data);
        EXPECT_EQ(segment.offset, 0u);
        EXPECT_EQ(segment.len, 7u);
        auto *block = static_cast<Block *>(segment.block);
        if (block != nullptr) {
            EXPECT_EQ(block->data, tbuf.qbuf.buf_data);
            EXPECT_EQ(memcmp(block->data, "payload", 7), 0);
            if (genSize != 0) {
                uint64_t savedGen = 0;
                memcpy(&savedGen, tbuf.storage + sizeof(Block), sizeof(savedGen));
                EXPECT_EQ(savedGen, gen);
                memset(tbuf.storage + sizeof(Block), 0, sizeof(gen));
                EXPECT_EQ(block->data, tbuf.qbuf.buf_data);
            }
            block->~Block();
        }
    }
    ock::ubs::LibcApi::recv_ptr = oldRecv;
    ArraySet<Socket>::GetInstance().ReleaseAll();
    GlobalMockObject::verify();
}

class RxHandoffTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        GlobalMockObject::verify();
        LockRegistry::RegisterDefaultOps();
        ASSERT_EQ(ArraySet<Socket>::GetInstance().Init(), 0);
        oldRecv_ = ock::ubs::LibcApi::recv_ptr;
        ock::ubs::LibcApi::recv_ptr = MockRecvEagain;
        MOCKER_CPP(::umq_buf_free).stubs().will(invoke(MockBufFree));
        socket_ = new UmqSocket(59);
        holder_ = SocketPtr(socket_);
        ArraySet<Socket>::GetInstance().OverrideItem(59, socket_);
        budget_ = ock::ubs::MemoryBudget::Create(0, 0);
        socket_->rxQueue.reset(new ock::ubs::umq::UmqBufferReceiveQueue(59, budget_));
    }
    void TearDown() override
    {
        // Queue storage is owned by the fixture and remains valid until after teardown.
        socket_->rxQueue.reset();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        holder_ = nullptr;
        ock::ubs::LibcApi::recv_ptr = oldRecv_;
        GlobalMockObject::verify();
    }
    void Add(unsigned index, bool charged)
    {
        auto &buf = bufs_[index];
        buf.InitPayload("payload", 7, index);
        buf.qbuf.buf_size = index == 0 ? 4224 : 65664;
        if (charged) {
            const auto guard = budget_->CheckRxAdmission(7);
            ASSERT_EQ(guard, ock::ubs::MemoryAdmission::ACCEPTED);
            ASSERT_TRUE(budget_->ChargeRx(buf.qbuf.buf_size));
            ock::ubs::MarkRxCharged(&buf.qbuf);
        }
        ASSERT_EQ(socket_->AddQbuf(&buf.qbuf), 0);
    }
    decltype(ock::ubs::LibcApi::recv_ptr) oldRecv_{};
    UmqSocket *socket_{};
    SocketPtr holder_;
    std::shared_ptr<ock::ubs::MemoryBudget> budget_;
    PollTestBuf bufs_[2];
};

TEST_F(RxHandoffTest, PollReturnsQuotaBeforePhysicalFreeAndKeepsUnconsumedQuota)
{
    Add(0, true); // Small physical blocks can also be READ targets.
    Add(1, true);
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(59, &list), 1);
    EXPECT_EQ(budget_->RxLiveBytes(), 65664u);
    EXPECT_FALSE(ock::ubs::HasRxCharge(&bufs_[0].qbuf));
    EXPECT_EQ(bufs_[0].qbuf.alloc_state, 1u);
    list.nsegs = 1;
    EXPECT_EQ(ubs_poll(59, &list), 1);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
    ock::ubs::UmqApi::umq_buf_free(&bufs_[0].qbuf);
    ock::ubs::UmqApi::umq_buf_free(&bufs_[1].qbuf);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
}

TEST_F(RxHandoffTest, PollBatchReturnsAllChargedQuotaWithoutFreeingPayload)
{
    Add(0, true);
    Add(1, true);
    ubs_segment_t segments[2]{};
    ubs_data_list_t list{segments, 2};
    ASSERT_EQ(ubs_poll(59, &list), 2);
    EXPECT_EQ(list.nsegs, 2u);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
    for (unsigned i = 0; i < 2; ++i) {
        EXPECT_FALSE(ock::ubs::HasRxCharge(&bufs_[i].qbuf));
        EXPECT_EQ(bufs_[i].qbuf.alloc_state, 1u);
        EXPECT_EQ(segments[i].user_ctx, reinterpret_cast<uint64_t>(&bufs_[i].qbuf));
        EXPECT_EQ(memcmp(segments[i].start_pos, "payload", 7), 0);
        static_cast<Block *>(segments[i].block)->~Block();
    }
}

TEST_F(RxHandoffTest, PollErrorDiscardsChargedBufferAndPreservesDeliveredPrefix)
{
    Add(0, true);
    Add(1, true);
    bufs_[1].qbuf.status = 1;
    ubs_segment_t segments[2]{};
    ubs_data_list_t list{segments, 2};
    EXPECT_EQ(ubs_poll(59, &list), 1);
    EXPECT_EQ(list.nsegs, 1u);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
    EXPECT_FALSE(ock::ubs::HasRxCharge(&bufs_[1].qbuf));
}

TEST_F(RxHandoffTest, PollRejectsInvalidHeadroomWithoutLosingQuota)
{
    Add(0, true);
    bufs_[0].qbuf.headroom_size = 0;
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(59, &list), -1);
    EXPECT_EQ(errno, EAGAIN);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
}

TEST_F(RxHandoffTest, OrdinaryLargeBufferDoesNotReleaseOtherReadCharge)
{
    Add(0, true);
    Add(1, false);
    bufs_[0].qbuf.data_size = 0; // Charged but empty: internal discard.
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(59, &list), 1);
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
    EXPECT_EQ(segment.user_ctx, reinterpret_cast<uint64_t>(&bufs_[1].qbuf));
}

TEST_F(RxHandoffTest, ChargedPayloadResemblingReadDoneIsStillDelivered)
{
    Add(0, true);
    UbsCtrlHdr control{};
    control.type = UBS_READ_DONE;
    control.total_len = sizeof(control);
    memcpy(bufs_[0].qbuf.buf_data, &control, sizeof(control));
    bufs_[0].qbuf.data_size = sizeof(control);
    MOCKER_CPP(&UbsBigdata::HandleRxControl).expects(never());
    ubs_segment_t segment{};
    ubs_data_list_t list{&segment, 1};
    EXPECT_EQ(ubs_poll(59, &list), 1);
    EXPECT_EQ(segment.len, sizeof(control));
    EXPECT_EQ(budget_->RxLiveBytes(), 0u);
}

} // namespace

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

#include "profiling/trace/ubsocket_trace.h"

#include <sys/epoll.h>

#include <chrono>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_logger.h"
#include "common/ubsocket_set.h"
#include "core/ubsocket_core_types.h"

using namespace ock::ubs;

namespace {

constexpr int TEST_FD_42 = 42;
constexpr int TEST_FD_43 = 43;
constexpr uint32_t TEST_DRAIN_INTERVAL_MS = 2;
/* how long the worker thread is left running before Stop()/join. Kept small so
 * each test stays well under the 100ms per-UT limit while still letting Run()
 * iterate the drain loop at least once (covers the while(true) branch). */
constexpr uint32_t TEST_RUN_MS = 10;
constexpr uint32_t TEST_TRACE_CAPACITY = 4;

void *FakeGetRpcId()
{
    return nullptr;
}

void *FakeGetRpcCallTimestamp()
{
    return nullptr;
}

class TestSocket : public Socket {
public:
    explicit TestSocket(int fd) : Socket(fd, SocketType::SOCK_TYPE_TCP)
    {
    }

    ~TestSocket() override = default;

    int GetTxFd() override
    {
        return raw_socket_;
    }

    bool IsBindRemote() override
    {
        return false;
    }

    ock::ubs::Result AddTxEvent(const SocketPtr &sock, int epollFd, struct epoll_event *event) override
    {
        (void)sock;
        (void)epollFd;
        (void)event;
        return 0;
    }

    ock::ubs::Result DelTxEvent(const SocketPtr &sock, int epollFd) override
    {
        (void)sock;
        (void)epollFd;
        return 0;
    }

    bool ShouldRegisterTxEvent() override
    {
        return false;
    }

    ock::ubs::Result ProcessEpollEvent(struct epoll_event &event) override
    {
        (void)event;
        return 0;
    }
};

class TracePrintThreadTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        LockRegistry::RegisterDefaultOps();
        ArraySet<Socket>::GetInstance().Init();
        GlobalSetting::UBS_ENABLE_SHARE_JFR = false;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_SPLIT_TRACE_DRAIN_INTERVAL_MS = TEST_DRAIN_INTERVAL_MS;
        /* enable DEBUG logging so the UBS_VLOG_DEBUG "enabled" branches in
         * Start()/Stop()/Run() (ubsocket_trace.cpp) are exercised */
        Logger::Instance().SetLogLevel(LEVEL_DEBUG);
    }

    void TearDown() override
    {
        TracePrintThread::Instance().Stop();
        ArraySet<Socket>::GetInstance().ReleaseAll();
        GlobalMockObject::verify();
        errno = 0;
    }

    void RegisterSocket(int fd)
    {
        TestSocket *sock = new TestSocket(fd);
        ArraySet<Socket>::GetInstance().OverrideItem(fd, sock);
    }
};

TEST(TraceRegistryTest, RegisterRpcIdOps_NullOps_ReturnsInvalidParam)
{
    const ock::ubs::Result ret = TraceRegistry::RegisterRpcIdOps(nullptr);
    EXPECT_EQ(ret, static_cast<ock::ubs::Result>(UBS_INVALID_PARAM));
    GlobalMockObject::verify();
}

TEST(TraceRegistryTest, RegisterRpcIdOps_GetRpcIdNull_ReturnsInvalidParam)
{
    u_external_rpc_id_ops_t ops{};
    ops.get_rpc_id = nullptr;
    ops.get_rpc_call_timestamp = FakeGetRpcCallTimestamp;

    const ock::ubs::Result ret = TraceRegistry::RegisterRpcIdOps(&ops);
    EXPECT_EQ(ret, static_cast<ock::ubs::Result>(UBS_INVALID_PARAM));
    GlobalMockObject::verify();
}

TEST(TraceRegistryTest, RegisterRpcIdOps_GetRpcCallTimestampNull_ReturnsInvalidParam)
{
    u_external_rpc_id_ops_t ops{};
    ops.get_rpc_id = FakeGetRpcId;
    ops.get_rpc_call_timestamp = nullptr;

    const ock::ubs::Result ret = TraceRegistry::RegisterRpcIdOps(&ops);
    EXPECT_EQ(ret, static_cast<ock::ubs::Result>(UBS_INVALID_PARAM));
    GlobalMockObject::verify();
}

TEST(TraceRegistryTest, RegisterRpcIdOps_ValidOps_StoresAndReturnsOk)
{
    u_external_rpc_id_ops_t ops{};
    ops.get_rpc_id = FakeGetRpcId;
    ops.get_rpc_call_timestamp = FakeGetRpcCallTimestamp;

    const ock::ubs::Result ret = TraceRegistry::RegisterRpcIdOps(&ops);
    EXPECT_EQ(ret, 0);
    EXPECT_EQ(TraceRegistry::RPC_ID_OPS.get_rpc_id, FakeGetRpcId);
    EXPECT_EQ(TraceRegistry::RPC_ID_OPS.get_rpc_call_timestamp, FakeGetRpcCallTimestamp);
    GlobalMockObject::verify();
}

TEST_F(TracePrintThreadTest, Start_NotRunning_StartsAndStopsThread)
{
    TracePrintThread &thread = TracePrintThread::Instance();
    thread.Start();
    EXPECT_TRUE(thread.running_.load());
    EXPECT_TRUE(thread.thread_.joinable());

    std::this_thread::sleep_for(std::chrono::milliseconds(TEST_RUN_MS));

    thread.Stop();
    EXPECT_FALSE(thread.running_.load());
    EXPECT_FALSE(thread.thread_.joinable());
}

TEST_F(TracePrintThreadTest, Start_AlreadyRunning_SkipsSecondStart)
{
    TracePrintThread &thread = TracePrintThread::Instance();
    thread.Start();
    thread.Start();

    EXPECT_TRUE(thread.running_.load());

    std::this_thread::sleep_for(std::chrono::milliseconds(TEST_RUN_MS));

    thread.Stop();
    EXPECT_FALSE(thread.running_.load());
    EXPECT_FALSE(thread.thread_.joinable());
}

TEST_F(TracePrintThreadTest, Stop_NotRunning_ReturnsEarly)
{
    TracePrintThread &thread = TracePrintThread::Instance();
    EXPECT_FALSE(thread.running_.load());
    EXPECT_NO_FATAL_FAILURE(thread.Stop());
    EXPECT_FALSE(thread.running_.load());
}

TEST_F(TracePrintThreadTest, DrainAllSockets_WithSockets_IteratesSockets)
{
    RegisterSocket(TEST_FD_42);
    RegisterSocket(TEST_FD_43);
    EXPECT_EQ(ArraySet<Socket>::GetInstance().Size(), 2u);

    TracePrintThread &thread = TracePrintThread::Instance();
    EXPECT_NO_FATAL_FAILURE(thread.DrainAllSockets());

    thread.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(TEST_RUN_MS));
    thread.Stop();
    EXPECT_FALSE(thread.running_.load());
}

TEST_F(TracePrintThreadTest, Stop_RunningTrueNotJoinable_SkipsJoin)
{
    TracePrintThread &thread = TracePrintThread::Instance();
    /* force running state without actually starting the thread_ member:
     * Stop() CAS succeeds, then joinable() is false -> skips thread_.join() */
    thread.running_.store(true, std::memory_order_release);
    EXPECT_TRUE(thread.running_.load());
    EXPECT_FALSE(thread.thread_.joinable());

    EXPECT_NO_FATAL_FAILURE(thread.Stop());
    EXPECT_FALSE(thread.running_.load());
    EXPECT_FALSE(thread.thread_.joinable());
}

TEST_F(TracePrintThreadTest, DrainAllSockets_WithTraceSocket_DrainsSplitTrace)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;

    TestSocket *sock = new TestSocket(TEST_FD_42);
    ArraySet<Socket>::GetInstance().OverrideItem(TEST_FD_42, sock);
    sock->TryCreateSplitTrace();
    EXPECT_NE(sock->GetSplitTrace(), nullptr);

    TracePrintThread &thread = TracePrintThread::Instance();
    EXPECT_NO_FATAL_FAILURE(thread.DrainAllSockets());

    GlobalMockObject::verify();
}

TEST_F(TracePrintThreadTest, Destructor_RunningThread_JoinsThread)
{
    /* local (non-singleton) object: its destructor runs at scope exit while the
     * worker thread is still alive, covering the joinable()==true branch of
     * ~TracePrintThread() (ubsocket_trace.cpp) */
    TracePrintThread thread;
    thread.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(TEST_RUN_MS));
    EXPECT_TRUE(thread.running_.load());
    EXPECT_TRUE(thread.thread_.joinable());
    /* scope exit: ~TracePrintThread() joins the running thread */
}

class SplitTraceTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = TEST_TRACE_CAPACITY;
        Logger::Instance().SetLogLevel(LEVEL_DEBUG);
    }

    void TearDown() override
    {
        GlobalMockObject::verify();
        errno = 0;
    }
};

TEST_F(SplitTraceTest, TraceBuffer_SelfMoveAssign_NoOp)
{
    SplitTrace trace;
    trace.write_bufs_[0].count = 2;
    trace.write_bufs_[0] = std::move(trace.write_bufs_[0]);
    EXPECT_EQ(trace.write_bufs_[0].count, 2u);
}

TEST_F(SplitTraceTest, AddWriteTrace_Simple_AppendsEntry)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    ASSERT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].raw_socket, TEST_FD_42);
    EXPECT_EQ(trace.write_bufs_[0].data[0].type, CORE_WRITE);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 0u);
}

TEST_F(SplitTraceTest, AddWriteTrace_Simple_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_43);
    EXPECT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddWriteTrace_Detail_AppendsEntry)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE_POST_SEND, TEST_FD_42, 7u, 100u, 8u, true);
    ASSERT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].raw_socket, TEST_FD_42);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 7u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].data_size, 100u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].offset, 8u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].type, CORE_WRITE_POST_SEND);
    EXPECT_TRUE(trace.write_bufs_[0].data[0].is_first);
}

TEST_F(SplitTraceTest, AddWriteTrace_Detail_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE_POST_SEND, TEST_FD_42, 7u, 100u, 8u, true);
    trace.AddWriteTrace(CORE_WRITE_POST_SEND, TEST_FD_43, 8u, 200u, 16u, false);
    EXPECT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddWriteTrace_Time_FirstEntryNoCopyThenCopiesLast)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE_POLL_TX, TEST_FD_42, static_cast<uint64_t>(100), static_cast<uint64_t>(200));
    ASSERT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 0u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].start_timestamp, 100u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].end_timestamp, 200u);

    trace.AddWriteTrace(CORE_WRITE_POLL_CQE, TEST_FD_42, static_cast<uint64_t>(300), static_cast<uint64_t>(400),
                        5u);
    ASSERT_EQ(trace.write_bufs_[0].count, 2u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].seq_no, 0u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].poll_num, 5u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].type, CORE_WRITE_POLL_CQE);
    EXPECT_EQ(trace.write_bufs_[0].data[1].start_timestamp, 300u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].end_timestamp, 400u);
}

TEST_F(SplitTraceTest, AddWriteTrace_Time_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE_POLL_TX, TEST_FD_42, static_cast<uint64_t>(100), static_cast<uint64_t>(200));
    trace.AddWriteTrace(CORE_WRITE_POLL_TX, TEST_FD_43, static_cast<uint64_t>(300), static_cast<uint64_t>(400));
    EXPECT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddReadTrace_Detail_AppendsEntry)
{
    SplitTrace trace;
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 3u, 100u, 4u);
    ASSERT_EQ(trace.read_bufs_[0].count, 1u);
    EXPECT_EQ(trace.read_bufs_[0].data[0].raw_socket, TEST_FD_42);
    EXPECT_EQ(trace.read_bufs_[0].data[0].seq_no, 3u);
    EXPECT_EQ(trace.read_bufs_[0].data[0].type, CORE_READ);
}

TEST_F(SplitTraceTest, AddReadTrace_Detail_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 3u, 100u, 4u);
    trace.AddReadTrace(CORE_READ, TEST_FD_43, 3u, 100u, 4u);
    EXPECT_EQ(trace.read_bufs_[0].count, 1u);
    EXPECT_EQ(trace.read_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddReadTrace_Time_FirstEntryNoCopyThenCopiesLast)
{
    SplitTrace trace;
    trace.AddReadTrace(CORE_READ_POLL_RX, TEST_FD_42, static_cast<uint64_t>(100), static_cast<uint64_t>(200));
    ASSERT_EQ(trace.read_bufs_[0].count, 1u);
    EXPECT_EQ(trace.read_bufs_[0].data[0].seq_no, 0u);
    EXPECT_EQ(trace.read_bufs_[0].data[0].start_timestamp, 100u);

    trace.AddReadTrace(CORE_READ_HANDLE_BUF, TEST_FD_42, static_cast<uint64_t>(300), static_cast<uint64_t>(400), 6u);
    ASSERT_EQ(trace.read_bufs_[0].count, 2u);
    EXPECT_EQ(trace.read_bufs_[0].data[1].seq_no, 0u);
    EXPECT_EQ(trace.read_bufs_[0].data[1].poll_num, 6u);
    EXPECT_EQ(trace.read_bufs_[0].data[1].type, CORE_READ_HANDLE_BUF);
}

TEST_F(SplitTraceTest, AddReadTrace_Time_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddReadTrace(CORE_READ_POLL_RX, TEST_FD_42, static_cast<uint64_t>(100), static_cast<uint64_t>(200));
    trace.AddReadTrace(CORE_READ_POLL_RX, TEST_FD_43, static_cast<uint64_t>(300), static_cast<uint64_t>(400));
    EXPECT_EQ(trace.read_bufs_[0].count, 1u);
    EXPECT_EQ(trace.read_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, UpdateWriteFirstTrace_EmptyBuffer_ReturnsEarly)
{
    SplitTrace trace;
    trace.UpdateWriteFirstTrace(CORE_WRITE, 5u, 10u, 2u, true);
    EXPECT_EQ(trace.write_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, UpdateWriteFirstTrace_NoMatchingType_ReturnsEarly)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_READ, TEST_FD_42, 1u, 100u, 0u, false);
    trace.UpdateWriteFirstTrace(CORE_WRITE, 5u, 10u, 2u, true);
    ASSERT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 1u);
}

TEST_F(SplitTraceTest, UpdateWriteFirstTrace_BackfillsZeroSeqEntries)
{
    /* backward scan finds the last CORE_WRITE at pos 0, then the forward loop
     * backfills every following zero-seq entry regardless of type */
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 0u, 0u, 0u, false);
    trace.AddWriteTrace(CORE_READ, TEST_FD_42, 0u, 0u, 0u, false);
    trace.AddWriteTrace(CORE_READ, TEST_FD_42, 0u, 0u, 0u, false);
    trace.UpdateWriteFirstTrace(CORE_WRITE, 5u, 10u, 2u, true);
    ASSERT_EQ(trace.write_bufs_[0].count, 3u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 5u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].data_size, 10u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].offset, 2u);
    EXPECT_TRUE(trace.write_bufs_[0].data[0].is_first);
    EXPECT_EQ(trace.write_bufs_[0].data[1].seq_no, 5u);
    EXPECT_EQ(trace.write_bufs_[0].data[2].seq_no, 5u);
}

TEST_F(SplitTraceTest, UpdateWriteFirstTrace_StopsAtNonZeroSeq)
{
    /* backward scan finds the last CORE_WRITE at pos 1; the forward loop hits a
     * non-zero seq_no immediately and breaks without backfilling */
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 0u, 0u, 0u, false);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 99u, 0u, 0u, false);
    trace.UpdateWriteFirstTrace(CORE_WRITE, 6u, 20u, 3u, false);
    ASSERT_EQ(trace.write_bufs_[0].count, 2u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].seq_no, 0u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].seq_no, 99u);
}

TEST_F(SplitTraceTest, UpdateWriteLastTrace_EmptyBuffer_ReturnsEarly)
{
    SplitTrace trace;
    trace.UpdateWriteLastTrace(CORE_WRITE_POST_SEND, 200u, 16u);
    EXPECT_EQ(trace.write_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, UpdateWriteLastTrace_UpdatesLastEntry)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 0u, 0u, 0u, false);
    trace.UpdateWriteLastTrace(CORE_WRITE_POST_SEND, 200u, 16u);
    ASSERT_EQ(trace.write_bufs_[0].count, 1u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].data_size, 200u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].offset, 16u);
    EXPECT_EQ(trace.write_bufs_[0].data[0].type, CORE_WRITE_POST_SEND);
}

TEST_F(SplitTraceTest, UpdateWriteLastTraceEndTime_EmptyBuffer_ReturnsEarly)
{
    SplitTrace trace;
    trace.UpdateWriteLastTraceEndTime(CORE_WRITE);
    EXPECT_EQ(trace.write_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, UpdateWriteLastTraceEndTime_TypeMismatch_ReturnsEarly)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 0u, 0u, 0u, false);
    trace.UpdateWriteLastTraceEndTime(CORE_WRITE_POST_SEND);
    EXPECT_EQ(trace.write_bufs_[0].data[0].end_timestamp, 0u);
}

TEST_F(SplitTraceTest, UpdateWriteLastTraceEndTime_TypeMatch_CoreWriteNotFound)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE_POLL_TX, TEST_FD_42, 0u, 0u, 0u, false);
    trace.UpdateWriteLastTraceEndTime(CORE_WRITE_POLL_TX);
    EXPECT_EQ(trace.write_bufs_[0].data[0].end_timestamp, 0u);
}

TEST_F(SplitTraceTest, UpdateWriteLastTraceEndTime_TypeMatch_UpdatesCoreWriteEnd)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 0u, 0u, 0u, false);
    trace.AddWriteTrace(CORE_WRITE_POLL_TX, TEST_FD_42, 0u, 0u, 0u, false);
    trace.UpdateWriteLastTraceEndTime(CORE_WRITE_POLL_TX);
    ASSERT_EQ(trace.write_bufs_[0].count, 2u);
    EXPECT_EQ(trace.write_bufs_[0].data[1].end_timestamp, trace.write_bufs_[0].data[0].end_timestamp);
}

TEST_F(SplitTraceTest, UpdateLastReadTrace_EmptyBuffer_ReturnsEarly)
{
    SplitTrace trace;
    trace.UpdateLastReadTrace(CORE_READ);
    EXPECT_EQ(trace.read_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, UpdateLastReadTrace_UpdatesLastEntry)
{
    SplitTrace trace;
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.UpdateLastReadTrace(CORE_READ_POLL_RX);
    ASSERT_EQ(trace.read_bufs_[0].count, 1u);
    EXPECT_EQ(trace.read_bufs_[0].data[0].type, CORE_READ_POLL_RX);
}

TEST_F(SplitTraceTest, AddEpollTrace_Detail_AppendsEntry)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    ASSERT_EQ(trace.epoll_bufs_[0].count, 1u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].raw_socket, TEST_FD_42);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].seq_no, 3u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].type, CORE_EPOLL_REARM);
}

TEST_F(SplitTraceTest, AddEpollTrace_Detail_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_43, 3u, 50u, 4u);
    EXPECT_EQ(trace.epoll_bufs_[0].count, 1u);
    EXPECT_EQ(trace.epoll_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddEpollTrace_Full_AppendsEntry)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_POLL_RX, TEST_FD_42, 3u, 50u, 4u, 100u, 200u);
    ASSERT_EQ(trace.epoll_bufs_[0].count, 1u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].start_timestamp, 100u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].end_timestamp, 200u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].type, CORE_EPOLL_POLL_RX);
}

TEST_F(SplitTraceTest, AddEpollTrace_Full_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_POLL_RX, TEST_FD_42, 3u, 50u, 4u, 100u, 200u);
    trace.AddEpollTrace(CORE_EPOLL_POLL_RX, TEST_FD_43, 3u, 50u, 4u, 300u, 400u);
    EXPECT_EQ(trace.epoll_bufs_[0].count, 1u);
    EXPECT_EQ(trace.epoll_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, AddEpollTrace_NoArgs_EmptyBuffer_ReturnsEarly)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM);
    EXPECT_EQ(trace.epoll_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, AddEpollTrace_NoArgs_CopiesLastEntry)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_ENQUEUE);
    ASSERT_EQ(trace.epoll_bufs_[0].count, 2u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].raw_socket, TEST_FD_42);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].seq_no, 3u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].data_size, 50u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].offset, 4u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].type, CORE_EPOLL_ENQUEUE);
}

TEST_F(SplitTraceTest, AddEpollTrace_NoArgs_BufferFull_Drops)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_ENQUEUE, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_ENQUEUE);
    EXPECT_EQ(trace.epoll_bufs_[0].count, 1u);
    EXPECT_EQ(trace.epoll_bufs_[0].dropped_count, 1u);
}

TEST_F(SplitTraceTest, UpdateEpollDetailByFd_TypeMatchFound_UpdatesEntry)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_ENQUEUE, TEST_FD_43, 3u, 50u, 4u);
    trace.UpdateEpollDetailByFd(TEST_FD_42, CORE_EPOLL_REARM, 100u, 200u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].start_timestamp, 100u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].end_timestamp, 200u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[1].end_timestamp, 0u);
}

TEST_F(SplitTraceTest, UpdateEpollDetailByFd_TypeMatchNotFound_NoChange)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.UpdateEpollDetailByFd(TEST_FD_43, CORE_EPOLL_REARM, 100u, 200u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].start_timestamp, 0u);
}

TEST_F(SplitTraceTest, UpdateEpollDetailByFd_SameFdDiffType_NoChange)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.UpdateEpollDetailByFd(TEST_FD_42, CORE_EPOLL_ENQUEUE, 100u, 200u);
    EXPECT_EQ(trace.epoll_bufs_[0].data[0].start_timestamp, 0u);
}

TEST_F(SplitTraceTest, TrySwap_BelowThreshold_NoSwap)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.TrySwap();
    EXPECT_EQ(trace.write_active_idx_.load(), 0u);
    EXPECT_EQ(trace.read_active_idx_.load(), 0u);
}

TEST_F(SplitTraceTest, TrySwap_AtThreshold_SwapsBothBuffers)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.TrySwap();
    EXPECT_EQ(trace.write_active_idx_.load(), 1u);
    EXPECT_EQ(trace.read_active_idx_.load(), 1u);
    EXPECT_TRUE(trace.write_bufs_[0].frozen.load());
    EXPECT_TRUE(trace.read_bufs_[0].frozen.load());
}

TEST_F(SplitTraceTest, TrySwap_OtherFrozen_NoSwap)
{
    SplitTrace trace;
    trace.write_bufs_[1].frozen.store(true);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.TrySwap();
    EXPECT_EQ(trace.write_active_idx_.load(), 0u);
    EXPECT_FALSE(trace.write_bufs_[0].frozen.load());
}

TEST_F(SplitTraceTest, TrySwap_OtherNonEmpty_NoSwap)
{
    SplitTrace trace;
    trace.write_bufs_[1].count = 1;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.TrySwap();
    EXPECT_EQ(trace.write_active_idx_.load(), 0u);
}

TEST_F(SplitTraceTest, TrySwapEpoll_AtThreshold_Swaps)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.TrySwapEpoll();
    EXPECT_EQ(trace.epoll_active_idx_.load(), 1u);
    EXPECT_TRUE(trace.epoll_bufs_[0].frozen.load());
}

TEST_F(SplitTraceTest, TrySwapEpoll_OtherFrozen_NoSwap)
{
    SplitTrace trace;
    trace.epoll_bufs_[1].frozen.store(true);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.TrySwapEpoll();
    EXPECT_EQ(trace.epoll_active_idx_.load(), 0u);
}

TEST_F(SplitTraceTest, Flush_EmptyBuffers_NoOp)
{
    SplitTrace trace;
    EXPECT_NO_FATAL_FAILURE(trace.Flush());
}

TEST_F(SplitTraceTest, Flush_WithEntries_PrintsAndResets)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42, 7u, 100u, 8u, true);
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    trace.Flush();
    EXPECT_EQ(trace.write_bufs_[0].count, 0u);
    EXPECT_EQ(trace.read_bufs_[0].count, 0u);
    EXPECT_EQ(trace.epoll_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, Flush_WithDroppedCount_PrintsWarn)
{
    GlobalSetting::UBS_SPLIT_TRACE_BUF_CAPACITY = 1;
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_43);
    trace.Flush();
    EXPECT_EQ(trace.write_bufs_[0].dropped_count, 0u);
}

TEST_F(SplitTraceTest, Flush_WithEndTimestamp_PrintsDuration)
{
    SplitTrace trace;
    trace.AddEpollTrace(CORE_EPOLL_POLL_RX, TEST_FD_42, 3u, 50u, 4u, 100u, 200u);
    trace.Flush();
    EXPECT_EQ(trace.epoll_bufs_[0].count, 0u);
}

TEST_F(SplitTraceTest, DrainAndPrint_NotFrozen_NoOp)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddReadTrace(CORE_READ, TEST_FD_42, 0u, 100u, 0u);
    trace.AddEpollTrace(CORE_EPOLL_REARM, TEST_FD_42, 3u, 50u, 4u);
    EXPECT_NO_FATAL_FAILURE(trace.DrainAndPrint());
    EXPECT_EQ(trace.write_bufs_[0].count, 1u);
}

TEST_F(SplitTraceTest, DrainAndPrint_FrozenBuffer_DrainsAndUnfreezes)
{
    SplitTrace trace;
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.TrySwap();
    EXPECT_TRUE(trace.write_bufs_[0].frozen.load());
    trace.AddWriteTrace(CORE_WRITE, TEST_FD_42);
    trace.DrainAndPrint();
    EXPECT_FALSE(trace.write_bufs_[0].frozen.load());
    EXPECT_EQ(trace.write_bufs_[0].count, 0u);
}

} // namespace

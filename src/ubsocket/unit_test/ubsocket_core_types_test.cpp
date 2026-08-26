/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#include <gtest/gtest.h>

#include "core/ubsocket_core_types.h"

using namespace ock::ubs;

class CoreTypesSocketStateTest : public ::testing::Test {
protected:
    void SetUp() override {}
    void TearDown() override {}
};

TEST_F(CoreTypesSocketStateTest, SocketStateValid_AllDefinedStates)
{
    EXPECT_TRUE(SocketStateValid(SOCK_STAT_INIT));
    EXPECT_TRUE(SocketStateValid(SOCK_STAT_RAW_ESTABLISHED));
    EXPECT_TRUE(SocketStateValid(SOCK_STAT_ESTABLISHED));
    EXPECT_TRUE(SocketStateValid(SOCK_STAT_SHUTDOWN));
    EXPECT_TRUE(SocketStateValid(SOCK_STAT_CLOSE));
}

TEST_F(CoreTypesSocketStateTest, SocketStateValid_OutOfRange)
{
    EXPECT_FALSE(SocketStateValid(static_cast<SocketState>(SOCK_STATE_COUNT)));
    EXPECT_FALSE(SocketStateValid(static_cast<SocketState>(SOCK_STATE_COUNT + 1)));
    EXPECT_FALSE(SocketStateValid(static_cast<SocketState>(255)));
}

TEST_F(CoreTypesSocketStateTest, SocketStateToStr_ReturnsExpectedStrings)
{
    EXPECT_EQ(SocketStateToStr(SOCK_STAT_INIT), "init");
    EXPECT_EQ(SocketStateToStr(SOCK_STAT_RAW_ESTABLISHED), "raw_socket_established");
    EXPECT_EQ(SocketStateToStr(SOCK_STAT_ESTABLISHED), "established");
    EXPECT_EQ(SocketStateToStr(SOCK_STAT_SHUTDOWN), "shutdown");
    EXPECT_EQ(SocketStateToStr(SOCK_STAT_CLOSE), "closed");
}

TEST_F(CoreTypesSocketStateTest, SocketStateToStr_OutOfRangeReturnsUnknown)
{
    EXPECT_EQ(SocketStateToStr(static_cast<SocketState>(SOCK_STATE_COUNT)), "unknown");
    EXPECT_EQ(SocketStateToStr(static_cast<SocketState>(SOCK_STATE_COUNT + 1)), "unknown");
}

// ==================== SocketType ====================

class CoreTypesSocketTypeTest : public ::testing::Test {
};

TEST_F(CoreTypesSocketTypeTest, SocketTypeValid_AllDefinedTypes)
{
    EXPECT_TRUE(SocketTypeValid(SocketType::SOCK_TYPE_TCP));
    EXPECT_TRUE(SocketTypeValid(SocketType::SOCK_TYPE_UMQ));
}

TEST_F(CoreTypesSocketTypeTest, SocketTypeValid_OutOfRange)
{
    EXPECT_FALSE(SocketTypeValid(SocketType::SOCK_TYPE_COUNT));
}

TEST_F(CoreTypesSocketTypeTest, SocketTypeToStr_ReturnsExpectedStrings)
{
    EXPECT_EQ(SocketTypeToStr(SocketType::SOCK_TYPE_TCP), "TCP");
    EXPECT_EQ(SocketTypeToStr(SocketType::SOCK_TYPE_UMQ), "UMQ");
}

// ==================== SocketCreateType ====================

class CoreTypesCreateTypeTest : public ::testing::Test {
};

TEST_F(CoreTypesCreateTypeTest, SocketCreateTypeValid_AllDefined)
{
    EXPECT_TRUE(SocketCreateTypeValid(SOCK_CREATE_TYPE_UNKNOWN));
    EXPECT_TRUE(SocketCreateTypeValid(SOCK_CREATE_TYPE_LISTEN));
    EXPECT_TRUE(SocketCreateTypeValid(SOCK_CREATE_TYPE_CONNECT));
    EXPECT_TRUE(SocketCreateTypeValid(SOCK_CREATE_TYPE_ACCEPT));
}

TEST_F(CoreTypesCreateTypeTest, SocketCreateTypeValid_OutOfRange)
{
    EXPECT_FALSE(SocketCreateTypeValid(static_cast<SocketCreateType>(SOCK_CREATE_TYPE_COUNT)));
}

TEST_F(CoreTypesCreateTypeTest, SocketCreateTypeToStr_ReturnsExpectedStrings)
{
    EXPECT_EQ(SocketCreateTypeToStr(SOCK_CREATE_TYPE_UNKNOWN), "unknown");
    EXPECT_EQ(SocketCreateTypeToStr(SOCK_CREATE_TYPE_LISTEN), "listen");
    EXPECT_EQ(SocketCreateTypeToStr(SOCK_CREATE_TYPE_CONNECT), "client");
    EXPECT_EQ(SocketCreateTypeToStr(SOCK_CREATE_TYPE_ACCEPT), "accept");
}

// ==================== Socket class methods ====================

#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_logger.h"
#include "core/ubsocket_socket.h"
#include "core/ubsocket_data_rx.h"
#include "core/ubsocket_data_tx.h"

class TestSocketBase : public SocketBase {
public:
    TestSocketBase(int fd) : SocketBase(fd, SocketType::SOCK_TYPE_TCP) {}
    int GetTxFd() override { return raw_socket_; }
    bool IsBindRemote() override { return false; }
    ock::ubs::Result AddTxEvent(const SocketPtr &sock, int epoll_fd, struct epoll_event *event) override { return UBS_OK; }
    ock::ubs::Result DelTxEvent(const SocketPtr &sock, int epoll_fd) override { return UBS_OK; }
    bool ShouldRegisterTxEvent() override { return false; }
    ock::ubs::Result ProcessEpollEvent(struct epoll_event &event) override { return UBS_OK; }
    ock::ubs::Result Initialize() noexcept override { return UBS_OK; }
    void UnInitialize() noexcept override {}
};

class SocketMethodsTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        LockRegistry::RegisterDefaultOps();
        savedTraceEnabled_ = GlobalSetting::UBS_TRACE_ENABLED;
        GlobalSetting::UBS_TRACE_ENABLED = false;
    }
    void TearDown() override
    {
        GlobalSetting::UBS_TRACE_ENABLED = savedTraceEnabled_;
    }
private:
    bool savedTraceEnabled_;
};

// --- SetPeerIp with valid IP ---
TEST_F(SocketMethodsTest, SetPeerIp_ValidIp)
{
    RawConnInfoV4 conn;
    conn.SetPeerIp("192.168.1.1");
    char buf[INET6_ADDRSTRLEN];
    EXPECT_STREQ(conn.GetPeerIpStr(buf, sizeof(buf)), "192.168.1.1");
}

// --- SetPeerIp with null ---
TEST_F(SocketMethodsTest, SetPeerIp_NullIp)
{
    RawConnInfoV4 conn;
    conn.SetPeerIp(nullptr);
    char buf[INET6_ADDRSTRLEN];
    EXPECT_STREQ(conn.GetPeerIpStr(buf, sizeof(buf)), "");
}

// --- SetPeerIp with empty string ---
TEST_F(SocketMethodsTest, SetPeerIp_EmptyString)
{
    RawConnInfoV4 conn;
    conn.SetPeerIp("");
    char buf[INET6_ADDRSTRLEN];
    EXPECT_STREQ(conn.GetPeerIpStr(buf, sizeof(buf)), "");
}

// --- ConnInfo SetPeerIp ---
TEST_F(SocketMethodsTest, ConnInfo_SetPeerIp_Valid)
{
    ConnInfo conn;
    conn.SetPeerIp("10.0.0.1");
    EXPECT_STREQ(conn.peer_ip, "10.0.0.1");
}

TEST_F(SocketMethodsTest, ConnInfo_SetPeerIp_Null)
{
    ConnInfo conn;
    conn.SetPeerIp(nullptr);
    EXPECT_STREQ(conn.peer_ip, "");
}

// --- Socket State/Type/Fd/IsClient ---
TEST_F(SocketMethodsTest, Socket_State_GetSet)
{
    TestSocketBase sock(42);
    EXPECT_EQ(sock.State(), SOCK_STAT_INIT);
    sock.State(SOCK_STAT_RAW_ESTABLISHED);
    EXPECT_EQ(sock.State(), SOCK_STAT_RAW_ESTABLISHED);
    sock.State(SOCK_STAT_CLOSE);
    EXPECT_EQ(sock.State(), SOCK_STAT_CLOSE);
}

TEST_F(SocketMethodsTest, Socket_Type_Fd)
{
    TestSocketBase sock(99);
    EXPECT_EQ(sock.Type(), SocketType::SOCK_TYPE_TCP);
    EXPECT_EQ(sock.Fd(), 99);
}

TEST_F(SocketMethodsTest, Socket_IsClient_DefaultFalse)
{
    TestSocketBase sock(1);
    EXPECT_FALSE(sock.IsClient());
    auto *ci = sock.MutableConnInfo();
    ASSERT_NE(ci, nullptr);
    ci->type_fd = 1;
    EXPECT_TRUE(sock.IsClient());
}

TEST_F(SocketMethodsTest, Socket_IsClient_SetTrue)
{
    TestSocketBase sock(1);
    auto *ci = sock.MutableConnInfo();
    ASSERT_NE(ci, nullptr);
    ci->type_fd = 1;
    EXPECT_TRUE(sock.IsClient());
}

// --- Socket destructor with split_trace = nullptr (no crash) ---
TEST_F(SocketMethodsTest, Socket_Destructor_NullSplitTrace_NoCrash)
{
    {
        TestSocketBase sock(1);
        EXPECT_EQ(sock.GetSplitTrace(), nullptr);
    }
}

// --- Socket State with SOCK_STAT_CLOSE triggers TRACE_FLUSH (split_trace null, no crash) ---
TEST_F(SocketMethodsTest, Socket_StateClose_NoSplitTrace_NoCrash)
{
    TestSocketBase sock(1);
    EXPECT_EQ(sock.GetSplitTrace(), nullptr);
    sock.State(SOCK_STAT_CLOSE);
}

// --- TryCreateSplitTrace: UBS_SPLIT_TRACE_ENABLED=false → no-op ---
TEST_F(SocketMethodsTest, Socket_TryCreateSplitTrace_Disabled_NoOp)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    EXPECT_EQ(sock.GetSplitTrace(), nullptr);
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
}

// --- TryCreateSplitTrace: UBS_SPLIT_TRACE_LEVEL=NONE → no-op ---
TEST_F(SocketMethodsTest, Socket_TryCreateSplitTrace_LevelNone_NoOp)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_NONE;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    EXPECT_EQ(sock.GetSplitTrace(), nullptr);
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
}

// --- TryCreateSplitTrace: enabled + level matches → creates trace ---
TEST_F(SocketMethodsTest, Socket_TryCreateSplitTrace_Enabled_CreatesTrace)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 65536;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    EXPECT_NE(sock.GetSplitTrace(), nullptr);
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
}

// --- Socket destructor with split_trace != nullptr ---
TEST_F(SocketMethodsTest, Socket_Destructor_WithSplitTrace_CleansUp)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 65536;
    {
        TestSocketBase sock(1);
        sock.TryCreateSplitTrace();
        ASSERT_NE(sock.GetSplitTrace(), nullptr);
        // Destructor should TRACE_FLUSH + delete + decrement count
    }
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
}

// --- Socket State(SOCK_STAT_CLOSE) with split_trace != nullptr ---
TEST_F(SocketMethodsTest, Socket_StateClose_WithSplitTrace_FlushesTrace)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 65536;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    ASSERT_NE(sock.GetSplitTrace(), nullptr);
    sock.State(SOCK_STAT_CLOSE); // Should call TRACE_FLUSH(split_trace)
    EXPECT_EQ(sock.State(), SOCK_STAT_CLOSE);
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
}

// --- Socket State(non-CLOSE) with split_trace does not flush ---
TEST_F(SocketMethodsTest, Socket_StateNonClose_WithSplitTrace_NoFlush)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 65536;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    ASSERT_NE(sock.GetSplitTrace(), nullptr);
    sock.State(SOCK_STAT_ESTABLISHED); // Non-CLOSE, should NOT TRACE_FLUSH
    EXPECT_EQ(sock.State(), SOCK_STAT_ESTABLISHED);
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
}

// --- TryCreateSplitTrace: max sockets reached (CAS fails) ---
TEST_F(SocketMethodsTest, Socket_TryCreateSplitTrace_MaxSocketsReached_NoAlloc)
{
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = true;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_UBSOCKET;
    // Set max to 0 so CAS always fails (current_count 0 < 0 is false)
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 0;
    TestSocketBase sock(1);
    sock.TryCreateSplitTrace();
    EXPECT_EQ(sock.GetSplitTrace(), nullptr); // Should not create trace
    GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
    GlobalSetting::UBS_SPLIT_TRACE_LEVEL = SplitTraceLevel::LEVEL_ALL;
    GlobalSetting::UBS_SPLIT_TRACE_MAX_SOCKETS = 65536;
}

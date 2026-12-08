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
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "common/ubsocket_global_setting.h"
#include "core/ubsocket_socket_helper.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
std::vector<uint8_t> g_sendCapture;
std::vector<uint8_t> g_recvData;
size_t g_recvPos = 0;
int g_recvEagainCount = 0;
int g_recvEintrCount = 0;
int g_fcntlGetRet = 0;
int g_fcntlSetRet = 0;
long g_fcntlSetArg = -1;
int g_setsockoptRet = 0;
int g_getsockoptMode = 0; /* 0: fail, 1: ub opt=1, 2: ub opt=0, 3: tfo syn-data, 4: tfo no-syn-data */
bool g_sendAlwaysEagain = false;
bool g_sendFail = false;
int g_sendCallCount = 0;

ssize_t MockSendCapture(int, const void *buf, size_t size, int)
{
    if (g_sendFail) {
        errno = EPIPE;
        return -1;
    }
    if (g_sendAlwaysEagain) {
        /* make the elapsed-time based timeout observable */
        usleep(1000);
        errno = EAGAIN;
        return -1;
    }
    if (g_sendCallCount++ == 0 && g_recvEagainCount > 0) {
        g_recvEagainCount--;
        errno = EAGAIN;
        return -1;
    }
    const auto *bytes = static_cast<const uint8_t *>(buf);
    g_sendCapture.insert(g_sendCapture.end(), bytes, bytes + size);
    errno = 0;
    return static_cast<ssize_t>(size);
}

ssize_t MockRecvScript(int, void *buf, size_t size, int)
{
    if (g_recvEintrCount > 0) {
        g_recvEintrCount--;
        errno = EINTR;
        return -1;
    }
    if (g_recvEagainCount > 0) {
        g_recvEagainCount--;
        errno = EAGAIN;
        return -1;
    }
    if (g_recvPos >= g_recvData.size()) {
        errno = 0;
        return 0;
    }
    size_t copySize = std::min(size, g_recvData.size() - g_recvPos);
    memcpy(buf, g_recvData.data() + g_recvPos, copySize);
    g_recvPos += copySize;
    errno = 0;
    return static_cast<ssize_t>(copySize);
}

ssize_t MockRecvFail(int, void *, size_t, int)
{
    errno = EPIPE;
    return -1;
}

ssize_t MockRecvEagainAlways(int, void *, size_t, int)
{
    errno = EAGAIN;
    return -1;
}

int MockFcntlVariadic(int, int cmd, ...)
{
    if (cmd == F_GETFL) {
        return g_fcntlGetRet;
    }
    va_list args;
    va_start(args, cmd);
    g_fcntlSetArg = va_arg(args, long);
    va_end(args);
    return g_fcntlSetRet;
}

int MockSetSockOpt(int, int, int, const void *, socklen_t)
{
    return g_setsockoptRet;
}

int MockGetSockOpt(int, int, int, void *optval, socklen_t *optlen)
{
    switch (g_getsockoptMode) {
        case 1:
        case 2: {
            *static_cast<int *>(optval) = (g_getsockoptMode == 1) ? 1 : 0;
            *optlen = sizeof(int);
            return 0;
        }
        case 3:
        case 4: {
            auto *info = static_cast<struct tcp_info *>(optval);
            memset(info, 0, sizeof(*info));
            info->tcpi_options = (g_getsockoptMode == 3) ? TCPI_OPT_SYN_DATA : 0;
            *optlen = sizeof(*info);
            return 0;
        }
        default:
            errno = ENOPROTOOPT;
            return -1;
    }
}

void BuildWire(uint32_t bodyLen, const std::vector<uint8_t> &body, std::vector<uint8_t> &wire)
{
    wire.resize(sizeof(bodyLen) + body.size());
    memcpy(wire.data(), &bodyLen, sizeof(bodyLen));
    if (!body.empty()) {
        memcpy(wire.data() + sizeof(bodyLen), body.data(), body.size());
    }
}

sockaddr_in MakeSockAddrV4(const char *ip, uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, ip, &addr.sin_addr);
    return addr;
}
} // namespace

class UbsocketSocketHelperTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        (void)LibcApi::Load();
        savedSend_ = LibcApi::send_ptr;
        savedRecv_ = LibcApi::recv_ptr;
        savedFcntl_ = LibcApi::fcntl_ptr;
        savedSetsockopt_ = LibcApi::setsockopt_ptr;
        savedGetsockopt_ = LibcApi::getsockopt_ptr;

        LibcApi::send_ptr = MockSendCapture;
        LibcApi::recv_ptr = MockRecvScript;
        LibcApi::fcntl_ptr = MockFcntlVariadic;
        LibcApi::setsockopt_ptr = MockSetSockOpt;
        LibcApi::getsockopt_ptr = MockGetSockOpt;

        g_sendCapture.clear();
        g_recvData.clear();
        g_recvPos = 0;
        g_recvEagainCount = 0;
        g_recvEintrCount = 0;
        g_fcntlGetRet = 0;
        g_fcntlSetRet = 0;
        g_fcntlSetArg = -1;
        g_setsockoptRet = 0;
        g_getsockoptMode = 0;
        g_sendAlwaysEagain = false;
        g_sendFail = false;
        g_sendCallCount = 0;
        GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    }

    void TearDown() override
    {
        LibcApi::send_ptr = savedSend_;
        LibcApi::recv_ptr = savedRecv_;
        LibcApi::fcntl_ptr = savedFcntl_;
        LibcApi::setsockopt_ptr = savedSetsockopt_;
        LibcApi::getsockopt_ptr = savedGetsockopt_;
        GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    }

    send_api savedSend_ = nullptr;
    recv_api savedRecv_ = nullptr;
    fcntl_api savedFcntl_ = nullptr;
    setsockopt_api savedSetsockopt_ = nullptr;
    getsockopt_api savedGetsockopt_ = nullptr;
};

TEST_F(UbsocketSocketHelperTest, ExtractIpAndPort)
{
    EXPECT_EQ("", SocketConnHelper::ExtractIpFromSockAddr(nullptr));
    EXPECT_EQ(0, SocketConnHelper::ExtractPortFromSockAddr(nullptr));

    sockaddr_in v4 = MakeSockAddrV4("127.0.0.1", 8080);
    EXPECT_EQ("127.0.0.1", SocketConnHelper::ExtractIpFromSockAddr(reinterpret_cast<sockaddr *>(&v4)));
    EXPECT_EQ(8080, SocketConnHelper::ExtractPortFromSockAddr(reinterpret_cast<sockaddr *>(&v4)));

    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_port = htons(9090);
    inet_pton(AF_INET6, "::1", &v6.sin6_addr);
    EXPECT_EQ("::1", SocketConnHelper::ExtractIpFromSockAddr(reinterpret_cast<sockaddr *>(&v6)));
    EXPECT_EQ(9090, SocketConnHelper::ExtractPortFromSockAddr(reinterpret_cast<sockaddr *>(&v6)));

    sockaddr unsupported{};
    unsupported.sa_family = AF_UNIX;
    EXPECT_EQ("", SocketConnHelper::ExtractIpFromSockAddr(&unsupported));
    EXPECT_EQ(0, SocketConnHelper::ExtractPortFromSockAddr(&unsupported));
}

TEST_F(UbsocketSocketHelperTest, PackSockAddrToId)
{
    EXPECT_EQ(0U, SocketConnHelper::PackSockAddrToId(nullptr));

    sockaddr unsupported{};
    unsupported.sa_family = AF_UNIX;
    EXPECT_EQ(0U, SocketConnHelper::PackSockAddrToId(&unsupported));

    sockaddr_in v4 = MakeSockAddrV4("10.0.0.1", 0x1234);
    const uint64_t expected = (static_cast<uint64_t>(0x0A000001U) << 16) | 0x1234U;
    EXPECT_EQ(expected, SocketConnHelper::PackSockAddrToId(reinterpret_cast<sockaddr *>(&v4)));
}

TEST_F(UbsocketSocketHelperTest, BlockingFlags)
{
    g_fcntlGetRet = 0;
    EXPECT_TRUE(SocketConnHelper::IsBlocking(3));
    g_fcntlGetRet = O_NONBLOCK;
    EXPECT_FALSE(SocketConnHelper::IsBlocking(3));
    g_fcntlGetRet = -1;
    EXPECT_FALSE(SocketConnHelper::IsBlocking(3));

    g_fcntlGetRet = O_NONBLOCK;
    g_fcntlSetRet = 0;
    EXPECT_EQ(0, SocketConnHelper::SetBlocking(3));
    EXPECT_EQ(0, g_fcntlSetArg & O_NONBLOCK);

    g_fcntlGetRet = 0;
    EXPECT_EQ(0, SocketConnHelper::SetBlocking(3));

    g_fcntlGetRet = -1;
    EXPECT_EQ(-1, SocketConnHelper::SetBlocking(3));

    g_fcntlGetRet = 0;
    g_fcntlSetRet = 0;
    EXPECT_EQ(0, SocketConnHelper::SetNonBlocking(3));
    EXPECT_NE(0, g_fcntlSetArg & O_NONBLOCK);

    g_fcntlGetRet = O_NONBLOCK;
    EXPECT_EQ(0, SocketConnHelper::SetNonBlocking(3));

    g_fcntlGetRet = -1;
    EXPECT_EQ(-1, SocketConnHelper::SetNonBlocking(3));
}

TEST_F(UbsocketSocketHelperTest, TcpNoDelayAndTimeout)
{
    g_setsockoptRet = 0;
    EXPECT_EQ(0, SocketConnHelper::SetTcpNoDelay(3));
    g_setsockoptRet = -1;
    EXPECT_EQ(-1, SocketConnHelper::SetTcpNoDelay(3));

    const uint64_t now = SocketConnHelper::GetTimeMs();
    EXPECT_GT(now, 0U);
    EXPECT_FALSE(SocketConnHelper::IsTimeout(now, 1000));
    EXPECT_TRUE(SocketConnHelper::IsTimeout(now - 1000, 10));
}

TEST_F(UbsocketSocketHelperTest, IsUbsConnectionHandshakeModes)
{
    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::UB_SOCK_OPT;
    g_getsockoptMode = 1;
    EXPECT_TRUE(SocketConnHelper::IsUbsConnection(3));
    g_getsockoptMode = 2;
    EXPECT_FALSE(SocketConnHelper::IsUbsConnection(3));
    g_getsockoptMode = 0;
    EXPECT_FALSE(SocketConnHelper::IsUbsConnection(3));

    GlobalSetting::UBS_HAND_SHAKE_MODE = UBHandshakeMode::TFO;
    g_getsockoptMode = 3;
    EXPECT_TRUE(SocketConnHelper::IsUbsConnection(3));
    g_getsockoptMode = 4;
    EXPECT_FALSE(SocketConnHelper::IsUbsConnection(3));
    g_getsockoptMode = 0;
    EXPECT_FALSE(SocketConnHelper::IsUbsConnection(3));

    GlobalSetting::UBS_HAND_SHAKE_MODE = static_cast<UBHandshakeMode>(0x7F);
    EXPECT_FALSE(SocketConnHelper::IsUbsConnection(3));
}

TEST_F(UbsocketSocketHelperTest, SendSocketData)
{
    const char payload[] = "abcdef";
    EXPECT_EQ(6, SocketConnHelper::SendSocketData(3, payload, sizeof(payload) - 1, 100));
    ASSERT_EQ(sizeof(payload) - 1, g_sendCapture.size());
    EXPECT_EQ(0, memcmp(g_sendCapture.data(), payload, sizeof(payload) - 1));

    g_sendCapture.clear();
    g_sendCallCount = 0;
    g_recvEagainCount = 1; /* reuse the injection counter: first send returns EAGAIN */
    EXPECT_EQ(6, SocketConnHelper::SendSocketData(3, payload, sizeof(payload) - 1, 100));
    EXPECT_EQ(sizeof(payload) - 1, g_sendCapture.size());

    g_sendCapture.clear();
    g_sendFail = true;
    EXPECT_EQ(-1, SocketConnHelper::SendSocketData(3, payload, sizeof(payload) - 1, 100));

    g_sendFail = false;
    g_sendAlwaysEagain = true;
    errno = 0;
    /* timeout with no byte sent: the last failed send value (-1) is returned with ETIMEDOUT */
    EXPECT_EQ(-1, SocketConnHelper::SendSocketData(3, payload, sizeof(payload) - 1, 0));
    EXPECT_EQ(ETIMEDOUT, errno);
}

TEST_F(UbsocketSocketHelperTest, RecvSocketData)
{
    const char script[] = "abcdef";
    g_recvData.assign(script, script + sizeof(script) - 1);
    char buf[6] = {0};
    EXPECT_EQ(6, SocketConnHelper::RecvSocketData(3, buf, sizeof(buf), 100));
    EXPECT_EQ(0, memcmp(buf, script, sizeof(buf)));

    g_recvPos = 0;
    g_recvEintrCount = 1;
    EXPECT_EQ(6, SocketConnHelper::RecvSocketData(3, buf, sizeof(buf), 100));

    g_recvData.clear();
    g_recvPos = 0;
    EXPECT_EQ(0, SocketConnHelper::RecvSocketData(3, buf, sizeof(buf), 100));

    LibcApi::recv_ptr = MockRecvFail;
    EXPECT_EQ(-1, SocketConnHelper::RecvSocketData(3, buf, sizeof(buf), 100));

    LibcApi::recv_ptr = MockRecvEagainAlways;
    errno = 0;
    EXPECT_EQ(-1, SocketConnHelper::RecvSocketData(3, buf, sizeof(buf), 0));
    EXPECT_EQ(ETIMEDOUT, errno);
}

TEST_F(UbsocketSocketHelperTest, RecvSocketDataPollsWhenEagain)
{
    int fds[2] = {-1, -1};
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ASSERT_EQ(1, write(fds[1], "x", 1));

    const char script[] = "abcdef";
    g_recvData.assign(script, script + sizeof(script) - 1);
    g_recvEagainCount = 1;
    char buf[6] = {0};
    EXPECT_EQ(6, SocketConnHelper::RecvSocketData(fds[0], buf, sizeof(buf), 100));
    EXPECT_EQ(0, memcmp(buf, script, sizeof(buf)));

    close(fds[0]);
    close(fds[1]);
}

TEST_F(UbsocketSocketHelperTest, RecvSocketDataPollTimeout)
{
    int fds[2] = {-1, -1};
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    LibcApi::recv_ptr = MockRecvEagainAlways;
    char buf[4] = {0};
    errno = 0;
    EXPECT_EQ(-1, SocketConnHelper::RecvSocketData(fds[0], buf, sizeof(buf), 20));
    EXPECT_EQ(ETIMEDOUT, errno);
    close(fds[0]);
    close(fds[1]);
}

TEST_F(UbsocketSocketHelperTest, FlushSocketMsg)
{
    const char script[] = "abc";
    g_recvData.assign(script, script + sizeof(script) - 1);
    SocketConnHelper::FlushSocketMsg(3);
    EXPECT_EQ(g_recvData.size(), g_recvPos);

    g_recvData.clear();
    g_recvPos = 0;
    g_recvEagainCount = 1;
    SocketConnHelper::FlushSocketMsg(3);

    LibcApi::recv_ptr = MockRecvFail;
    SocketConnHelper::FlushSocketMsg(3);
}

TEST_F(UbsocketSocketHelperTest, SendLengthPrefixed)
{
    const char body[] = "body";
    EXPECT_EQ(UBS_OK, SocketConnHelper::SendLengthPrefixed(3, body, sizeof(body) - 1, 100));
    ASSERT_EQ(sizeof(uint32_t) + sizeof(body) - 1, g_sendCapture.size());
    uint32_t wireLen = 0;
    memcpy(&wireLen, g_sendCapture.data(), sizeof(wireLen));
    EXPECT_EQ(sizeof(body) - 1, wireLen);
    EXPECT_EQ(0, memcmp(g_sendCapture.data() + sizeof(uint32_t), body, sizeof(body) - 1));

    g_sendCapture.clear();
    g_sendFail = true;
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::SendLengthPrefixed(3, body, sizeof(body) - 1, 100));
}

TEST_F(UbsocketSocketHelperTest, RecvLengthPrefixedExactAndShortBody)
{
    std::vector<uint8_t> body = {1, 2, 3, 4};
    BuildWire(static_cast<uint32_t>(body.size()), body, g_recvData);
    uint8_t out[4] = {0};
    EXPECT_EQ(UBS_OK, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));
    EXPECT_EQ(0, memcmp(out, body.data(), body.size()));

    g_recvData.clear();
    g_recvPos = 0;
    body = {5, 6};
    BuildWire(static_cast<uint32_t>(body.size()), body, g_recvData);
    uint8_t shortOut[4] = {0xff, 0xff, 0xff, 0xff};
    EXPECT_EQ(UBS_OK, SocketConnHelper::RecvLengthPrefixed(3, shortOut, sizeof(shortOut), 100));
    EXPECT_EQ(5, shortOut[0]);
    EXPECT_EQ(6, shortOut[1]);
    EXPECT_EQ(0, shortOut[2]);
    EXPECT_EQ(0, shortOut[3]);
}

/* 与异步 LengthPrefixedReader 一致：同步路径拒绝 0 长度帧，且不做零填 */
TEST_F(UbsocketSocketHelperTest, RecvLengthPrefixedRejectsZeroBody)
{
    uint8_t out[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    BuildWire(0, {}, g_recvData);

    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));
    /* 拒绝时不得零填，否则调用方会拿全零结构体继续判断 */
    EXPECT_EQ(0xaa, out[0]);
    EXPECT_EQ(0xdd, out[3]);
}

TEST_F(UbsocketSocketHelperTest, RecvLengthPrefixedDiscardsExcess)
{
    std::vector<uint8_t> body = {7, 8, 9, 10, 11, 12};
    BuildWire(static_cast<uint32_t>(body.size()), body, g_recvData);
    uint8_t out[4] = {0};
    EXPECT_EQ(UBS_OK, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));
    EXPECT_EQ(0, memcmp(out, body.data(), sizeof(out)));
    EXPECT_EQ(g_recvData.size(), g_recvPos);

    /* excess larger than the bounded discard window is rejected after reading the body */
    g_recvData.clear();
    g_recvPos = 0;
    body = {1, 2, 3, 4};
    BuildWire(static_cast<uint32_t>(sizeof(out)) + 64U * 1024U + 1U, body, g_recvData);
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));
}

TEST_F(UbsocketSocketHelperTest, RecvLengthPrefixedFailures)
{
    uint8_t out[4] = {0};
    /* prefix read returns EOF */
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));

    /* body read returns EOF */
    uint32_t bodyLen = 4;
    g_recvData.resize(sizeof(bodyLen));
    memcpy(g_recvData.data(), &bodyLen, sizeof(bodyLen));
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));

    /* discard read returns EOF */
    g_recvData.clear();
    g_recvPos = 0;
    bodyLen = 6;
    g_recvData.resize(sizeof(bodyLen) + 4);
    memcpy(g_recvData.data(), &bodyLen, sizeof(bodyLen));
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));

    /* prefix error injection */
    g_recvData.clear();
    g_recvPos = 0;
    LibcApi::recv_ptr = MockRecvFail;
    EXPECT_EQ(UBS_ERROR, SocketConnHelper::RecvLengthPrefixed(3, out, sizeof(out), 100));
}

TEST_F(UbsocketSocketHelperTest, CpuTopologyHelpers)
{
    EXPECT_EQ(-1, SocketConnHelper::GetFirstCpuFromCpulist(""));
    EXPECT_EQ(0, SocketConnHelper::GetFirstCpuFromCpulist("0-3"));
    EXPECT_EQ(5, SocketConnHelper::GetFirstCpuFromCpulist("5"));
    EXPECT_EQ(2, SocketConnHelper::GetFirstCpuFromCpulist("2,4"));
    EXPECT_EQ(-1, SocketConnHelper::GetFirstCpuFromCpulist("x-y"));

    std::vector<uint32_t> numaIds = SocketConnHelper::GetSocketIdsViaNumaSysfs();
    EXPECT_TRUE(std::is_sorted(numaIds.begin(), numaIds.end()));
    EXPECT_EQ(std::adjacent_find(numaIds.begin(), numaIds.end()), numaIds.end());

    std::vector<uint32_t> numaOnly = SocketConnHelper::GetSocketIdsViaNuma();
    EXPECT_TRUE(std::is_sorted(numaOnly.begin(), numaOnly.end()));
    std::vector<uint32_t> cpuScan = SocketConnHelper::GetSocketIdsViaCpuScan();
    EXPECT_TRUE(std::is_sorted(cpuScan.begin(), cpuScan.end()));

    EXPECT_EQ(-1, SocketConnHelper::GetSocketIdOfCpu(-1));
    EXPECT_GE(SocketConnHelper::GetCurrentProcessSocketId(), -1);
}

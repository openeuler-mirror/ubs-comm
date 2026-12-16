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

#include <sys/epoll.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "common/ubsocket_scope_exit.h"
#include "core/ubsocket_socket_helper.h"
#include "core/urma/urma_backend.h"
#include "iobuf/shrink_allocator/ubsocket_alloc_fixed_size_dfx.h"
#include "profiling/statistics/cli_message_buffer.h"
#include "profiling/statistics/cli_message_header.h"
#include "profiling/statistics/cli_server.h"
#include "profiling/statistics/stat_data.h"
#include "under_api/dl_libc_api.h"

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>

namespace ock {
namespace ubs {
namespace {

/* fake descriptor numbers handed out by the LibcApi replacements */
constexpr int TEST_UDS_FD = 100;
constexpr int TEST_WAKEUP_FD = 101;
constexpr int TEST_EPOLL_FD = 102;
constexpr int TEST_CONN_FD = 103;
constexpr size_t WAKEUP_VALUE_SIZE = sizeof(uint64_t);
constexpr int FAKE_EPOLL_POLL_MS = 5;
constexpr int EINTR_TEST_ERRNO = EINTR;
constexpr int EBADF_TEST_ERRNO = EBADF;
constexpr int EACCES_TEST_ERRNO = EACCES;
constexpr int EMSGSIZE_TEST_ERRNO = EMSGSIZE;
constexpr int UNKNOWN_IOBUF_ERROR = 999;
constexpr size_t ONE_SETSOCKOPT_CALL = 1;
constexpr size_t TWO_SETSOCKOPT_CALLS = 2;

/* ---- fake epoll_wait: a scriptable event queue so the event loop is driven from the test ---- */
std::mutex g_epollMutex;
std::deque<epoll_event> g_queuedEvents;
std::condition_variable g_epollCv;
std::atomic<int> g_epollWaitFailRet{0};
std::atomic<int> g_epollWaitErrno{0};

void PushEvent(int fd, uint32_t events)
{
    std::lock_guard<std::mutex> lock(g_epollMutex);
    epoll_event item{};
    item.events = events;
    item.data.fd = fd;
    g_queuedEvents.push_back(item);
    g_epollCv.notify_all();
}

int FakeEpollWait(int epfd, epoll_event *events, int maxevents, int timeout)
{
    (void)epfd;
    (void)timeout;
    {
        std::unique_lock<std::mutex> lock(g_epollMutex);
        g_epollCv.wait_for(lock, std::chrono::milliseconds(FAKE_EPOLL_POLL_MS),
                           [] { return !g_queuedEvents.empty() || g_epollWaitFailRet != 0; });
    }
    const int failRet = g_epollWaitFailRet.exchange(0);
    if (failRet != 0) {
        errno = g_epollWaitErrno.load();
        return failRet;
    }
    std::lock_guard<std::mutex> lock(g_epollMutex);
    int count = 0;
    while (!g_queuedEvents.empty() && count < maxevents) {
        events[count++] = g_queuedEvents.front();
        g_queuedEvents.pop_front();
    }
    return count;
}

/* ---- fake CLI wire: SocketConnHelper replacements driven by per-scenario globals ----
 * 全部脚本开关与计数使用 std::atomic: 服务线程在 fake 内读写、测试线程在 WaitFor/断言
 * 中读取, 普通整型跨线程裸读裸写属 data race(纯写方/读方两侧均需原子)。 */
std::mutex g_ioMutex;
std::atomic<int> g_sendCalls{0};
std::atomic<int> g_recvCalls{0};
std::atomic<int> g_sendFailAtCall{0};       /* 1-based; that call returns a short count */
std::atomic<bool> g_recvFailArmed{false};   /* the next recv returns a short count once, then disarms */
std::atomic<int> g_setsockoptFailAtCall{0}; /* 1-based; that setsockopt call returns -1 */
std::vector<std::string> g_sentPayloads;    /* only touch under g_ioMutex */
std::atomic<CLICommand> g_nextCmd{CLICommand::STAT};
std::atomic<CLITypeParam> g_nextType{CLITypeParam::INVALID};
std::atomic<uint32_t> g_nextDataSize{0};

void ResetIoScript(CLICommand cmd, CLITypeParam type, uint32_t dataSize)
{
    std::lock_guard<std::mutex> lock(g_ioMutex);
    g_sendCalls = 0;
    g_recvCalls = 0;
    g_sendFailAtCall = 0;
    g_recvFailArmed = false;
    g_setsockoptFailAtCall = 0;
    g_sentPayloads.clear();
    g_nextCmd = cmd;
    g_nextType = type;
    g_nextDataSize = dataSize;
}

ssize_t FakeSendSocketData(int fd, const void *buf, size_t size, uint32_t timeoutMs)
{
    (void)fd;
    (void)timeoutMs;
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_sendCalls + 1 == g_sendFailAtCall.load()) {
        ++g_sendCalls;
        return static_cast<ssize_t>(size) - 1;
    }
    /* payload 必须先落账再自增计数: RunCommand 以计数达标为完成信号,
     * 顺序颠倒会让测试线程读到"计数已够、payload 缺失"的中间态 */
    g_sentPayloads.emplace_back(static_cast<const char *>(buf), size);
    ++g_sendCalls;
    return static_cast<ssize_t>(size);
}

ssize_t FakeRecvSocketData(int fd, const void *buf, size_t size, uint32_t timeoutMs)
{
    (void)fd;
    (void)timeoutMs;
    std::lock_guard<std::mutex> lock(g_ioMutex);
    ++g_recvCalls;
    if (g_recvFailArmed.exchange(false)) {
        return 0;
    }
    if (size < sizeof(CLIControlHeader)) {
        return 0;
    }
    auto *header = static_cast<CLIControlHeader *>(const_cast<void *>(buf));
    header->cmd_id = g_nextCmd.load();
    header->error_code = CLIErrorCode::OK;
    header->data_size = g_nextDataSize.load();
    header->type = g_nextType.load();
    return static_cast<ssize_t>(sizeof(CLIControlHeader));
}

/* ---- fake profiling entries behind the DELAY command ---- */
std::atomic<int> g_profilingCombineRet{static_cast<int>(UBS_OK)};
std::atomic<int> g_profilingInitRet{static_cast<int>(UBS_OK)};
std::atomic<int> g_profilingResetCalls{0};

int FakeProfilingCombine(std::string &outStr)
{
    if (g_profilingCombineRet == static_cast<int>(UBS_OK)) {
        outStr = "trace-data";
    }
    return g_profilingCombineRet;
}

int FakeProfilingInit(uint32_t tracepointCount, const char *dumpPath, uint16_t dumpIntervalMin,
                      extra_prof_type_t extraProfType)
{
    (void)tracepointCount;
    (void)dumpPath;
    (void)dumpIntervalMin;
    (void)extraProfType;
    return g_profilingInitRet;
}

void FakeProfilingReset()
{
    ++g_profilingResetCalls;
}

/* ---- fake iobuf collection behind the IOBUF command ---- */
enum IobufMode {
    IOBUF_OK_TEXT,
    IOBUF_OK_HUGE,
    IOBUF_OK_EMPTY,
    IOBUF_ERROR_CODE,
};

std::atomic<IobufMode> g_iobufMode{IOBUF_OK_TEXT};
std::atomic<int> g_iobufError{0};

int FakeCollectIobufDump(shrink_allocator::FixedPoolDumpData &dump)
{
    dump.inited = true;
    if (g_iobufMode == IOBUF_ERROR_CODE) {
        return g_iobufError;
    }
    return 0;
}

void FakeFormatDumpData(const shrink_allocator::FixedPoolDumpData &, std::ostream &os)
{
    switch (g_iobufMode.load()) {
        case IOBUF_OK_EMPTY:
            return;
        case IOBUF_OK_HUGE:
            os << std::string(CLI_MAX_RESPONSE_SIZE + 1, 'x'); /* force the EMSGSIZE guard */
            return;
        case IOBUF_OK_TEXT:
        case IOBUF_ERROR_CODE:
        default:
            os << "iobuf-dump-text\n";
            return;
    }
}

/* ---- LibcApi replacements ---- */
std::atomic<int> g_socketRet{TEST_UDS_FD};
std::atomic<int> g_eventfdRet{TEST_WAKEUP_FD};
std::atomic<int> g_epollCreateRet{TEST_EPOLL_FD};
std::atomic<int> g_acceptRet{TEST_CONN_FD};
std::atomic<int> g_bindRet{0};
std::atomic<int> g_listenRet{0};
std::atomic<int> g_epollCtlFailAtCall{0};
std::atomic<int> g_epollCtlCalls{0};
std::atomic<int> g_setsockoptCalls{0};
std::atomic<ssize_t> g_writeRet{static_cast<ssize_t>(WAKEUP_VALUE_SIZE)};
std::atomic<ssize_t> g_readRet{static_cast<ssize_t>(WAKEUP_VALUE_SIZE)};
std::atomic<int> g_closeCalls{0};
std::atomic<int> g_shutdownCalls{0};

int FakeSocket(int domain, int type, int protocol)
{
    (void)domain;
    (void)type;
    (void)protocol;
    return g_socketRet;
}

int FakeEventfd(unsigned int count, int flags)
{
    (void)count;
    (void)flags;
    return g_eventfdRet;
}

int FakeBind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    (void)fd;
    (void)addr;
    (void)addrlen;
    return g_bindRet;
}

int FakeListen(int fd, int backlog)
{
    (void)fd;
    (void)backlog;
    return g_listenRet;
}

int FakeEpollCreate(int size)
{
    (void)size;
    return g_epollCreateRet;
}

int FakeEpollCtl(int epfd, int op, int fd, struct epoll_event *event)
{
    (void)epfd;
    (void)op;
    (void)fd;
    (void)event;
    ++g_epollCtlCalls;
    return g_epollCtlCalls == g_epollCtlFailAtCall ? -1 : 0;
}

int FakeAccept(int socket, struct sockaddr *address, socklen_t *addressLen)
{
    (void)socket;
    (void)address;
    (void)addressLen;
    return g_acceptRet;
}

int FakeSetsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
    (void)fd;
    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    ++g_setsockoptCalls;
    return g_setsockoptCalls == g_setsockoptFailAtCall ? -1 : 0;
}

int FakeClose(int fd)
{
    (void)fd;
    ++g_closeCalls;
    return 0;
}

int FakeShutdown(int fd, int how)
{
    (void)fd;
    (void)how;
    ++g_shutdownCalls;
    return 0;
}

ssize_t FakeWrite(int fd, const void *buf, size_t n)
{
    (void)fd;
    (void)buf;
    (void)n;
    return g_writeRet;
}

ssize_t FakeRead(int fd, void *buf, size_t nbytes)
{
    (void)fd;
    (void)buf;
    (void)nbytes;
    return g_readRet;
}

void InstallLibcApiFakes()
{
    LibcApi::socket_ptr = FakeSocket;
    LibcApi::eventfd_ptr = FakeEventfd;
    LibcApi::bind_ptr = FakeBind;
    LibcApi::listen_ptr = FakeListen;
    LibcApi::epoll_create_ptr = FakeEpollCreate;
    LibcApi::epoll_ctl_ptr = FakeEpollCtl;
    LibcApi::accept_ptr = FakeAccept;
    LibcApi::setsockopt_ptr = FakeSetsockopt;
    LibcApi::close_ptr = FakeClose;
    LibcApi::shutdown_ptr = FakeShutdown;
    LibcApi::write_ptr = FakeWrite;
    LibcApi::read_ptr = FakeRead;
    LibcApi::epoll_wait_ptr = FakeEpollWait;
}

void ResetLibcApiFakes()
{
    LibcApi::socket_ptr = nullptr;
    LibcApi::eventfd_ptr = nullptr;
    LibcApi::bind_ptr = nullptr;
    LibcApi::listen_ptr = nullptr;
    LibcApi::epoll_create_ptr = nullptr;
    LibcApi::epoll_ctl_ptr = nullptr;
    LibcApi::accept_ptr = nullptr;
    LibcApi::setsockopt_ptr = nullptr;
    LibcApi::close_ptr = nullptr;
    LibcApi::shutdown_ptr = nullptr;
    LibcApi::write_ptr = nullptr;
    LibcApi::read_ptr = nullptr;
    LibcApi::epoll_wait_ptr = nullptr;
}

bool WaitFor(const std::function<bool()> &ready)
{
    /* generous deadline: under a parallel ctest load the event loop thread can be starved */
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

class CliServerTest : public testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        g_socketRet = TEST_UDS_FD;
        g_eventfdRet = TEST_WAKEUP_FD;
        g_epollCreateRet = TEST_EPOLL_FD;
        g_acceptRet = TEST_CONN_FD;
        g_bindRet = 0;
        g_listenRet = 0;
        g_epollCtlFailAtCall = 0;
        g_epollCtlCalls = 0;
        g_setsockoptFailAtCall = 0;
        g_setsockoptCalls = 0;
        g_writeRet = static_cast<ssize_t>(WAKEUP_VALUE_SIZE);
        g_readRet = static_cast<ssize_t>(WAKEUP_VALUE_SIZE);
        g_closeCalls = 0;
        g_shutdownCalls = 0;
        g_profilingCombineRet = static_cast<int>(UBS_OK);
        g_profilingInitRet = static_cast<int>(UBS_OK);
        g_profilingResetCalls = 0;
        g_iobufMode = IOBUF_OK_TEXT;
        g_iobufError = 0;
        ASSERT_EQ(LibcApi::Load(), UBS_OK);
        InstallLibcApiFakes();
    }

    void TearDown() override
    {
        CLIServer::Stop();
        GlobalMockObject::verify();
        ResetLibcApiFakes();
        LibcApi::LOADED = false;
        errno = 0;
    }

    /* push one UDS EPOLLIN event and wait until the response has been fully sent */
    void RunCommand(CLICommand cmd, CLITypeParam type, uint32_t dataSize, size_t expectedSends)
    {
        ResetIoScript(cmd, type, dataSize);
        PushEvent(TEST_UDS_FD, EPOLLIN);
        ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= static_cast<int>(expectedSends); }));
    }

    /* 均按值返回并持 g_ioMutex: 避免 vector 重配失效引用与服务线程的并发写 */
    CLIControlHeader SentHeader(size_t index)
    {
        std::lock_guard<std::mutex> lock(g_ioMutex);
        CLIControlHeader header{};
        const std::string &payload = g_sentPayloads.at(index);
        std::memcpy(&header, payload.data(), std::min(payload.size(), sizeof(header)));
        return header;
    }

    std::string SentPayload(size_t index)
    {
        std::lock_guard<std::mutex> lock(g_ioMutex);
        return g_sentPayloads.at(index);
    }
};

TEST_F(CliServerTest, Start_ConstructorFailurePaths_ThrowAndCleanup)
{
    /* unix domain socket creation fails */
    g_socketRet = -1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_socketRet = TEST_UDS_FD;

    /* bind fails */
    g_bindRet = -1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_bindRet = 0;

    /* listen fails */
    g_listenRet = -1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_listenRet = 0;

    /* epoll_create fails */
    g_epollCreateRet = -1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_epollCreateRet = TEST_EPOLL_FD;

    /* eventfd fails */
    g_eventfdRet = -1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_eventfdRet = TEST_WAKEUP_FD;

    /* adding the wakeup fd to epoll fails */
    g_epollCtlFailAtCall = 1;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_epollCtlCalls = 0;

    /* adding the uds fd to epoll fails */
    g_epollCtlFailAtCall = 2;
    EXPECT_THROW(CLIServer::Start(), std::runtime_error);
    g_epollCtlFailAtCall = 0;
    g_epollCtlCalls = 0;
}

TEST_F(CliServerTest, Start_RequestScenarios_FullLifecycle)
{
    EXPECT_NO_THROW(CLIServer::Start());
    MOCKER(&SocketConnHelper::SendSocketData).stubs().will(invoke(FakeSendSocketData));
    MOCKER(&SocketConnHelper::RecvSocketData).stubs().will(invoke(FakeRecvSocketData));
    MOCKER(&Profiling::Combine).stubs().will(invoke(FakeProfilingCombine));
    MOCKER(&Profiling::Reset).stubs().will(invoke(FakeProfilingReset));
    MOCKER(&Profiling::Init).stubs().will(invoke(FakeProfilingInit));
    MOCKER_CPP(&urma::UrmaBackend::CollectIobufDump).stubs().will(invoke(FakeCollectIobufDump));
    MOCKER_CPP(&shrink_allocator::DfxFormatDumpData).stubs().will(invoke(FakeFormatDumpData));

    /* --- STAT: valid request produces an OK header plus the binary payload --- */
    RunCommand(CLICommand::STAT, CLITypeParam::INVALID, 0, 2);
    EXPECT_EQ(SentHeader(0).cmd_id, CLICommand::STAT);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::OK);
    const std::string statPayload = SentPayload(1);
    StatDataHeader statHeader{};
    std::memcpy(&statHeader, statPayload.data(), std::min(statPayload.size(), sizeof(statHeader)));
    EXPECT_EQ(std::memcmp(statHeader.magic, "UST2", sizeof(statHeader.magic)), 0);

    /* --- STAT: non-empty data_size is rejected with an empty INTERNAL_ERROR response --- */
    RunCommand(CLICommand::STAT, CLITypeParam::INVALID, 5, 1);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(SentHeader(0).data_size, 0U);

    /* --- IOBUF: successful dump streams the formatted text --- */
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::OK);
    EXPECT_NE(SentPayload(1).find("iobuf-dump-text"), std::string::npos);

    /* --- IOBUF: backend errors surface as the mapped hint text --- */
    g_iobufMode = IOBUF_ERROR_CODE;
    g_iobufError = ENODEV;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::INTERNAL_ERROR);
    EXPECT_NE(SentPayload(1).find("the URMA memory pool is not initialized"), std::string::npos);
    g_iobufError = EOPNOTSUPP;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_NE(SentPayload(1).find("the shrink allocator is disabled"), std::string::npos);
    g_iobufError = EBUSY;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_NE(SentPayload(1).find("the URMA backend is busy"), std::string::npos);
    g_iobufError = UNKNOWN_IOBUF_ERROR;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_NE(SentPayload(1).find("could not collect or format the DFX snapshot"), std::string::npos);
    g_iobufMode = IOBUF_OK_TEXT;

    /* --- IOBUF: non-empty data_size short-circuits to the invalid request hint --- */
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 5, 2);
    EXPECT_NE(SentPayload(1).find("invalid iobuf request"), std::string::npos);

    /* --- IOBUF: oversized dump is capped to the EMSGSIZE hint --- */
    g_iobufMode = IOBUF_OK_HUGE;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::INTERNAL_ERROR);
    EXPECT_NE(SentPayload(1).find("the DFX dump exceeds the CLI response limit"), std::string::npos);
    g_iobufMode = IOBUF_OK_EMPTY;
    RunCommand(CLICommand::IOBUF, CLITypeParam::INVALID, 0, 2);
    EXPECT_NE(SentPayload(1).find("could not collect or format the DFX snapshot"), std::string::npos);
    g_iobufMode = IOBUF_OK_TEXT;

    /* --- DELAY: TRACE_OP_QUERY returns the profiling payload --- */
    RunCommand(CLICommand::DELAY, CLITypeParam::TRACE_OP_QUERY, 0, 2);
    EXPECT_EQ(SentHeader(0).error_code, CLIErrorCode::OK);
    const std::string delayPayload = SentPayload(1);
    CLIDelayHeader delayRsp{};
    std::memcpy(&delayRsp, delayPayload.data(), std::min(delayPayload.size(), sizeof(delayRsp)));
    EXPECT_EQ(delayRsp.retCode, 0);
    EXPECT_NE(SentPayload(1).find("trace-data"), std::string::npos);

    /* --- DELAY: failed combine keeps the size zero and warns --- */
    g_profilingCombineRet = static_cast<int>(UBS_ERROR);
    RunCommand(CLICommand::DELAY, CLITypeParam::TRACE_OP_QUERY, 0, 2);
    const std::string failedDelayPayload = SentPayload(1);
    CLIDelayHeader failedDelayRsp{};
    std::memcpy(&failedDelayRsp, failedDelayPayload.data(),
                std::min(failedDelayPayload.size(), sizeof(failedDelayRsp)));
    EXPECT_EQ(failedDelayRsp.tracePointDataSize, 0U);
    g_profilingCombineRet = static_cast<int>(UBS_OK);

    /* --- DELAY: TRACE_OP_RESET and TRACE_OP_ENABLE_TRACE reach profiling --- */
    RunCommand(CLICommand::DELAY, CLITypeParam::TRACE_OP_RESET, 0, 2);
    EXPECT_EQ(g_profilingResetCalls, 1);
    RunCommand(CLICommand::DELAY, CLITypeParam::TRACE_OP_ENABLE_TRACE, 0, 2);
    EXPECT_EQ(GlobalSetting::UBS_PROF_ENABLE, true);
    GlobalSetting::UBS_PROF_ENABLE = false;

    /* --- DELAY: failing enable-trace still answers OK with retCode zero --- */
    g_profilingInitRet = static_cast<int>(UBS_ERROR);
    RunCommand(CLICommand::DELAY, CLITypeParam::TRACE_OP_ENABLE_TRACE, 0, 2);
    g_profilingInitRet = static_cast<int>(UBS_OK);

    /* --- DELAY: invalid op type is answered with retCode -1 --- */
    RunCommand(CLICommand::DELAY, CLITypeParam::INVALID, 0, 2);
    const std::string invalidDelayPayload = SentPayload(1);
    CLIDelayHeader invalidDelayRsp{};
    std::memcpy(&invalidDelayRsp, invalidDelayPayload.data(),
                std::min(invalidDelayPayload.size(), sizeof(invalidDelayRsp)));
    EXPECT_EQ(invalidDelayRsp.retCode, -1);

    /* --- send failures on every stage must not crash the loop --- */
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_sendFailAtCall = 1;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= 1; }));
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_sendFailAtCall = 2;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= 2; }));
    g_sendFailAtCall = 0;

    /* --- DELAY: failed header or payload sends are logged and skipped --- */
    ResetIoScript(CLICommand::DELAY, CLITypeParam::TRACE_OP_QUERY, 0);
    g_sendFailAtCall = 1;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= 1; }));
    ResetIoScript(CLICommand::DELAY, CLITypeParam::TRACE_OP_QUERY, 0);
    g_sendFailAtCall = 2;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= 2; }));
    g_sendFailAtCall = 0;

    /* --- IOBUF: a failed response send is logged and skipped --- */
    ResetIoScript(CLICommand::IOBUF, CLITypeParam::INVALID, 0);
    g_sendFailAtCall = 1;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls >= 1; }));
    g_sendFailAtCall = 0;

    /* --- accept failure path --- */
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_acceptRet = -1;
    errno = EACCES_TEST_ERRNO;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_sendCalls == 0 && g_recvCalls == 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    g_acceptRet = TEST_CONN_FD;

    /* --- EPOLLERR on the uds fd is ignored without accepting --- */
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    const int acceptsBefore = g_closeCalls; /* any counter; only "nothing happened" matters */
    PushEvent(TEST_UDS_FD, EPOLLERR);
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    EXPECT_EQ(g_recvCalls, 0);
    EXPECT_EQ(g_sendCalls, 0);
    EXPECT_EQ(g_closeCalls, acceptsBefore);

    /* --- recv of the control header fails --- */
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_recvFailArmed = true;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_recvCalls >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    EXPECT_EQ(g_sendCalls, 0);
    g_recvFailArmed = false;

    /* --- both setsockopt stages can fail --- */
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_setsockoptCalls = 0;
    g_setsockoptFailAtCall = 1;
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_setsockoptCalls >= ONE_SETSOCKOPT_CALL; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    EXPECT_EQ(g_recvCalls, 0);
    ResetIoScript(CLICommand::STAT, CLITypeParam::INVALID, 0);
    g_setsockoptCalls = 0;
    g_setsockoptFailAtCall = 2; /* the send-timeout call succeeds, the recv-timeout call fails */
    PushEvent(TEST_UDS_FD, EPOLLIN);
    ASSERT_TRUE(WaitFor([&] { return g_setsockoptCalls >= TWO_SETSOCKOPT_CALLS; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    EXPECT_EQ(g_recvCalls, 0);
    g_setsockoptFailAtCall = 0;

    /* --- epoll_wait error paths: EINTR is silent, other errors are logged --- */
    g_epollWaitFailRet = -1;
    g_epollWaitErrno = EINTR_TEST_ERRNO;
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    g_epollWaitFailRet = -1;
    g_epollWaitErrno = EBADF_TEST_ERRNO;
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));

    /* --- wakeup event with a failing read is acknowledged with an error log --- */
    g_readRet = 0;
    PushEvent(TEST_WAKEUP_FD, EPOLLIN);
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));
    g_readRet = static_cast<ssize_t>(WAKEUP_VALUE_SIZE);

    /* --- normal wakeup ack --- */
    PushEvent(TEST_WAKEUP_FD, EPOLLIN);
    std::this_thread::sleep_for(std::chrono::milliseconds(FAKE_EPOLL_POLL_MS * 2));

    /* --- shutdown: failed wakeup write logs but still joins; a second stop is a no-op --- */
    g_writeRet = 0;
    CLIServer::Stop();
    g_writeRet = static_cast<ssize_t>(WAKEUP_VALUE_SIZE);
    CLIServer::Stop();
}

} // namespace
} // namespace ubs
} // namespace ock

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
#include <netinet/in.h>
#include <sys/socket.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <mockcpp/mockcpp.hpp>
#include <mutex>

#include "common/ubsocket_defines.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "core/ubsocket_conn_ops_base.h"
#include "core/ubsocket_conn_reactor.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

namespace {
static const int TEST_FD = 100;
static const int TEST_EVENT_FD = static_cast<int>(FD_CAPACITY_HARD_LIMIT);

static struct sockaddr_in MakeTestAddr()
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(12345);
    return addr;
}

static const struct sockaddr &TestAddr()
{
    static struct sockaddr_in addr = MakeTestAddr();
    return *reinterpret_cast<const struct sockaddr *>(&addr);
}

class TestConnOps : public UBConnOpsBase {
public:
    TestConnOps(ConnRole role, int fd) : UBConnOpsBase(role, fd, TestAddr(), sizeof(struct sockaddr_in)) {}

    ConnStageResult DoWaitNegotiate() override
    {
        return ConnStageResult::kFailed;
    }

    ConnStageResult DoWaitPeerRes() override
    {
        return ConnStageResult::kFailed;
    }

    ConnStageResult DoWaitPeerAck() override
    {
        return ConnStageResult::kFailed;
    }

    void OnConnDone() override {}

    void OnConnFailed() override {}
};
} // namespace

class ConnReactorWhiteboxTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        errno = 0;
        GlobalSetting::UBS_SPLIT_TRACE_ENABLED = false;
        LockRegistry::RegisterDefaultOps();
        LibcApi::Load();
        ConnEventFdTable::Instance().Unregister(TEST_EVENT_FD);
    }

    void TearDown() override
    {
        errno = 0;
        GlobalMockObject::verify();
        ConnEventFdTable::Instance().Unregister(TEST_EVENT_FD);
        LibcApi::UnLoad();
        LibcApi::Load();
    }
};

/* 白盒缺陷: Cancel 对所有 reactor 都不认识的 fd 不应向任一 reactor 投递/唤醒; 对属主 reactor 仅投递一次 */
TEST_F(ConnReactorWhiteboxTest, CancelUnknownFdDoesNotEnqueueOnEveryReactor)
{
    ConnDispatcher &dispatcher = ConnDispatcher::Instance();
    dispatcher.Stop();

    auto owner = std::make_shared<ConnReactorThread>();
    auto bystander = std::make_shared<ConnReactorThread>();
    owner->event_fd_ = TEST_EVENT_FD;
    bystander->event_fd_ = TEST_EVENT_FD + 1;
    auto ops = std::make_shared<TestConnOps>(ConnRole::kClient, TEST_FD);
    owner->conn_ops_map_[TEST_FD].ops = ops;
    owner->conn_ops_map_[TEST_FD].generation = 7;
    {
        std::lock_guard<std::mutex> locker(dispatcher.threads_mutex_);
        dispatcher.threads_ = {owner, bystander};
    }
    dispatcher.started_.store(true);

    MOCKER(eventfd_write).expects(once()).will(returnValue(0));
    dispatcher.Cancel(TEST_FD); /* 仅属主 reactor: abort + 投递 + 唤醒一次, 旁观者不投递 */
    EXPECT_TRUE(ops->IsAborted());
    ConnReactorThread::PendingConnection pending{};
    ASSERT_TRUE(owner->cancel_queue_.Pop(pending));
    EXPECT_EQ(TEST_FD, pending.fd);
    EXPECT_EQ(7U, pending.generation);
    EXPECT_TRUE(bystander->cancel_queue_.Empty());

    dispatcher.Cancel(TEST_FD + 5); /* 所有 reactor 都不认识该 fd: 直接返回, 无投递无唤醒 */
    EXPECT_TRUE(owner->cancel_queue_.Empty());
    EXPECT_TRUE(bystander->cancel_queue_.Empty());
    GlobalMockObject::verify();

    dispatcher.started_.store(false);
    dispatcher.threads_.clear();
}

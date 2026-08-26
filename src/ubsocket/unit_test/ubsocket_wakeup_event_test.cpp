/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-comm is licensed under the Mulan PSL v2.
 */

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cstring>

#include "core/ubsocket_wakeup_event.h"
#include "common/ubsocket_global_setting.h"
#include "common/ubsocket_lock.h"
#include "common/ubsocket_logger.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

class WakeupEventTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        LockRegistry::RegisterDefaultOps();
        GlobalSetting::UBS_TRACE_ENABLED = false;
        LibcApi::close_ptr = ::close;
        LibcApi::read_ptr = ::read;
        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        ASSERT_GE(epoll_fd_, 0);
    }

    void TearDown() override
    {
        ev_.reset();
        LibcApi::close_ptr = nullptr;
        LibcApi::read_ptr = nullptr;
        if (epoll_fd_ >= 0) {
            close(epoll_fd_);
            epoll_fd_ = -1;
        }
        GlobalMockObject::verify();
    }

    int epoll_fd_{-1};
    std::unique_ptr<UbsocketWakeupEvent> ev_;
};

TEST_F(WakeupEventTest, Constructor_DefaultState)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    EXPECT_NE(ev_, nullptr);
    EXPECT_NE(ev_->GetReadyEvent(), nullptr);
}

TEST_F(WakeupEventTest, Initialize_Success)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    EXPECT_EQ(ev_->Initialize(epoll_fd_), 0);
}

TEST_F(WakeupEventTest, Initialize_AlreadyInitialized_ReturnsZero)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    EXPECT_EQ(ev_->Initialize(epoll_fd_), 0);
    // Second call is no-op
    EXPECT_EQ(ev_->Initialize(epoll_fd_), 0);
}

TEST_F(WakeupEventTest, Initialize_EventfdFails_ReturnsError)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    MOCKER_CPP(::eventfd).stubs().will(returnValue(-1));
    errno = EMFILE;
    EXPECT_EQ(ev_->Initialize(epoll_fd_), -1);
    GlobalMockObject::verify();
}

TEST_F(WakeupEventTest, Initialize_EpollCtlFails_ReturnsError)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    auto fail_ctl = +[](int, int, int, struct epoll_event *) -> int {
        errno = EPERM;
        return -1;
    };
    MOCKER_CPP(::epoll_ctl).stubs().will(invoke(fail_ctl));
    EXPECT_EQ(ev_->Initialize(epoll_fd_), -1);
    GlobalMockObject::verify();
}

TEST_F(WakeupEventTest, CleanUp_AfterInitialize_ClosesFd)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    int fd = -1;
    // Get the readyEventFd_ via side effect: after Initialize, CleanUp should close it
    ev_->CleanUp();
    // No crash after cleanup
}

TEST_F(WakeupEventTest, CleanUp_NotInitialized_NoCrash)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->CleanUp(); // readyEventFd_ < 0, no-op
}

TEST_F(WakeupEventTest, Destructor_CallsCleanUp)
{
    {
        UbsocketWakeupEvent ev;
        ev.Initialize(epoll_fd_);
        // Destructor should call CleanUp
    }
    // No crash
}

TEST_F(WakeupEventTest, WakeUpReadyEventFd_NotInitialized_Warns)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    // readyEventFd_ < 0, should warn and return
    ev_->WakeUpReadyEventFd(42);
}

TEST_F(WakeupEventTest, WakeUpReadyEventFd_Initialized_WritesEventfd)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    ev_->WakeUpReadyEventFd(42);
    // Should have written to the eventfd
}

TEST_F(WakeupEventTest, WakeUpReadyEventFd_EventfdWriteFails_LogsError)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    // Mock eventfd_write to fail
    MOCKER_CPP(::eventfd_write).stubs().will(returnValue(-1));
    errno = EIO;
    ev_->WakeUpReadyEventFd(42);
    GlobalMockObject::verify();
}

TEST_F(WakeupEventTest, ProcessReadyEvents_ListenFdNotFound_ReturnsZero)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    ev_->SetListenFd(999);
    // Wake up
    ev_->WakeUpReadyEventFd(42);
    // ProcessReadyEvents with empty socket_data
    std::unordered_map<int, EpollEvent *> socket_data;
    struct epoll_event events[4] = {};
    int ret = ev_->ProcessReadyEvents(events, 4, socket_data);
    EXPECT_EQ(ret, 0);
}

TEST_F(WakeupEventTest, ProcessReadyEvents_ListenFdFound_ReturnsOne)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    ev_->SetListenFd(42);

    // Set up socket_data with listen_fd entry
    EpollEvent ep_event(EPOLL_EVENT_RAW_SOCKET, 42, {});
    std::unordered_map<int, EpollEvent *> socket_data;
    socket_data[42] = &ep_event;

    // Wake up
    ev_->WakeUpReadyEventFd(42);

    struct epoll_event events[4] = {};
    int ret = ev_->ProcessReadyEvents(events, 4, socket_data);
    EXPECT_EQ(ret, 1);
}

TEST_F(WakeupEventTest, ProcessReadyEvents_ReadFails_LogsError)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->Initialize(epoll_fd_);
    ev_->SetListenFd(42);

    EpollEvent ep_event(EPOLL_EVENT_RAW_SOCKET, 42, {});
    std::unordered_map<int, EpollEvent *> socket_data;
    socket_data[42] = &ep_event;

    // Don't wake up (no eventfd_write) → read() will fail on empty eventfd
    struct epoll_event events[4] = {};
    int ret = ev_->ProcessReadyEvents(events, 4, socket_data);
    // read fails but ProcessReadyEvents still processes socket_data
    EXPECT_EQ(ret, 1);
}

TEST_F(WakeupEventTest, SetListenFd_GetReadyEvent_SetAcceptCallback)
{
    ev_ = std::make_unique<UbsocketWakeupEvent>();
    ev_->SetListenFd(100);
    EXPECT_NE(ev_->GetReadyEvent(), nullptr);

    bool called = false;
    auto cb = [&called]() { called = true; };
    ev_->SetAcceptCallback(cb);
    auto retrieved = ev_->GetAcceptCallback();
    retrieved();
    EXPECT_TRUE(called);
}

/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Wake up ready event fd utility implementation (adapted for ubs-comm_new)
 */

#include "ubsocket_wakeup_event.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

namespace ock {
namespace ubs {

UbsocketWakeupEvent::UbsocketWakeupEvent() : epollFd_(-1), readyEventFd_(-1), ready_event_mutex_(nullptr)
{
    ready_event_mutex_ = LockRegistry::LOCK_OPS.create(LT_EXCLUSIVE);
}

UbsocketWakeupEvent::~UbsocketWakeupEvent()
{
    CleanUp();
    if (ready_event_mutex_ != nullptr) {
        LockRegistry::LOCK_OPS.destroy(ready_event_mutex_);
        ready_event_mutex_ = nullptr;
    }
}

int UbsocketWakeupEvent::Initialize(int epollFd)
{
    epollFd_ = epollFd;

    if (LIKELY(readyEventFd_ >= 0)) {
        return 0;
    }

    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (UNLIKELY(fd < 0)) {
        UBS_VLOG_ERR("UbsocketWakeupEvent: create ready event fd failed: %d : %s\n", errno, strerror(errno));
        return -1;
    }

    struct epoll_event event {};
    event.events = EPOLLIN;
    event.data.ptr = &ready_event_;
    int ret = epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &event);
    if (UNLIKELY(ret < 0)) {
        UBS_VLOG_ERR("UbsocketWakeupEvent: epoll_ctl add ready event fd failed: %d : %s\n", errno, strerror(errno));
        close(fd);
        return -1;
    }

    readyEventFd_ = fd;
    UBS_VLOG_DEBUG("UbsocketWakeupEvent: ready event fd %d initialized\n", readyEventFd_);
    return 0;
}

void UbsocketWakeupEvent::CleanUp()
{
    if (readyEventFd_ >= 0) {
        if (epollFd_ >= 0) {
            /* Unregister from the EventPoll wakeup table before removing the kernel entry; the order matters,
             * otherwise the poll thread may still hit the callback for a DELed/closed eventfd */
            EventPollPtr poll = ArraySet<EventPoll>::GetInstance().GetItem(epollFd_);
            if (poll != nullptr) {
                poll->RemoveWakeupCallback(&ready_event_);
            }
            epoll_ctl(epollFd_, EPOLL_CTL_DEL, readyEventFd_, nullptr);
        }
        close(readyEventFd_);
        readyEventFd_ = -1;
    }

    if (ready_event_mutex_ != nullptr) {
        Locker sLock(ready_event_mutex_);
        while (!ready_event_queue_.empty()) {
            ready_event_queue_.pop();
        }
    }
}

void UbsocketWakeupEvent::WakeUpReadyEventFd(int fd)
{
    if (UNLIKELY(readyEventFd_ < 0)) {
        UBS_VLOG_WARN("UbsocketWakeupEvent: WakeUpReadyEventFd failed, not initialized, listen_fd=%d\n", fd);
        return;
    }

    uint64_t notification = 1;
    if (eventfd_write(readyEventFd_, notification) < 0) {
        UBS_VLOG_ERR("UbsocketWakeupEvent: WakeUpReadyEventFd eventfd_write failed, eventfd=%d listen_fd=%d errno=%d "
                     "(%s)\n",
                     readyEventFd_, fd, errno, strerror(errno));
    }
}

int UbsocketWakeupEvent::ProcessReadyEvents(EventPoll *ep, struct epoll_event *events, int maxevents)
{
    // Step 1: consume the eventfd counter (wakeup notification)
    uint64_t u;
    ssize_t s = read(readyEventFd_, &u, sizeof(uint64_t));
    if (s != sizeof(uint64_t)) {
        UBS_VLOG_ERR("UbsocketWakeupEvent: ProcessReadyEvents read failed\n");
    }
    // Step2: 通过 listen_fd_ 取该 epoll 上注册的 epoll_event 并填到 events[0]
    UBS_ASSERT_MSG_RETURN(ep != nullptr && events != nullptr && maxevents > 0, 0,
                          "UbsocketWakeupEvent: ProcessReadyEvents invalid args");
    //        socket_data_ 会被其它线程并发插入/删除/重哈希, 无锁读会偶发查不到 listen_fd_ 的情况
    if (UNLIKELY(!ep->GetRegisteredEvent(listen_fd_, events[0]))) {
        UBS_VLOG_ERR("UbsocketWakeupEvent: listen_fd_=%d not found in socket_data\n", listen_fd_);
        return 0;
    }

    UBS_VLOG_DEBUG("UbsocketWakeupEvent: ProcessReadyEvents done, pending:%llu, listen_fd:%d, epollEvent:%p\n",
                   (unsigned long long)u, listen_fd_, ep);
    return 1;
}

} // namespace ubs
} // namespace ock

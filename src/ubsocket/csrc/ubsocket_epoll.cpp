/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * ubs-hcom is licensed under the Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *      http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <signal.h>
#include "common/ubsocket_common_includes.h"
#include "core/ubsocket_event_epoll.h"
#ifdef URMA_BACKEND_ENABLED
    #include "core/urma/urma_event_epoll.h"
#endif
#include "include/ubsocket.h"
#include "under_api/dl_libc_api.h"

using namespace ock::ubs;

/* deferred zero-intrusion auto-init (defined in ubsocket.cpp): arms the lazy ubsocket_init on the first
 * intercepted call. */
void UbsocketEnsureAutoInit() noexcept;

/* LD_PRELOAD 符号别名：以「未版本化」的 POSIX 原名导出 ubsocket_* 实现（同 ubsocket_sock.cpp）。 */
extern "C" {
int epoll_create(int size) __attribute__((alias("ubsocket_epoll_create"), visibility("default")));
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
    __attribute__((alias("ubsocket_epoll_ctl"), visibility("default")));
int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
    __attribute__((alias("ubsocket_epoll_wait"), visibility("default")));
int epoll_create1(int flags) __attribute__((alias("ubsocket_epoll_create1"), visibility("default")));
int epoll_pwait(int epfd, struct epoll_event *events, int maxevents, int timeout, const sigset_t *sigmask)
    __attribute__((alias("ubsocket_epoll_pwait"), visibility("default")));
}

UBS_API int UB_API_WRAP(epoll_create)(int size)
{
    /* ubsocket 未初始化时(URMA 模式默认 UBS_NATIVE_TCP_MODE=false)直接透传原生 epoll：
     * 否则会先于 ubsocket_init() 的 RegisterDefaultOps() 构造 EventPoll, 触发 LOCK_OPS.create 空指针崩溃 */
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::epoll_create(size);
    }

    int epollFd = LibcApi::epoll_create(size);
    if (epollFd < 0) {
        return epollFd;
    }

#ifdef URMA_BACKEND_ENABLED
    auto urma_poll = new (std::nothrow) urma::UrmaEventPoll(epollFd);
    if (UNLIKELY(urma_poll == nullptr || urma_poll->Init() != UBS_OK)) {
        UBS_VLOG_ERR("create async event poll failed, epoll fd: %d\n", epollFd);
        delete urma_poll;
        LibcApi::close(epollFd);
        return -1;
    }
    EventPoll *eventPoll = urma_poll;
#endif

    /* Ensure the registry exists even if the caller creates an epoll before ubsocket_init(). */
    (void)ArraySet<EventPoll>::GetInstance().Init();
    ArraySet<EventPoll>::GetInstance().OverrideItem(epollFd, eventPoll);
    return epollFd;
}

UBS_API int UB_API_WRAP(epoll_ctl)(int epfd, int op, int fd, struct epoll_event *event)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE) {
        return LibcApi::epoll_ctl(epfd, op, fd, event);
    }

    EventPollPtr eventPoll = ArraySet<EventPoll>::GetInstance().GetItem(epfd);
    if (UNLIKELY(eventPoll == nullptr)) {
        return LibcApi::epoll_ctl(epfd, op, fd, event);
    }

    return eventPoll->EpollCtl(op, fd, event);
}

UBS_API int UB_API_WRAP(epoll_wait)(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE) {
        return LibcApi::epoll_wait(epfd, events, maxevents, timeout);
    }

    if (UNLIKELY(maxevents <= 0)) {
        UBS_VLOG_ERR("epoll_wait maxevents(%d) invalid\n", maxevents);
        errno = EINVAL;
        return -1;
    }

    EventPoll *eventPoll = ArraySet<EventPoll>::GetInstance().GetRawItem(epfd);
    if (UNLIKELY(eventPoll == nullptr)) {
        return LibcApi::epoll_wait(epfd, events, maxevents, timeout);
    }
    return eventPoll->EpollWait(events, maxevents, timeout);
}

UBS_API int UB_API_WRAP(epoll_create1)(int flags)
{
    if (UNLIKELY((flags & ~EPOLL_CLOEXEC) != 0)) {
        UBS_VLOG_ERR("epoll_create1 invalid flags: 0x%x\n", flags);
        errno = EINVAL;
        return -1;
    }

    /* ubsocket 未初始化时直接透传原生 epoll, 理由同 epoll_create */
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE || !GlobalSetting::UBS_INITED) {
        return LibcApi::epoll_create1(flags);
    }

    int epollFd = LibcApi::epoll_create1(flags);
    if (epollFd < 0) {
        return epollFd;
    }

#ifdef URMA_BACKEND_ENABLED
    auto urma_poll = new (std::nothrow) urma::UrmaEventPoll(epollFd);
    if (UNLIKELY(urma_poll == nullptr)) {
        UBS_VLOG_ERR("create urma event poll failed, epoll fd: %d\n", epollFd);
        LibcApi::close(epollFd);
        errno = ENOMEM;
        return -1;
    }
    if (UNLIKELY(urma_poll->Init() != UBS_OK)) {
        UBS_VLOG_ERR("init urma event poll failed, epoll fd: %d\n", epollFd);
        delete urma_poll;
        LibcApi::close(epollFd);
        return -1;
    }

    EventPoll *eventPoll = urma_poll;
#endif
    /* Ensure the registry exists even if the caller creates an epoll before ubsocket_init(). */
    (void)ArraySet<EventPoll>::GetInstance().Init();
    ArraySet<EventPoll>::GetInstance().OverrideItem(epollFd, eventPoll);
    return epollFd;
}

UBS_API int UB_API_WRAP(epoll_pwait)(int epfd, struct epoll_event *events, int maxevents, int timeout,
                                     const sigset_t *sigmask)
{
    UbsocketEnsureAutoInit();
    if (GlobalSetting::UBS_NATIVE_TCP_MODE) {
        /* Pass through kernel epoll_pwait, sigmask replaced by kernel during wait */
        return LibcApi::epoll_pwait(epfd, events, maxevents, timeout, sigmask);
    }

    sigset_t origin_mask;
    const bool mask_replaced = (sigmask != nullptr);
    if (mask_replaced) {
        /* pthread_sigmask returns the error number directly, not via errno */
        int rc = pthread_sigmask(SIG_SETMASK, sigmask, &origin_mask);
        if (rc != 0) {
            UBS_VLOG_ERR("epoll_pwait set sigmask failed, rc: %d\n", rc);
            errno = rc;
            return -1;
        }
    }

    int ret = -1;
    EventPollPtr eventPoll = ArraySet<EventPoll>::GetInstance().GetItem(epfd);
    if (UNLIKELY(eventPoll == nullptr)) {
        UBS_VLOG_ERR("event poll can not been find, epoll fd: %d\n", epfd);
        errno = EBADF;
    } else {
        ret = eventPoll->EpollWait(events, maxevents, timeout);
    }

    if (mask_replaced) {
        pthread_sigmask(SIG_SETMASK, &origin_mask, nullptr);
    }
    return ret;
}
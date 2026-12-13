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
#include "ubsocket_fd_table.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <unistd.h>

#include "ubsocket_defines.h"
#include "ubsocket_logger.h"
#include "under_api/dl_libc_api.h"

namespace ock {
namespace ubs {

namespace {
constexpr rlim_t HIGH_EVENT_FD_SOFT_LIMIT_THRESHOLD = 1UL << 19;
constexpr unsigned long HIGH_EVENT_FD_MIN = FD_CAPACITY_HARD_LIMIT;
/* Set during fd table initialization before starting eventfd users. */
bool g_use_high_event_fd = false;
} // namespace

uint32_t ClampFdTableTarget(uint32_t want, uint64_t rlim_cur) noexcept
{
    if (want == 0 || rlim_cur == 0) {
        return want;
    }
    if (want >= rlim_cur) {
        /* 最大可用 fd 号是 rlim_cur - 1；软上限为 1 时无事可做 */
        return rlim_cur > 1 ? static_cast<uint32_t>(rlim_cur - 1) : 0;
    }
    return want;
}

uint32_t InitFdTable(uint32_t want) noexcept
{
    struct rlimit limit {};
    const bool hasSoftLimit = getrlimit(RLIMIT_NOFILE, &limit) == 0;
    g_use_high_event_fd = hasSoftLimit && limit.rlim_cur > HIGH_EVENT_FD_SOFT_LIMIT_THRESHOLD;

    if (want == 0) {
        return 0;
    }
    uint64_t soft = 0;
    if (hasSoftLimit && limit.rlim_cur != RLIM_INFINITY) {
        soft = static_cast<uint64_t>(limit.rlim_cur);
    }
    const uint32_t target = ClampFdTableTarget(want, soft);
    if (target == 0) {
        UBS_VLOG_WARN("pre-expand fd table skipped: want %u, RLIMIT_NOFILE soft %llu\n", want,
                      static_cast<unsigned long long>(soft));
        return 0;
    }
    /* Resolve libc lazily so closing the temporary fds bypasses the POSIX hooks during initialization. */
    const int dummy = LibcApi::open("/dev/null", O_RDONLY | O_CLOEXEC, 0UL);
    if (dummy < 0) {
        UBS_VLOG_WARN("pre-expand fd table: open /dev/null failed, errno %d\n", errno);
        return 0;
    }
    const int high = LibcApi::fcntl(dummy, F_DUPFD_CLOEXEC, static_cast<unsigned long>(target));
    const int dup_errno = errno;
    uint32_t done = 0;
    if (high < 0) {
        UBS_VLOG_WARN("pre-expand fd table to %u failed, errno %d\n", target, dup_errno);
    } else {
        (void)LibcApi::close(high);
        done = target;
        UBS_VLOG_INFO("fd table pre-expanded: want %u, target %u (RLIMIT_NOFILE soft %llu)\n", want, target,
                      static_cast<unsigned long long>(soft));
    }
    (void)LibcApi::close(dummy);
    return done;
}

int CreateEventFd() noexcept
{
    const int fd = LibcApi::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0 || !g_use_high_event_fd || fd >= static_cast<int>(HIGH_EVENT_FD_MIN)) {
        return fd;
    }

    const int highFd = LibcApi::fcntl(fd, F_DUPFD_CLOEXEC, HIGH_EVENT_FD_MIN);
    const int savedErrno = errno;
    (void)LibcApi::close(fd);
    if (highFd < 0) {
        errno = savedErrno;
    }
    return highFd;
}

} // namespace ubs
} // namespace ock

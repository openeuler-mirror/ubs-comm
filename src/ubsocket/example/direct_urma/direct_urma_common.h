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
#ifndef UBS_COMM_DIRECT_URMA_COMMON_H
#define UBS_COMM_DIRECT_URMA_COMMON_H

/*
 * 基于 ubsocket 直连 API 的 URMA 通信示例公共头（不依赖 LD_PRELOAD 劫持）。
 *
 * 关键点：
 * - 示例二进制「直接链接」 libubsocket（target: ubsocket_shared），显式调用 ubsocket_* 接口，
 *   不依赖 LD_PRELOAD、也不通过 dlsym 解析符号。
 * - ubsocket_init / ubsocket_init_options / ubsocket_uninit 为非 POSIX 入口，直接调用。
 * - URMA socket 由 AF_SMC 域触发（ubsocket_sock.cpp 中 useUb = domain == AF_SMC）。
 */

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "include/ubsocket.h"

namespace direct_urma {

/* EAGAIN/EINTR 重试上限：1ms * 60000 = 60s，与 posix 示例保持一致 */
constexpr int kMaxAcceptRetry = 60000;
constexpr int kMaxIoRetry = 60000;
constexpr int kRetrySleepUs = 1000;

/* 初始化 ubsocket：启用 URMA（UB RM RTP）协议，禁用 TCP 透传。 */
inline int init()
{
    u_init_options_t options;
    if (ubsocket_init_options(&options) != 0) {
        std::fprintf(stderr, "ubsocket_init_options failed\n");
        return -1;
    }
    options.allowed_protocol = UBS_PROTOCOL_UB_RM_RTP;
    if (ubsocket_init(&options) != 0) {
        std::fprintf(stderr, "ubsocket_init failed\n");
        return -1;
    }
    /* 开启 DEBUG 日志（LEVEL_DEBUG=0），便于观察 sendmsg/recvmsg 等数据面劫持路径。 */
    ubsocket_set_log_level(0);
    std::fprintf(stderr, "[init] ubsocket initialized, allowed_protocol=0x%x (URMA enabled)\n",
                 options.allowed_protocol);
    return 0;
}

/* 反初始化 ubsocket，释放 URMA 后端资源。 */
inline void uninit()
{
    ubsocket_uninit();
}

/* 非阻塞标志：直接操作底层内核 fd。注意 ubsocket_fcntl 是空实现，故此处用 libc 的 fcntl。 */
inline int set_nonblocking(int fd)
{
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if ((flags & O_NONBLOCK) != 0) {
        return 0;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* 查询 fd 的底层协议（TCP=0 / URMA=1 / SHM=2），用于验证数据面是否已切换为 URMA。 */
inline int socket_protocol(int fd)
{
    int proto = -1;
    socklen_t len = sizeof(proto);
    if (ubsocket_getsockopt(fd, static_cast<int>(UbsocketLevel::SOL_UB),
                            static_cast<int>(UbSocketOpt::UBS_OPT_PROTOCOL), &proto, &len) < 0) {
        return -1;
    }
    return proto;
}

inline const char *protocol_name(int proto)
{
    switch (proto) {
        case static_cast<int>(UbsocketProtocol::URMA):
            return "URMA";
        case static_cast<int>(UbsocketProtocol::TCP):
            return "TCP";
        case static_cast<int>(UbsocketProtocol::SHM):
            return "SHM";
        default:
            return "UNKNOWN";
    }
}

/* accept + EAGAIN/EINTR 重试：URMA 异步建链下 accept 提交后台任务后会返回 EAGAIN，需反复重试。 */
inline int accept_ready(int listen_fd, struct sockaddr *addr, socklen_t *addrlen)
{
    int retries = 0;
    for (;;) {
        errno = 0;
        int fd = ubsocket_accept(listen_fd, addr, addrlen);
        if (fd >= 0) {
            return fd;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (++retries >= kMaxAcceptRetry) {
                errno = ETIMEDOUT;
                return -1;
            }
            usleep(kRetrySleepUs);
            continue;
        }
        return -1;
    }
}

/* 单 iovec 读（走 ubsocket_readv），非阻塞 + EAGAIN/EINTR 重试。 */
inline ssize_t read_buf(int fd, void *buf, size_t len)
{
    int retries = 0;
    for (;;) {
        struct iovec iov = {buf, len};
        errno = 0;
        ssize_t n = ubsocket_readv(fd, &iov, 1);
        if (n >= 0) {
            return n;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (++retries >= kMaxIoRetry) {
                errno = ETIMEDOUT;
                return -1;
            }
            usleep(kRetrySleepUs);
            continue;
        }
        return -1;
    }
}

/* 单 iovec 完整写（走 ubsocket_writev），处理部分写 + EAGAIN/EINTR 重试。 */
inline ssize_t write_buf(int fd, const void *buf, size_t len)
{
    size_t off = 0;
    int retries = 0;
    while (off < len) {
        struct iovec iov = {static_cast<char *>(const_cast<void *>(buf)) + off, len - off};
        errno = 0;
        ssize_t n = ubsocket_writev(fd, &iov, 1);
        if (n > 0) {
            off += static_cast<size_t>(n);
            retries = 0;
            continue;
        }
        if (n == 0) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (++retries >= kMaxIoRetry) {
                errno = ETIMEDOUT;
                return -1;
            }
            usleep(kRetrySleepUs);
            continue;
        }
        return -1;
    }
    return static_cast<ssize_t>(off);
}

} // namespace direct_urma

#endif // UBS_COMM_DIRECT_URMA_COMMON_H

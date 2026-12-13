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
#ifndef UBS_COMM_POSIX_URMA_COMMON_H
#define UBS_COMM_POSIX_URMA_COMMON_H

/*
 * 基于 POSIX 接口 + LD_PRELOAD 透明劫持的 URMA 通信示例公共头。
 *
 * 关键点：
 * - 本示例「不链接」 libubsocket，所有 POSIX 符号（socket/connect/accept/readv/writev/close 等）
 *   都由 LD_PRELOAD=libubsocket.so 透明劫持进入 ubsocket 数据面。
 * - 零侵入初始化：libubsocket 的 constructor 在加载时读取 UBS_ALLOWED_PROTOCOL 并自动 ubsocket_init()
 *   （设值即启用 URMA，未设值则保持 TCP 透传），应用无需显式调用 init。
 * - URMA socket 由 AF_SMC 域触发（ubsocket_sock.cpp 中 useUb = domain == AF_SMC）。
 */

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "include/ubsocket.h"

namespace posix_urma {

/* EAGAIN/EINTR 重试上限：1ms * 60000 = 60s，与 golden 工具保持一致 */
constexpr int kMaxAcceptRetry = 60000;
constexpr int kMaxIoRetry = 60000;
constexpr int kRetrySleepUs = 1000;

/* 校验透明劫持是否生效（RTLD_DEFAULT 的 socket 与 libc 的 socket 不同即被劫持），并打印一行诊断。 */
inline void print_hijack_status()
{
    void *global_socket = dlsym(RTLD_DEFAULT, "socket");
    void *libc = dlopen("libc.so.6", RTLD_NOW);
    void *libc_socket = (libc != nullptr) ? dlsym(libc, "socket") : nullptr;
    bool active = (global_socket != nullptr) && (global_socket != libc_socket);
    if (libc != nullptr) {
        dlclose(libc);
    }
    std::fprintf(stderr, "[ubsocket] socket hijack %s\n",
                 active ? "active (data plane -> URMA)" : "NOT active (data plane -> native TCP)");
}

/* 开启 ubsocket DEBUG 日志（LEVEL_DEBUG=0）：LD_PRELOAD 场景下示例二进制「不链接」 libubsocket，
 * 通过 dlsym 解析导出的 ubsocket_set_log_level 并设为 DEBUG，便于观察 socket/accept/readv/writev 等数据面劫持路径。 */
inline void enable_debug_log()
{
    using SetLogLevelFn = int (*)(int);
    SetLogLevelFn set_log_level = reinterpret_cast<SetLogLevelFn>(dlsym(RTLD_DEFAULT, "ubsocket_set_log_level"));
    if (set_log_level != nullptr) {
        (void)set_log_level(0);
    }
}

/* gRPC 1.60 默认走 EventEngine 的 listener/client 建链路径，会绕过 LD_PRELOAD 劫持的
 * iomgr socket 创建点（见 grpc-1.60.0-urma-posix-hijack.patch），必须显式关闭；
 * 与用户已有 GRPC_EXPERIMENTS 合并，不覆盖其它实验开关。 */
inline void disable_event_engine_experiments()
{
    const char *existing = std::getenv("GRPC_EXPERIMENTS");
    std::string merged = (existing != nullptr) ? std::string(existing) : std::string();
    const char *items[] = {"-event_engine_listener", "-event_engine_client"};
    for (const char *item : items) {
        if (merged.find(item) != std::string::npos) {
            continue;
        }
        if (!merged.empty()) {
            merged.push_back(',');
        }
        merged.append(item);
    }
    setenv("GRPC_EXPERIMENTS", merged.c_str(), 1);
}

inline int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if ((flags & O_NONBLOCK) != 0) {
        return 0;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* 查询 fd 的底层协议（TCP=0 / URMA=1 / SHM=2），用于验证数据面是否已切换为 URMA。 */
inline int socket_protocol(int fd)
{
    int proto = -1;
    socklen_t len = sizeof(proto);
    if (getsockopt(fd, static_cast<int>(UbsocketLevel::SOL_UB),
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
        int fd = accept(listen_fd, addr, addrlen);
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

/* 单 iovec 读（走 readv 透明劫持），非阻塞 + EAGAIN/EINTR 重试。 */
inline ssize_t read_buf(int fd, void *buf, size_t len)
{
    int retries = 0;
    for (;;) {
        struct iovec iov = {buf, len};
        errno = 0;
        ssize_t n = readv(fd, &iov, 1);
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

/* 单 iovec 完整写（走 writev 透明劫持），处理部分写 + EAGAIN/EINTR 重试。 */
inline ssize_t write_buf(int fd, const void *buf, size_t len)
{
    size_t off = 0;
    int retries = 0;
    while (off < len) {
        struct iovec iov = {static_cast<char *>(const_cast<void *>(buf)) + off, len - off};
        errno = 0;
        ssize_t n = writev(fd, &iov, 1);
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

} // namespace posix_urma

#endif // UBS_COMM_POSIX_URMA_COMMON_H
